/**
 * buzzer.c - 蜂鸣器节奏引擎（需求文档 v2.1 第 3.7 节）
 *
 * 实现要点：
 *  - 节奏跑在独立的 50ms esp_timer 上（esp_timer 任务），不受主循环/网络/读卡影响；
 *    "开 Wi-Fi 不断音"这条约束靠这一点满足。
 *  - 节奏表用 {响 ms, 停 ms, 重复次数} 描述；整表可循环（报警）或一遍即停（提醒/试鸣）。
 *  - 临界区里只改状态（want_on），真正的 GPIO/LEDC 写操作在临界区外做：
 *    避免在关中断窗口里调用可能带锁的驱动接口（无源模式的 LEDC 尤其）。
 *  - 上电静音：init 先把引脚驱动到"静音电平"再设成输出，避免复位瞬间"嘀"一声。
 *
 * 优先级：试鸣 > 报警节奏 > 久坐提醒。
 */
#include "buzzer.h"

#include "board_config.h"

#if BOARD_HAS_BUZZER

#include <stddef.h>
#include <stdio.h>

#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

#if BOARD_BUZZER_PASSIVE
#include "driver/ledc.h"
#endif

static const char *TAG = "buzzer";

/* 有源模块：低电平触发 */
#define BUZZ_LEVEL_ON   (BOARD_BUZZER_ACTIVE_LOW ? 0 : 1)
#define BUZZ_LEVEL_OFF  (BOARD_BUZZER_ACTIVE_LOW ? 1 : 0)

/* 无源模块用的 PWM 参数 */
#define BUZZ_LEDC_MODE      LEDC_LOW_SPEED_MODE
#define BUZZ_LEDC_TIMER     LEDC_TIMER_0
#define BUZZ_LEDC_CHANNEL   LEDC_CHANNEL_0
#define BUZZ_LEDC_RES       LEDC_TIMER_10_BIT
#define BUZZ_LEDC_DUTY_ON   512     /* 10bit 的 50% 占空比 */

typedef struct {
    uint16_t on_ms;
    uint16_t gap_ms;
    uint8_t  repeats;
} buzzer_step_t;

#define PAT_LEN(a)  ((uint8_t)(sizeof(a) / sizeof((a)[0])))

/* L1：每 3 秒一短鸣 */
static const buzzer_step_t PAT_L1[] = {
    { BOARD_BUZZER_BEEP_MS, BOARD_BUZZER_L1_PERIOD_MS - BOARD_BUZZER_BEEP_MS, 1 },
};
/* L2：每 1.5 秒双短鸣（150 响 /150 停 /150 响 /1050 停 = 1500） */
static const buzzer_step_t PAT_L2[] = {
    { BOARD_BUZZER_BEEP_MS, BOARD_BUZZER_BEEP_MS, 1 },
    { BOARD_BUZZER_BEEP_MS, BOARD_BUZZER_L2_PERIOD_MS - 3 * BOARD_BUZZER_BEEP_MS, 1 },
};
/* L3：最后一轮，结束后不再降频或重播。 */
static const buzzer_step_t PAT_L3[] = {
    { BOARD_BUZZER_L3_ON_MS, BOARD_BUZZER_L3_OFF_MS, 1 },
};
/* 连响 5 分钟后：每 30 秒一短鸣 */
static const buzzer_step_t PAT_LOW[] = {
    { BOARD_BUZZER_BEEP_MS, BOARD_BUZZER_DOWNGRADE_PERIOD_MS - BOARD_BUZZER_BEEP_MS, 1 },
};
/* 久坐提醒：三短鸣，一遍即停 */
static const buzzer_step_t PAT_NAG[] = {
    { BOARD_BUZZER_BEEP_MS, BOARD_BUZZER_BEEP_MS, 3 },
};
/* 试鸣（时长由命令覆盖，表里只是占位） */
static const buzzer_step_t PAT_TEST[] = {
    { BOARD_BUZZER_TEST_MS, 0, 1 },
};

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static bool s_inited;
static bool s_on;                  /* 引脚当前是否在发声 */
static bool s_want_on;             /* 节奏引擎希望的电平 */

static buzzer_mode_t s_mode;
static uint8_t s_level;            /* 当前报警级别（0..3） */

static const buzzer_step_t *s_pat;
static uint8_t s_pat_len;
static uint8_t s_idx;
static uint8_t s_rep;
static bool s_in_gap;
static bool s_loop;
static int64_t s_phase_end_us;

static int64_t s_alarm_since_us;   /* 本轮报警开始时刻（用于 5 分钟降频） */
static int64_t s_arm_since_us;     /* 报警级别开始持续的检查点（抗抖用） */
static bool s_downgraded;
static uint32_t s_nag_slot;        /* 已提醒到第几个 10 分钟槽 */

/* 跨任务请求：真正的状态变更都收敛到 tick 里做 */
static volatile uint16_t s_test_req_ms;
static volatile bool s_stop_req;

static esp_timer_handle_t s_timer;

/* ------------------------------------------------------------------ 输出 */

static void buzz_apply(bool on)
{
#if BOARD_BUZZER_PASSIVE
    ledc_set_duty(BUZZ_LEDC_MODE, BUZZ_LEDC_CHANNEL, on ? BUZZ_LEDC_DUTY_ON : 0);
    ledc_update_duty(BUZZ_LEDC_MODE, BUZZ_LEDC_CHANNEL);
#else
    gpio_set_level(BOARD_BUZZER_GPIO, on ? BUZZ_LEVEL_ON : BUZZ_LEVEL_OFF);
#endif
    s_on = on;
}

/* 临界区外调用：把 want_on 落到引脚上 */
static void buzz_flush(void)
{
    if (s_want_on != s_on) {
        buzz_apply(s_want_on);
    }
}

/* ------------------------------------------------------------------ 节奏（调用方持锁） */

static void pat_start(const buzzer_step_t *pat, uint8_t len, bool loop, buzzer_mode_t mode, int64_t now)
{
    s_pat = pat;
    s_pat_len = len;
    s_idx = 0;
    s_rep = 0;
    s_in_gap = false;
    s_loop = loop;
    s_mode = mode;
    s_want_on = true;
    s_phase_end_us = now + (int64_t)pat[0].on_ms * 1000;
}

static void pat_stop(void)
{
    s_pat = NULL;
    s_pat_len = 0;
    s_idx = 0;
    s_rep = 0;
    s_in_gap = false;
    s_loop = false;
    s_mode = BUZZER_MODE_SILENT;
    s_want_on = false;
}

static void pat_tick(int64_t now)
{
    if (s_pat == NULL) {
        s_want_on = false;
        return;
    }
    if (now < s_phase_end_us) {
        return;
    }

    if (!s_in_gap) {
        /* 响的这段时间用完了 -> 进入停 */
        s_want_on = false;
        s_in_gap = true;
        s_phase_end_us = now + (int64_t)s_pat[s_idx].gap_ms * 1000;
        return;
    }

    /* 停结束 -> 下一声 */
    s_rep++;
    if (s_rep >= s_pat[s_idx].repeats) {
        s_rep = 0;
        s_idx++;
    }
    if (s_idx >= s_pat_len) {
        if (!s_loop) {
            pat_stop();
            return;
        }
        s_idx = 0;
    }
    s_in_gap = false;
    s_want_on = true;
    s_phase_end_us = now + (int64_t)s_pat[s_idx].on_ms * 1000;
}

/* 持有 s_mux 时同步节拍，静音时不唤醒 CPU。 */
static void sync_tick_locked(void)
{
    bool needed = s_pat != NULL || s_test_req_ms || s_stop_req;
    if (needed && !esp_timer_is_active(s_timer)) {
        ESP_ERROR_CHECK(esp_timer_start_periodic(s_timer, BOARD_BUZZER_TICK_MS * 1000ULL));
    } else if (!needed && esp_timer_is_active(s_timer)) {
        ESP_ERROR_CHECK(esp_timer_stop(s_timer));
    }
}

/* 50ms 节拍（esp_timer 任务） */
static void buzzer_tick_cb(void *arg)
{
    (void)arg;
    int64_t now = esp_timer_get_time();

    taskENTER_CRITICAL(&s_mux);

    if (s_stop_req) {
        s_stop_req = false;
        s_test_req_ms = 0;
        s_alarm_since_us = 0;
        s_downgraded = false;
        s_level = 0;
        pat_stop();
    } else {
        if (s_test_req_ms > 0) {
            uint16_t ms = s_test_req_ms;
            s_test_req_ms = 0;
            s_pat = PAT_TEST;
            s_pat_len = PAT_LEN(PAT_TEST);
            s_idx = 0;
            s_rep = 0;
            s_in_gap = false;
            s_loop = false;
            s_mode = BUZZER_MODE_TEST;
            s_want_on = true;
            s_phase_end_us = now + (int64_t)ms * 1000;
        }
        pat_tick(now);
    }

    sync_tick_locked();
    taskEXIT_CRITICAL(&s_mux);

    buzz_flush();
}

/* ------------------------------------------------------------------ 对外 */

void buzzer_init(void)
{
    if (s_inited) {
        return;
    }

#if BOARD_BUZZER_PASSIVE
    ledc_timer_config_t tcfg = {
        .speed_mode = BUZZ_LEDC_MODE,
        .duty_resolution = BUZZ_LEDC_RES,
        .timer_num = BUZZ_LEDC_TIMER,
        .freq_hz = BOARD_BUZZER_PASSIVE_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    if (ledc_timer_config(&tcfg) != ESP_OK) {
        ESP_LOGE(TAG, "LEDC 定时器配置失败，蜂鸣器不可用");
        return;
    }
    ledc_channel_config_t ccfg = {
        .gpio_num = BOARD_BUZZER_GPIO,
        .speed_mode = BUZZ_LEDC_MODE,
        .channel = BUZZ_LEDC_CHANNEL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = BUZZ_LEDC_TIMER,
        .duty = 0,
        .hpoint = 0,
    };
    if (ledc_channel_config(&ccfg) != ESP_OK) {
        ESP_LOGE(TAG, "LEDC 通道配置失败，蜂鸣器不可用");
        return;
    }
    buzz_apply(false);
#else
    /* 先把输出寄存器写成"静音"，再切成输出 —— 上电不响 */
    gpio_set_level(BOARD_BUZZER_GPIO, BUZZ_LEVEL_OFF);
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << BOARD_BUZZER_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,     /* 模块外置 10k 上拉，别叠内部上拉白耗电 */
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GPIO%u 配置失败: %s", (unsigned)BOARD_BUZZER_GPIO, esp_err_to_name(err));
        return;
    }
    ESP_ERROR_CHECK(gpio_sleep_sel_dis(BOARD_BUZZER_GPIO));
    gpio_set_level(BOARD_BUZZER_GPIO, BUZZ_LEVEL_OFF);
    s_on = false;
#endif

    const esp_timer_create_args_t targs = {
        .callback = buzzer_tick_cb,
        .arg = NULL,
        .name = "buzzer",
    };
    if (esp_timer_create(&targs, &s_timer) != ESP_OK) {
        ESP_LOGE(TAG, "节奏定时器启动失败，蜂鸣器不可用");
        return;
    }

    s_mode = BUZZER_MODE_SILENT;
    s_want_on = false;
    s_inited = true;
    ESP_LOGI(TAG, "蜂鸣器就绪：GPIO%u %s触发 %s，上电静音",
             (unsigned)BOARD_BUZZER_GPIO,
             BOARD_BUZZER_ACTIVE_LOW ? "低电平" : "高电平",
             BOARD_BUZZER_PASSIVE ? "无源(PWM)" : "有源");
}

void buzzer_update(bool occupied, uint32_t occupied_s, uint8_t alarm_level, uint8_t alarm_type)
{
    (void)alarm_type;   /* 三种报警共用按级别的节奏 */

    if (!s_inited) {
        return;
    }

    if (alarm_level > 3) {
        alarm_level = 3;
    }


    int64_t now = esp_timer_get_time();
    bool log_alarm = false;
    bool log_downgrade = false;

    taskENTER_CRITICAL(&s_mux);

    /* 试鸣期间不改节奏；tick 会在试鸣结束后把报警节奏接回来 */
    if (s_mode == BUZZER_MODE_TEST) {
        taskEXIT_CRITICAL(&s_mux);
        return;
    }
    if (alarm_level == 3 && s_level == 3) {
        taskEXIT_CRITICAL(&s_mux);
        return;
    }

    if (!occupied) {
        s_nag_slot = 0;
    }

    if (alarm_level == 0) {
        s_alarm_since_us = 0;
        s_arm_since_us = 0;
        s_downgraded = false;
        s_level = 0;
        if (s_mode == BUZZER_MODE_ALARM) {
            pat_stop();
        }
        /* 久坐提醒：有人、无报警、每满 10 分钟三短鸣（正在响的提醒不打断） */
        if (occupied && occupied_s >= BOARD_BUZZER_SEDENTARY_NAG_S) {
            uint32_t slot = occupied_s / BOARD_BUZZER_SEDENTARY_NAG_S;
            if (slot > s_nag_slot) {
                s_nag_slot = slot;
                if (s_mode == BUZZER_MODE_SILENT) {
                    pat_start(PAT_NAG, PAT_LEN(PAT_NAG), false, BUZZER_MODE_NAG, now);
                }
            }
        }
    } else {
        /* 抗抖：报警级别要连续保持 BOARD_BUZZER_ARM_MS 才起响。
         * 状态机偶尔在 0 / L1 之间抖一下时，原来会被当成新一轮报警从头重放节奏，
         * 听起来就是一串短鸣连成一片。真报警（离座、久坐）本身持续几分钟，
         * 多等这一小会儿不影响；只看报警级别，跟 NFC、压力采样都无关。 */
        if (s_mode != BUZZER_MODE_ALARM) {
            if (s_arm_since_us == 0) {
                s_arm_since_us = now;
            }
            if ((now - s_arm_since_us) < (int64_t)BOARD_BUZZER_ARM_MS * 1000) {
                taskEXIT_CRITICAL(&s_mux);
                return;
            }
        }
        if (s_mode != BUZZER_MODE_ALARM) {
            s_alarm_since_us = now;
            s_downgraded = false;
        } else if (s_alarm_since_us == 0) {
            s_alarm_since_us = now;
        }

        bool downgrade = alarm_level < 3 &&
                         (now - s_alarm_since_us) >= (int64_t)BOARD_BUZZER_DOWNGRADE_S * 1000000;

        if (s_mode != BUZZER_MODE_ALARM || alarm_level != s_level || downgrade != s_downgraded) {
            s_level = alarm_level;
            s_downgraded = downgrade;
            log_alarm = true;
            log_downgrade = downgrade;
            if (downgrade) {
                pat_start(PAT_LOW, PAT_LEN(PAT_LOW), true, BUZZER_MODE_ALARM, now);
            } else if (alarm_level >= 3) {
                pat_start(PAT_L3, PAT_LEN(PAT_L3), false, BUZZER_MODE_ALARM, now);
            } else if (alarm_level == 2) {
                pat_start(PAT_L2, PAT_LEN(PAT_L2), true, BUZZER_MODE_ALARM, now);
            } else {
                pat_start(PAT_L1, PAT_LEN(PAT_L1), true, BUZZER_MODE_ALARM, now);
            }
        }
    }

    sync_tick_locked();
    taskEXIT_CRITICAL(&s_mux);

    buzz_flush();

    if (log_alarm) {
        ESP_LOGI(TAG, "报警鸣叫：L%u%s", (unsigned)alarm_level, log_downgrade ? "（连响 5 分钟，已降为每 30s 一短鸣）" : "");
    }
}

void buzzer_test(uint16_t ms)
{
    if (!s_inited) {
        return;
    }
    if (ms < 50) {
        ms = 50;
    }
    if (ms > 3000) {
        ms = 3000;
    }
    taskENTER_CRITICAL(&s_mux);
    s_test_req_ms = ms;
    sync_tick_locked();
    taskEXIT_CRITICAL(&s_mux);
}

void buzzer_stop(void)
{
    if (!s_inited) {
        return;
    }
    taskENTER_CRITICAL(&s_mux);
    s_stop_req = true;
    sync_tick_locked();
    taskEXIT_CRITICAL(&s_mux);
    buzz_apply(false);
}


bool buzzer_is_alarming(void)
{
    if (!s_inited) {
        return false;
    }
    buzzer_mode_t m = s_mode;
    return m == BUZZER_MODE_ALARM || m == BUZZER_MODE_TEST || m == BUZZER_MODE_NAG;
}

bool buzzer_is_sounding(void)
{
    return s_on;
}

buzzer_mode_t buzzer_mode(void)
{
    return s_mode;
}

#else /* !BOARD_HAS_BUZZER ------------------------------------------------ */

void buzzer_init(void) {}
void buzzer_update(bool occupied, uint32_t occupied_s, uint8_t alarm_level, uint8_t alarm_type)
{
    (void)occupied;
    (void)occupied_s;
    (void)alarm_level;
    (void)alarm_type;
}
void buzzer_test(uint16_t ms) { (void)ms; }
void buzzer_stop(void) {}
bool buzzer_is_alarming(void) { return false; }
bool buzzer_is_sounding(void) { return false; }
buzzer_mode_t buzzer_mode(void) { return BUZZER_MODE_SILENT; }

#endif /* BOARD_HAS_BUZZER */
