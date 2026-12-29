/**
 * app_main.c - 智能起坐报警器固件（P0：NFC 身份 + 压力状态机 + HTTP 上报 + BLE 广播）
 *
 * 依据需求文档 v0.5：
 *   - SW1 松手呼叫，长按 5 秒开启配网
 *   - FR-02/03/04 压力状态机：IDLE / OCCUPIED / LEAVE_PENDING / ALARM / FAULT
 *       离座未归 180 s、久坐 120 min、报警无确认每 180 s 升级 L1->L3
 *   - FR-06 HTTP 上报：机构系统现有接口（equipmentNumber/presenceStatus/connectStatus/battery，HMAC 签名）
 *   - FR-08 BLE 广播：Manufacturer Data 0xFFFF，15 字节自定义数据（附录 B）
 *   - 联调辅助：Wi-Fi/NTP 骨架保留（台架验证用）
 */
#include <stdio.h>
#include <string.h>

#include "board_config.h"
#include "ble_broadcaster.h"
#include "chair_http.h"
#include "chair_report.h"
#include "driver/gpio.h"
#include "esp_pm.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nfc_identity.h"
#include "ota_updater.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "pressure_fsr.h"
#include "app_config.h"
#include "ble_config.h"
#include "buzzer.h"
#include "esp_sleep.h"
#include "esp_attr.h"
#include "esp_system.h"
#include "seat_state_machine.h"
#include "si522a.h"
#include "si522a_acd.h"
#include "time_sync.h"
#include "wifi_manager.h"
#include "watch_udp.h"
#include "mqtt_report.h"
#include "battery_adc.h"

static const char *TAG = "chair_nfc";

#define NFC_READ_ATTEMPTS 8

/* 当前一次 handle_card 的重试次数：正常 NFC_READ_ATTEMPTS(8) 次；降级轮询时只 1 次，
 * 避免 ~300ms 拖慢主循环 */
static int s_card_attempts = NFC_READ_ATTEMPTS;

/* ======================== NFC / ACD ======================== */
static si522a_acd_calib_t s_calib;
static bool s_nfc_present;
static bool s_acd_ready;
static uint32_t s_irq_count;
static uint32_t s_read_miss;
static bool s_miss_quiet;        /* 已打过失卡提示：中间静默，恢复时再提示 */
static uint32_t s_miss_total;    /* 本次异常期间累计误触发次数（恢复时汇报） */
static uint32_t s_last_uid_hash;
static int64_t s_last_uid_us;
static uint32_t s_dup_count;

/* ======================== 业务状态 ======================== */
static seat_fsm_t s_seat;
static RTC_DATA_ATTR bool s_wake_verified;
#define WAKE_VERIFY_NVS_NS  "appcfg"
#define WAKE_VERIFY_NVS_KEY "wake_ok"

static bool wake_verified_nvs_load(void)
{
    nvs_handle_t h;
    uint8_t v = 0;
    bool ok = false;
    if (nvs_open(WAKE_VERIFY_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, WAKE_VERIFY_NVS_KEY, &v) == ESP_OK && v == 1) ok = true;
        nvs_close(h);
    }
    return ok;
}

static void wake_verified_nvs_save(void)
{
    nvs_handle_t h;
    if (nvs_open(WAKE_VERIFY_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_u8(h, WAKE_VERIFY_NVS_KEY, 1) == ESP_OK) nvs_commit(h);
        nvs_close(h);
    }
}
static bool s_sleep_blocked;
static bool s_key_wake;
static TaskHandle_t s_main_task;
static bool s_pressure_fault;   /* 压力链路故障（上报 BLE state=3） */
static bool s_leave_card_pending; /* 卡先读到，等待压力确认本次离座 */
static uint32_t s_press_fail_cnt;   /* 连续采样失败次数（BUG-01：单次抖动不判故障） */
static uint32_t s_press_ok_cnt;
static uint32_t s_acd_spurious;     /* ACD 杂散/低场强中断计数（BUG-04） */
static int s_acd_nocard;            /* 连续"触发但读不到卡"次数（抗干扰） */
static int64_t s_acd_sens_until_us; /* 灵敏度临时上调的到期时间（迟滞保持窗口） */
static int64_t s_acd_probe_next_us;  /* 保持窗口内的主动探测节拍（1 秒一次） */
static volatile bool s_http_online;
#if !BOARD_ENABLE_MQTT_USER_REPORT
static int64_t s_last_http_heartbeat_us;
#endif

static ble_adv_state_t s_ble;
static uint16_t s_ble_seq;
static uint8_t s_equip_bcd[5];

/* ======================== 小工具 ======================== */

static uint32_t uid_hash(const si522a_uid_t *uid)
{
    uint32_t h = 2166136261u;
    for (uint8_t i = 0; i < uid->size; i++) {
        h ^= uid->uid_byte[i];
        h *= 16777619u;
    }
    return h;
}

static void uid_to_string(const si522a_uid_t *uid, char *out, size_t out_len)
{
    size_t pos = 0;
    for (uint8_t i = 0; i < uid->size && pos + 3 < out_len; i++) {
        pos += snprintf(out + pos, out_len - pos, (i == 0) ? "%02X" : " %02X", uid->uid_byte[i]);
    }
}

/* 设备编号字符串 -> 10 位 BCD 大端（附录 B） */
static void equip_to_bcd(const char *num, uint8_t out[5])
{
    memset(out, 0, 5);
    if (num == NULL) {
        return;
    }
    char digits[11] = {0};
    int n = 0;
    for (const char *p = num; *p && n < 10; p++) {
        if (*p >= '0' && *p <= '9') {
            digits[n++] = *p;
        }
    }
    while (n < 10) {   /* 不足 10 位，前面补 0 */
        memmove(digits + 1, digits, (size_t)n);
        digits[0] = '0';
        n++;
    }
    for (int i = 0; i < 5; i++) {
        out[i] = (uint8_t)(((digits[i * 2] - '0') << 4) | (digits[i * 2 + 1] - '0'));
    }
}

/* ======================== BLE 广播 ======================== */

static uint8_t seat_state_to_ble(const seat_fsm_t *f)
{
    switch (f->state) {
    case SEAT_STATE_IDLE:
        return 0;
    case SEAT_STATE_OCCUPIED:
        return 1;
    case SEAT_STATE_ALARM:
        return 2;
    case SEAT_STATE_FAULT:
        return 3;
    case SEAT_STATE_LEAVE_PENDING:
        return 0;
    default:
        return 0;
    }
}

static void ble_update(void)
{
    s_ble.state = seat_state_to_ble(&s_seat);
    s_ble.alarm_type = (s_seat.state == SEAT_STATE_ALARM) ? s_seat.alarm_type : 0;
    s_ble.alarm_level = s_seat.alarm_level;
    s_ble.battery = battery_ble_value();   /* 1S 锂电 + 1M/1M 分压，见 battery_adc.c */
    s_ble.bound = 1;    /* 2026-11-19 取消绑卡：任意卡可用，广播固定为"已绑定" */
    s_ble.fw_ver = BOARD_FW_VERSION_NIBBLE;
    memcpy(s_ble.equip_bcd, s_equip_bcd, 5);
    s_ble_seq++;
    s_ble.seq = s_ble_seq;
    ble_broadcaster_update(&s_ble);
}

static void pressure_poll(void);
static void seat_event_handle(seat_event_t ev, const pressure_sample_t *s, uint8_t prev_alarm_type);

/* BLE 配置通道 'Q' 命令的状态行（扩展版：字段只往后加，老解析不受影响）；
 * 版本号不因为这条格式变化而改动，小程序按"接了第 7 段没有"判断能力：
 *   6 段（老）: OK:ST,<state>,<alarm_type>,<level>,<battery>,<bound>,<fw>
 *   10 段:      OK:ST,<state>,<alarm_type>,<level>,<battery>,<bound>,<fw>,
 *                     <last_alarm_s>,<wifi_online>,<occupied_s>
 *   11 段:      以上 + <buz>（1=蜂鸣器正在鸣叫/试鸣，0=静音）
 * battery=255 表示电量未知（没接电池 / 采样失败），小程序显示"未知"；
 * last_alarm_s 报警中实时增长，刷卡解除后保留最后一次的值（小程序据此显示「已解除，持续 X」）；
 * wifi_online=1 表示已连上 Wi-Fi 并拿到 IP（小程序配网后轮询这一位，最长 30 s）。 */
static uint32_t s_last_alarm_s;   /* 最近一次报警的持续秒数（解除后保留） */

/* HTTP 上报的 battery 字段：没接电池/采样失败时传 -1（协议里"不带这个字段"），
 * 接了电池就传 0..100。battery_percent() 内部已经做了"没接=UNKNOWN"的判断。 */
static int http_battery_value(void)
{
    return battery_percent();
}

static const char *ble_status_line(void)
{
    static char line[104];
    uint8_t st = seat_state_to_ble(&s_seat);
    uint8_t alarm = (s_seat.state == SEAT_STATE_ALARM) ? s_seat.alarm_type : 0;
    uint8_t lvl = (s_seat.state == SEAT_STATE_ALARM) ? s_seat.alarm_level : 0;

    /* 报警时长：久坐看"已就座时长"，离座未归看"已离座时长"（seat_fsm 里都在累计） */
    if (alarm != 0) {
        s_last_alarm_s = (alarm == 2) ? s_seat.occupied_total_s : s_seat.leave_total_s;
    }
    /* 按需 Wi-Fi 方案下，平时射频是关的，"wifi_online" 语义改为
     * 「最近一次联网成功」（见通信协议 v1.1 第 3 节代价 ③），
     * 否则小程序会一直显示离线，其实数据已经上传过了。 */
    uint8_t wifi = (wifi_manager_is_connected() || mqtt_report_last_ok_ts() != 0) ? 1u : 0u;

    snprintf(line, sizeof(line), "OK:ST,%u,%u,%u,%u,%u,%s,%lu,%u,%lu,%u",
             (unsigned)st, (unsigned)alarm, (unsigned)lvl, (unsigned)battery_ble_value(), 1u,
             BOARD_FW_VERSION,
             (unsigned long)s_last_alarm_s, (unsigned)wifi,
             (unsigned long)s_seat.occupied_total_s,
             buzzer_is_alarming() ? 1u : 0u);
    return line;
}

/* ======================== 身份处理 ======================== */

/* 任意卡可确认本次离座或已有报警。没有可确认的事件时只记日志。 */
static void identity_on_card(const si522a_uid_t *uid)
{
    uint8_t digest[NFC_ID_DIGEST_LEN];
    nfc_id_digest(uid->uid_byte, uid->size, digest);
    char hex[17];
    nfc_id_digest_hex(digest, hex);

    const uint8_t alarm_type = s_seat.alarm_type;
    if (seat_fsm_confirm(&s_seat) == SEAT_EV_CONFIRM) {
        ESP_LOGI(TAG, "【%s确认】刷卡成功（摘要=%s）", alarm_type ? "报警" : "离座", hex);
        seat_event_handle(SEAT_EV_CONFIRM, NULL, alarm_type);
    } else {
        if (s_seat.state == SEAT_STATE_OCCUPIED && !s_pressure_fault) {
            pressure_sample_t sample;
            if (pressure_read(&sample) == ESP_OK && sample.g_us <= BOARD_PRESSURE_LEAVE_G_US) {
                s_leave_card_pending = true;
                ESP_LOGI(TAG, "【刷卡】已读到卡，等待确认离座（摘要=%s）", hex);
                return;
            }
        }
        ESP_LOGI(TAG, "【刷卡】卡号摘要=%s（任意卡可用，无需绑定）", hex);
    }
}

/* ======================== 读卡 ======================== */

static bool handle_card(void)
{
    si522a_uid_t uid = {0};
    si522a_status_t last_status = SI522A_ERR;
    bool ok = false;

    for (int attempt = 0; attempt < s_card_attempts; attempt++) {
        uint8_t atqa[2] = {0};
        uint8_t atqa_size = sizeof(atqa);
        last_status = si522a_picc_wakeup_a(atqa, &atqa_size);
        if (last_status == SI522A_OK || last_status == SI522A_COLLISION) {
            ok = si522a_picc_read_card_serial(&uid);
            if (!ok) {
                last_status = SI522A_ERR;
            }
        }
        if (ok) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(15));
    }

    /* 弱耦合场景（手机模拟卡、卡贴偏、隔壳）常常第一轮全超时，
     * 重新配置一次模拟前端后再补两轮，成功率明显提升 */
    if (!ok) {
        si522a_reader_config_a();
        for (int attempt = 0; attempt < 2 && !ok; attempt++) {
            uint8_t atqa[2] = {0};
            uint8_t atqa_size = sizeof(atqa);
            last_status = si522a_picc_wakeup_a(atqa, &atqa_size);
            if (last_status == SI522A_OK || last_status == SI522A_COLLISION) {
                ok = si522a_picc_read_card_serial(&uid);
                if (!ok) {
                    last_status = SI522A_ERR;
                }
            }
            if (!ok) {
                vTaskDelay(pdMS_TO_TICKS(15));
            }
        }
    }

    if (!ok) {
        s_read_miss++;
        /* 卡片被拿走的瞬间，场强回升同样会触发 ACD 中断；这时读卡必然 Timeout。
         * 刚读卡成功过（15 秒内）就把这类触发当作"卡片离开"，安静处理，避免刷屏。 */
        bool just_left = (s_last_uid_us > 0) &&
                         (esp_timer_get_time() - s_last_uid_us < 15LL * 1000 * 1000);
        if (just_left) {
            if (s_read_miss == 1) {
                ESP_LOGD(TAG, "卡片离开感应区（拿卡触发的 ACD 中断，属正常）");
            }
        } else if (!s_miss_quiet) {
            /* 日志降噪：只在"进入异常"时提示一次，之后静默
             * （心跳行里的"触发N次"仍能看到计数增长），恢复时再提示。 */
            s_miss_quiet = true;
            s_miss_total = s_read_miss;
            ESP_LOGW(TAG, "ACD 持续触发但读不到卡，已进入静默（状态=%s）；"
                          "恢复读卡后会自动提示",
                     si522a_status_name(last_status));
        } else {
            s_miss_total = s_read_miss;
        }
        return false;
    }
    s_read_miss = 0;
    if (s_miss_quiet) {
        s_miss_quiet = false;
        ESP_LOGI(TAG, "ACD 读卡已恢复（此前连续误触发 %lu 次）",
                 (unsigned long)s_miss_total);
        s_miss_total = 0;
    }

    uint32_t hash = uid_hash(&uid);
    int64_t now = esp_timer_get_time();
    bool repeated = (hash == s_last_uid_hash) &&
                    (now - s_last_uid_us < (int64_t)BOARD_NFC_SAME_CARD_COOLDOWN_MS * 1000);

    if (repeated) {
        s_dup_count++;
    } else {
        char uid_str[40];
        uint8_t type = si522a_picc_get_type(uid.sak);
        uid_to_string(&uid, uid_str, sizeof(uid_str));
        ESP_LOGI(TAG, "读卡成功: UID=%s SAK=0x%02X 类型=%s", uid_str, uid.sak,
                 si522a_picc_get_type_name(type));
        if (s_dup_count > 0) {
            ESP_LOGI(TAG, "上次冷却期内共抑制 %lu 次重复读取", (unsigned long)s_dup_count);
            s_dup_count = 0;
        }
        identity_on_card(&uid);
        s_last_uid_hash = hash;
        s_last_uid_us = now;
    }

    si522a_picc_halt_a();
    return true;
}

/* 事件入队前同步刚变化的座椅状态和报警级别。 */
static void mqtt_sync_state_one(void)
{
#if BOARD_ENABLE_MQTT_USER_REPORT
    bool alarm = (s_seat.state == SEAT_STATE_ALARM);
    mqtt_report_set_state(seat_state_to_ble(&s_seat),
                          alarm ? s_seat.alarm_type : 0,
                          alarm ? s_seat.alarm_level : 0);
#endif
}
/* ======================== 压力 / 状态机 ======================== */

static void seat_event_handle(seat_event_t ev, const pressure_sample_t *s, uint8_t prev_alarm_type)
{
    mqtt_sync_state_one();
    if (ev == SEAT_EV_LEAVE || ev == SEAT_EV_ALARM_LEAVE ||
        ev == SEAT_EV_ALARM_SEDENTARY || ev == SEAT_EV_ESCALATE) {
        wifi_manager_set_card_grace(true);
    }
    switch (ev) {
    case SEAT_EV_SIT: {
        ESP_LOGI(TAG, "【坐下】SIT_DOWN（mV=%d G=%.1fµS 力≈%.0fg）", s->mv, (double)s->g_us,
                 (double)s->force_g);
        chair_http_report("occupied", "ONLINE", http_battery_value());
        mqtt_report_event(MQTT_EVT_SIT_DOWN, 0);
        break;
    }
    case SEAT_EV_LEAVE: {
        ESP_LOGI(TAG, "【离开】STAND_UP（mV=%d G=%.1fµS）", s->mv, (double)s->g_us);
        chair_http_report("empty", "ONLINE", http_battery_value());
        /* dur = 这次坐了多少秒：后台用 sit_down/stand_up 的 ts 差还原，dur 只做冗余校验 */
        mqtt_report_event(MQTT_EVT_STAND_UP, s_seat.occupied_total_s);
        break;
    }
    case SEAT_EV_ALARM_LEAVE: {
        ESP_LOGW(TAG, "【报警】离座未归：离座 %lu 秒，L%u", (unsigned long)s_seat.leave_total_s,
                 s_seat.alarm_level);
        mqtt_report_event(MQTT_EVT_LEAVE_ALARM, s_seat.leave_total_s);
        watch_udp_alarm(WATCH_ALARM_LEAVE, s_seat.alarm_level);
        break;
    }
    case SEAT_EV_ALARM_SEDENTARY: {
        ESP_LOGW(TAG, "【报警】久坐：已坐 %lu 分钟，L%u", (unsigned long)(s_seat.occupied_total_s / 60),
                 s_seat.alarm_level);
        mqtt_report_event(MQTT_EVT_SEDENTARY_ALARM, s_seat.occupied_total_s);
        watch_udp_alarm(WATCH_ALARM_SEDENTARY, s_seat.alarm_level);
        break;
    }
    case SEAT_EV_ESCALATE: {
        ESP_LOGW(TAG, "【报警升级】%s -> L%u（无护工确认）",
                 s_seat.alarm_type == 1 ? "离座未归" : "久坐", s_seat.alarm_level);
        mqtt_report_event(MQTT_EVT_ALARM_ESCALATE, 0);
        watch_udp_upgrade(s_seat.alarm_level);
        break;
    }
    case SEAT_EV_RETURN: {
        ESP_LOGI(TAG, "【报警解除】回座（上次报警类型=%u）", prev_alarm_type);
        chair_http_report("occupied", "ONLINE", http_battery_value());
        /* 报警结束统一发 alarm_confirm：dur 是这次报警持续了多久 */
        mqtt_report_event(MQTT_EVT_ALARM_CONFIRM,
                          (prev_alarm_type == 2) ? s_seat.occupied_total_s : s_seat.leave_total_s);
        watch_udp_clear();
        break;
    }
    case SEAT_EV_ALARM_CLEARED: {
        /* BUG-02：人已经离开（久坐报警离座即解除），必须上报 empty 而不是 occupied */
        ESP_LOGI(TAG, "【报警解除】离座（上次报警类型=%u）", prev_alarm_type);
        chair_http_report("empty", "ONLINE", http_battery_value());
        mqtt_report_event(MQTT_EVT_ALARM_CONFIRM,
                          (prev_alarm_type == 2) ? s_seat.occupied_total_s : s_seat.leave_total_s);
        watch_udp_clear();
        break;
    }
    case SEAT_EV_CONFIRM: {
        buzzer_stop();
        watch_udp_card_confirm();
        if (prev_alarm_type != 0) {
            mqtt_report_event(MQTT_EVT_ALARM_CONFIRM,
                              prev_alarm_type == 2 ? s_seat.occupied_total_s : s_seat.leave_total_s);
        }
        break;
    }
    case SEAT_EV_FAULT:
        mqtt_report_event(MQTT_EVT_SENSOR_FAULT, 0);
        break;
    case SEAT_EV_NONE:
    default:
        break;
    }
    ble_update();
}


static void pressure_poll(void)
{
    pressure_sample_t s;
    if (pressure_read(&s) != ESP_OK) {
        s_leave_card_pending = false;
        s_seat.sit_candidate_us = 0;
        s_seat.leave_candidate_us = 0;
        /* BUG-01：单次抖动不判故障，连续 5 次失败（≈1s）才认为链路坏，
         * 且故障只置标志位、不覆盖报警状态（seat_fsm 内部处理）。 */
        s_press_ok_cnt = 0;
        if (++s_press_fail_cnt >= 5 && !s_pressure_fault) {
            s_pressure_fault = true;
            seat_fsm_set_fault(&s_seat, true);
            chair_http_set_fault(true);
            mqtt_report_event(MQTT_EVT_SENSOR_FAULT, 0);
            ble_update();
            ESP_LOGW(TAG, "压力采样连续 %u 次失败，标记传感器故障（不覆盖报警）",
                     (unsigned)s_press_fail_cnt);
        }
        return;
    }
    s_press_fail_cnt = 0;
    if (s_pressure_fault) {
        if (++s_press_ok_cnt >= 5) {   /* 连续 5 次成功才解除，防抖回 */
            s_press_ok_cnt = 0;
            s_pressure_fault = false;
            seat_fsm_set_fault(&s_seat, false);
            chair_http_set_fault(false);
            mqtt_report_event(MQTT_EVT_FAULT_CLEAR, 0);
            ble_update();
            ESP_LOGI(TAG, "压力采样恢复，故障状态解除");
        }
    } else {
        s_press_ok_cnt = 0;
    }

#if BOARD_DEBUG_VOFA
    /* VOFA+ 调试通道：FireWater 文本协议，每 100ms 一行三通道（mV, G, 力g） */
    static int64_t s_vofa_us;
    int64_t vofa_now = esp_timer_get_time();
    if (vofa_now - s_vofa_us >= 100000) {
        s_vofa_us = vofa_now;
        printf("vofa:%.1f,%.1f,%.1f\n", (double)s.mv, (double)s.g_us, (double)s.force_g);
    }
#endif

    /* 中间区只维持已确认的状态，不能延续坐下或离开的候选计时。 */
    const bool seated = s_seat.state == SEAT_STATE_OCCUPIED ||
                        (s_seat.state == SEAT_STATE_ALARM && s_seat.alarm_type == 2);
    const bool occupied = seated ? s.g_us > BOARD_PRESSURE_LEAVE_G_US
                                 : s.g_us >= BOARD_PRESSURE_PRESS_G_US;
    if (occupied && !s_key_wake && esp_timer_get_time() < 3000000 && esp_reset_reason() == ESP_RST_DEEPSLEEP) {
        if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_GPIO && !s_wake_verified) {
            s_wake_verified = true;
            wake_verified_nvs_save();
            ESP_LOGI(TAG, "GPIO5 唤醒后 ADC 检测到压力");
        } else if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER && !s_sleep_blocked) {
            s_sleep_blocked = true;
            ESP_LOGW(TAG, "定时唤醒时检测到压力，暂停深睡，检查 GPIO5");
        }
    }
    /* 定时唤醒后 ADC 读数正常且为空座：说明压力采集链路正常、空座时 GPIO5 未被误拉高，
     * 自动完成首次长睡验证。无需人工按压 FSR；若定时唤醒却测到压力，走上面的
     * s_sleep_blocked 分支，不会误判为已验证。 */
    if (!occupied && !s_key_wake && !s_wake_verified &&
        esp_timer_get_time() < 3000000 && esp_reset_reason() == ESP_RST_DEEPSLEEP &&
        esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER) {
        s_wake_verified = true;
        wake_verified_nvs_save();
        ESP_LOGI(TAG, "空座定时唤醒校验通过，解锁长深睡");
    }
    if (occupied) {
        s_leave_card_pending = false;
    }

    /* 缓存压力估算值，供下一条状态或心跳上报取用。 */
    chair_http_set_pressure((int)(s.force_g + 0.5f));

    uint8_t prev_alarm_type = s_seat.alarm_type;
    seat_event_t ev = seat_fsm_update(&s_seat, occupied,
                                      app_cfg_sit_stable_ms(), app_cfg_leave_stable_ms(),
                                      app_cfg_leave_alarm_s(), app_cfg_sedentary_min(),
                                      app_cfg_escalate_s());
    if (ev != SEAT_EV_NONE) {
        seat_event_handle(ev, &s, prev_alarm_type);
    }
    if (ev == SEAT_EV_LEAVE && s_leave_card_pending) {
        s_leave_card_pending = false;
        if (seat_fsm_confirm(&s_seat) == SEAT_EV_CONFIRM) {
            ESP_LOGI(TAG, "【离座确认】刷卡成功");
            seat_event_handle(SEAT_EV_CONFIRM, NULL, 0);
        }
    }
}

/* ======================== 网络辅助 ======================== */

/* 联网初始化放到独立任务：Wi-Fi 连接/重连可能要几十秒，
 * 绝不能阻塞主循环（否则压力采样与 VOFA 波形输出会被饿死）。 */
static void net_init_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "按需 Wi-Fi 模式：不在开机时常连，等上报窗口开网");
    vTaskDelete(NULL);
}

/* ==================== 软件低功耗：事件驱动 ==================== */
/* 主循环原来每 20ms 轮询一次（NFC 寄存器/WiFi/HTTP/时间同步全都空转），
 * 任务永远不 idle，系统进不了 Light Sleep。改成：
 *   - 200ms 周期 esp_timer 唤醒（就是压力采样周期，5Hz 不变）；
 *   - NFC IRQ 用 GPIO 边沿中断唤醒；
 *   - 其余时间主任务阻塞等待通知，CPU 空闲时由 PM 自动进 Light Sleep。 */
enum { WAKE_SAMPLE = 1U, WAKE_NFC = 2U, KEY_CALL = 4U, KEY_CONFIG = 8U };
static TaskHandle_t s_key_task;
static volatile bool s_key_busy;

static void key_isr(void *arg)
{
    BaseType_t higher = pdFALSE;
    gpio_intr_disable(BOARD_KEY_GPIO);
    s_key_busy = true;
    vTaskNotifyGiveFromISR(s_key_task, &higher);
    if (higher) portYIELD_FROM_ISR();
}

static uint32_t key_action(int64_t elapsed, bool down, bool sent)
{
    if (sent || elapsed < 30000) return 0;
    if (elapsed >= 5000000) return KEY_CONFIG;
    return down ? 0 : KEY_CALL;
}

static void key_task(void *arg)
{
    bool wake = s_key_wake;
    if (!wake) {
        /* 冷启动时已按住或线路短接不能产生虚假的求助或配网事件。 */
        if (!gpio_get_level(BOARD_KEY_GPIO)) ESP_LOGW(TAG, "SW1 上电低电平，等待松开");
        do {
            while (!gpio_get_level(BOARD_KEY_GPIO)) vTaskDelay(pdMS_TO_TICKS(100));
            vTaskDelay(pdMS_TO_TICKS(30));
        } while (!gpio_get_level(BOARD_KEY_GPIO));
    }
    ESP_ERROR_CHECK(gpio_wakeup_enable(BOARD_KEY_GPIO, GPIO_INTR_LOW_LEVEL));
    ESP_ERROR_CHECK(esp_sleep_enable_gpio_wakeup());
    ESP_ERROR_CHECK(gpio_set_intr_type(BOARD_KEY_GPIO, GPIO_INTR_LOW_LEVEL));
    ESP_ERROR_CHECK(gpio_isr_handler_add(BOARD_KEY_GPIO, key_isr, NULL));
    if (wake) {
        gpio_intr_disable(BOARD_KEY_GPIO);
        ulTaskNotifyTake(pdTRUE, 0);
    } else {
        s_key_busy = false;
        ESP_LOGI(TAG, "SW1 已就绪");
    }
    for (;;) {
        if (!wake) ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        s_key_busy = true;
        int64_t start = wake ? 0 : esp_timer_get_time();
        bool sent = false;
        int64_t release = 0;
        for (;;) {
            bool down = gpio_get_level(BOARD_KEY_GPIO) == 0;
            int64_t now = esp_timer_get_time();
            if (down) release = 0;
            else if (!release) release = now;
            bool released = release && now - release >= 30000;
            if (down || released) {
                uint32_t action = key_action((down ? now : release) - start, down, sent);
                if (action) {
                    if (action == KEY_CALL) watch_udp_call();
                    xTaskNotify(s_main_task, action, eSetBits);
                    sent = true;
                }
            }
            if (released) break;
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        ESP_LOGI(TAG, "SW1 松开，按压 %lld ms", (long long)((release - start) / 1000));
        wake = false;
        s_key_busy = false;
        gpio_intr_enable(BOARD_KEY_GPIO);
    }
}

static void key_init(void)
{
    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(err);
    s_key_busy = true;
    ESP_ERROR_CHECK(xTaskCreate(key_task, "sw1", 3072, NULL, 5, &s_key_task) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
}

static esp_timer_handle_t s_tick_timer;
static esp_pm_lock_handle_t s_pm_nfc_lock;
static volatile bool s_nfc_irq_flag;

/* NFC 中断：只记录事件并唤醒主任务，绝不在这里读 SPI（ISR 里不能阻塞） */
static void IRAM_ATTR nfc_irq_isr(void *arg)
{
    (void)arg;
    s_nfc_irq_flag = true;
    BaseType_t woken = pdFALSE;
    xTaskNotifyFromISR(s_main_task, WAKE_NFC, eSetBits, &woken);
    if (woken) {
        portYIELD_FROM_ISR();
    }
}

/* 200ms 节拍：压力采样 + 网络节流检查都挂在里面 */
static void tick_timer_cb(void *arg)
{
    (void)arg;

    if (s_main_task) {
        xTaskNotify(s_main_task, WAKE_SAMPLE, eSetBits);
    }
}

/* ------------ 功耗诊断（定位"静态 3.6mA、实测平均却接近 50mA"） ------------
 * 1 秒采样一次射频开关状态，每分钟打印占空比。
 * 若占空比很低（<10%）却仍然掉电快，说明耗电不在 Wi-Fi 窗口里；
 * 若占空比很高（>30%），说明窗口没关干净或失败重试开得太勤。 */
static uint32_t s_diag_on_s;
static uint32_t s_diag_total_s;
static uint32_t s_diag_irq_last;
static uint32_t s_diag_spur_last;

static void power_diag_cb(void *arg)
{
    (void)arg;
    s_diag_total_s++;
    if (wifi_manager_is_on()) {
        s_diag_on_s++;
    }
    if (s_diag_total_s % 60 == 0) {
        uint32_t pct = (s_diag_on_s * 100) / s_diag_total_s;
        /* NFC 侧每分钟增量：读卡次数（真卡/误读）与杂散中断次数。
         * 杂散中断每次都要 exit ACD + end + arm ACD（硬复位+SPI 配置），
         * 若这条数字不是 0，说明场强/灵敏度配置在有卡扰动下反复触发，
         * 是"射频只开 8% 却依然掉电快"的头号嫌疑。 */
        uint32_t irq_d = s_irq_count - s_diag_irq_last;
        uint32_t spur_d = s_acd_spurious - s_diag_spur_last;
        s_diag_irq_last = s_irq_count;
        s_diag_spur_last = s_acd_spurious;
        ESP_LOGI(TAG, "功耗诊断: 射频开启 %lu/%lu 秒（%lu%%），租约=%d，连接=%d，RSSI=%d，"
                      "空闲堆=%u，ACD=%d，NFC读卡=%lu/分，杂散=%lu/分",
                 (unsigned long)s_diag_on_s, (unsigned long)s_diag_total_s,
                 (unsigned long)pct, wifi_manager_lease_count(),
                 (int)wifi_manager_is_connected(), wifi_manager_get_rssi(),
                 (unsigned)esp_get_free_heap_size(), s_acd_ready ? 1 : 0,
                 (unsigned long)irq_d, (unsigned long)spur_d);
        /* 每 5 分钟打一次 PM 锁清单：任何一把锁计数只增不减（泄漏），
         * CPU 就永远降不到 40MHz、也进不了浅睡，静态电流会从 3.6mA 变 20mA+。 */
#if BOARD_ENABLE_LIGHT_SLEEP
        if ((s_diag_total_s / 60) % 5 == 0) {
            ESP_LOGI(TAG, "电源管理锁（正常应全部为 0）：");
            esp_pm_dump_locks(stdout);
        }
#endif
    }
}

static void lowpower_init(void)
{
#if BOARD_ENABLE_LIGHT_SLEEP
    esp_pm_config_t pm = {
        .max_freq_mhz = BOARD_PM_MAX_FREQ_MHZ,
        .min_freq_mhz = BOARD_PM_MIN_FREQ_MHZ,
        .light_sleep_enable = true,   /* 空闲≥3ms 自动浅睡，靠 RTC 定时器唤醒 */
    };
    esp_err_t err = esp_pm_configure(&pm);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "电源管理配置失败: %s（继续全速运行）", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "电源管理已启用: DFS %d~%dMHz + 自动 Light Sleep（tickless）",
                 BOARD_PM_MIN_FREQ_MHZ, BOARD_PM_MAX_FREQ_MHZ);
    }
    if (esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "nfc", &s_pm_nfc_lock) != ESP_OK) {
        s_pm_nfc_lock = NULL;
    }
#endif
    s_main_task = xTaskGetCurrentTaskHandle();

    const esp_timer_create_args_t targs = {
        .callback = tick_timer_cb,
        .name = "tick200",
    };
    ESP_ERROR_CHECK(esp_timer_create(&targs, &s_tick_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(s_tick_timer, CHAIR_SAMPLE_PERIOD_MS * 1000));

    /* 功耗诊断：1 秒一次，用来算射频占空比。
     * 顺带把复位原因打出来——电池末端电压塌陷时，一开 Wi-Fi 就会欠压复位，
     * 日志里会连续出现 ESP_RST_BROWNOUT，这是"夜里突然失联几小时"的直接证据。 */
    const esp_timer_create_args_t dargs = {
        .callback = power_diag_cb,
        .name = "pwrdiag",
        .skip_unhandled_events = true,
    };
    esp_timer_handle_t diag_timer = NULL;
    if (esp_timer_create(&dargs, &diag_timer) == ESP_OK) {
        esp_timer_start_periodic(diag_timer, 1000 * 1000);
    }
    ESP_LOGI(TAG, "复位原因: %d（%s）", (int)esp_reset_reason(),
             esp_reset_reason() == ESP_RST_BROWNOUT ? "欠压复位" :
             esp_reset_reason() == ESP_RST_POWERON  ? "上电/换电池" :
             esp_reset_reason() == ESP_RST_SW       ? "软件重启" :
             esp_reset_reason() == ESP_RST_PANIC    ? "异常崩溃" :
             esp_reset_reason() == ESP_RST_INT_WDT  ? "中断看门狗" :
             esp_reset_reason() == ESP_RST_TASK_WDT ? "任务看门狗" : "其他");

}

static void nfc_irq_init(void)
{
    esp_err_t ierr = gpio_install_isr_service(0);
    if (ierr != ESP_OK && ierr != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "GPIO ISR 服务安装失败: %s", esp_err_to_name(ierr));
    }
    gpio_set_intr_type(SI522A_PIN_IRQ, GPIO_INTR_NEGEDGE);
    gpio_isr_handler_add(SI522A_PIN_IRQ, nfc_irq_isr, NULL);
}

static void net_poll(void)
{
    wifi_manager_poll();
    s_http_online = wifi_manager_is_connected();
#if !BOARD_ENABLE_MQTT_USER_REPORT
    if (s_http_online) {
        int64_t now = esp_timer_get_time();
        if (now - s_last_http_heartbeat_us >= (int64_t)app_cfg_heartbeat_s() * 1000000) {
            s_last_http_heartbeat_us = now;
            bool still_seated = (s_seat.state == SEAT_STATE_OCCUPIED) ||
                                (s_seat.state == SEAT_STATE_ALARM && s_seat.alarm_type == 2);
            const char *presence = still_seated ? "occupied" : "empty";
            chair_http_report(presence, "ONLINE", http_battery_value());
        }
    }
#endif
    /* 入队不受联网状态限制：没网时命令留在队列里，等 http_worker 下次开窗一起发 */
    chair_http_poll();
    time_sync_poll();
    report_flush();
}

/* ======================== ACD 主循环 ======================== */

static void arm_acd(void)
{
    if (!s_acd_ready) {
        return;
    }
    si522a_acd_prepare(&s_calib);
    si522a_acd_start(&s_calib);
    ESP_LOGD(TAG, "ACD 已武装: CMD=0x%02X DIV=0x%02X IRQ(GPIO%d)电平=%d",
             si522a_read_register(SI522A_REG_COMMAND),
             si522a_read_register(SI522A_REG_DIV_IRQ),
             SI522A_PIN_IRQ, gpio_get_level(SI522A_PIN_IRQ));
}


static bool s_config_closed;
static int64_t s_config_until;

static void open_config(void)
{
    if (s_config_closed) {
        ble_config_init();
        ble_config_set_status_handler(ble_status_line);
        if (ble_broadcaster_init() != ESP_OK) return;
        ble_update();
        s_config_closed = false;
    }
    s_config_until = esp_timer_get_time() + BOARD_CONFIG_WINDOW_S * 1000000LL;
    ESP_LOGI(TAG, "配网开放 %d 秒", BOARD_CONFIG_WINDOW_S);
}

static uint32_t sleep_budget(void)
{
    if (!BOARD_ENABLE_DEEP_SLEEP || s_sleep_blocked || s_key_busy || !s_config_closed || s_nfc_present ||
        s_pressure_fault || s_press_fail_cnt || s_seat.sit_candidate_us || s_seat.alarm_level ||
        s_leave_card_pending || watch_udp_is_active()) return 0;
    if (s_seat.state != SEAT_STATE_IDLE &&
        !(s_seat.state == SEAT_STATE_LEAVE_PENDING &&
          (s_seat.confirmed_alarm || !app_cfg_leave_alarm_s()))) return 0;
    if (wifi_manager_is_on() || wifi_manager_lease_count() || !chair_http_idle()) return 0;
    uint32_t hb = mqtt_report_sleep_budget_s();
    uint32_t ota = ota_sleep_budget_s();
    return hb < ota ? hb : ota;
}

static void idle_power_poll(void)
{
    static int64_t quiet_since;
    int64_t now = esp_timer_get_time();
    if (!s_config_closed && now >= s_config_until) {
        s_config_closed = ble_broadcaster_close_idle();
    }
    if (sleep_budget() < 3) {
        quiet_since = 0;
        return;
    }
    if (!quiet_since) quiet_since = now;
    if (now - quiet_since < 5000000) return;
    quiet_since = 0;

    /* Q3 空座下拉，受压截止后 R7 上拉。只在 Q2 稳定供电后读 IRQ。 */
    pressure_power_set(true);
    vTaskDelay(pdMS_TO_TICKS(BOARD_PRESSURE_SETTLE_MS));
    uint32_t seconds = sleep_budget();
    if (seconds < 3 || gpio_get_level(BOARD_PRESSURE_IRQ_GPIO)) {
        pressure_power_set(false);
        ESP_LOGW(TAG, "暂缓深睡：检查 GPIO5 空座电平和网络状态");
        return;
    }
    /* 首次实测前限制睡眠长度。有效压力唤醒经 ADC 确认后才允许长睡。 */
    if (!s_wake_verified && seconds > 30) seconds = 30;
    esp_err_t err = esp_deep_sleep_enable_gpio_wakeup(1ULL << BOARD_PRESSURE_IRQ_GPIO,
                                                      ESP_GPIO_WAKEUP_GPIO_HIGH);
    if (err == ESP_OK) err = esp_deep_sleep_enable_gpio_wakeup(1ULL << BOARD_KEY_GPIO, ESP_GPIO_WAKEUP_GPIO_LOW);
    if (err == ESP_OK) err = esp_sleep_enable_timer_wakeup(seconds * 1000000ULL);
    if (err == ESP_OK) err = gpio_hold_en(BOARD_PRESSURE_POWER_GPIO);
    if (err == ESP_OK) {
        gpio_deep_sleep_hold_en();
        ESP_LOGI(TAG, "空座深睡 %lu s，GPIO5 高电平唤醒，验证=%d", (unsigned long)seconds, s_wake_verified);
        err = esp_deep_sleep_try_to_start();
    }
    gpio_deep_sleep_hold_dis();
    gpio_hold_dis(BOARD_PRESSURE_POWER_GPIO);
    pressure_power_set(false);
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    ESP_ERROR_CHECK(esp_sleep_enable_gpio_wakeup());
    ESP_LOGW(TAG, "深睡未进入：%s", esp_err_to_name(err));
}

static void run_awake_loop(void)
{
    static bool s_prewarmed;   /* 本轮离座是否已经预热过（避免每 200 ms 重复开网） */
    int64_t last_hb = esp_timer_get_time();
    int64_t last_scan = 0;
    while (true) {
        /* 区分采样节拍和 NFC 唤醒，合并积压节拍，避免重复上电。 */
        uint32_t events = 0;
        xTaskNotifyWait(0, UINT32_MAX, &events, portMAX_DELAY);

        if (events & KEY_CALL) {
            ESP_LOGI(TAG, "SW1 短按，主动呼叫");
            if (!buzzer_is_alarming()) buzzer_test(120);
        }
        if (events & KEY_CONFIG) {
            ESP_LOGI(TAG, "SW1 长按");
            open_config();
        }
        /* 蜂鸣器节奏同步（幂等、200ms 一次）：只依赖状态机，不依赖压力采样是否成功，
         * 传感器坏了也照样能报警；节奏本身由 buzzer 自己的 50ms 定时器推进。 */
        buzzer_update(s_seat.state == SEAT_STATE_OCCUPIED && !s_seat.confirmed_alarm,
                      s_seat.occupied_total_s,
                      (s_seat.state == SEAT_STATE_ALARM) ? s_seat.alarm_level : 0,
                      (s_seat.state == SEAT_STATE_ALARM) ? s_seat.alarm_type : 0);

        /* 电池采样：内部按 BOARD_BATTERY_PERIOD_S(30s) 节流，200ms 调一次几乎零成本。
         * 掉到低电只报一次事件（battery_low_event_consume 读后清零），
         * 之后回到 OK 再掉下去才会再报，避免充电/放电抖动刷屏。 */
        battery_poll();
        if (battery_low_event_consume()) {
            int bpct = battery_percent();
            ESP_LOGW(TAG, "电池低电：%d%%（%d mV）", bpct, battery_mv());
            mqtt_report_event(MQTT_EVT_LOW_BATTERY, (uint32_t)(bpct < 0 ? 0 : bpct));
        }
        /* 电量变化才刷广播：ble_update() 会重发一包，200ms 无脑刷会白白占空口。
         * 电量 30s 才采一次，实际一天也就变几十次。 */
        {
            static uint8_t s_ble_batt = 0xFF;
            uint8_t bv = battery_ble_value();
            if (bv != s_ble_batt) {
                s_ble_batt = bv;
                ble_update();
            }
        }

        /* 把当前状态喂给 MQTT 上报：心跳 / state 快照 / 事件里都要带这三个字段 */
        mqtt_report_set_state(seat_state_to_ble(&s_seat),
                              (s_seat.state == SEAT_STATE_ALARM) ? s_seat.alarm_type : 0,
                              (s_seat.state == SEAT_STATE_ALARM) ? s_seat.alarm_level : 0);

        /* A 方案：离座快到报警点时先把网连上（预热）。
         * 报警一旦发生就直接在这条连接上发出去，省掉关联 2.9 s + TLS 1.5~4.8 s。
         * 每个离座过程只预热一次；人回来了（状态变了）就把标志清掉。 */
        if (s_seat.state == SEAT_STATE_LEAVE_PENDING) {
            uint32_t alarm_s = app_cfg_leave_alarm_s();
            uint32_t left_s = s_seat.leave_total_s;
            if (!s_seat.confirmed_alarm && !s_prewarmed && alarm_s > left_s &&
                (alarm_s - left_s) <= (uint32_t)BOARD_PREWARM_LEAD_S) {
                s_prewarmed = true;
                mqtt_report_prewarm();
            }
        } else if (s_seat.state != SEAT_STATE_ALARM) {
            s_prewarmed = false;
        }

        if (s_acd_ready) {
            /* 三个来源都要看：GPIO 中断标志、IRQ 引脚电平、芯片中断寄存器。
             * ACD 触发后芯片会自动退出 ACD，IRQ 引脚不一定保持低电平，
             * 只靠引脚会漏掉事件（表现为 DIV=0x40 但“触发0次”）。 */
            if (s_nfc_irq_flag || gpio_get_level(SI522A_PIN_IRQ) == 0 ||
                si522a_acd_irq_pending()) {
                /* BUG-04：先读中断类型再决定要不要读卡。
                 * kind=0 表示低场强/振荡器/看门狗之类的杂散事件，
                 * 这类中断不是卡引起的，读卡必然失败、还会刷屏。 */
                s_nfc_irq_flag = false;
                if (s_pm_nfc_lock) {
                    esp_pm_lock_acquire(s_pm_nfc_lock);   /* 读卡期间不允许降频/浅睡 */
                }
                uint8_t kind = si522a_acd_read_irq();
                si522a_acd_exit();
                si522a_acd_end();
                if (kind == 0) {
                    if (++s_acd_spurious % 20 == 1) {
                        ESP_LOGW(TAG, "ACD 杂散中断（低场强/看门狗），累计 %lu 次；"
                                       "检查天线附近金属/手，或降低 ACD 灵敏度",
                                 (unsigned long)s_acd_spurious);
                    }
                    arm_acd();
                } else {
                    s_irq_count++;
                    /* ACD 触发后芯片已自动退出 ACD，模拟前端停在半睡状态，
                     * 直接发 WUPA 会一直 Timeout。先硬复位再配 Reader 最稳。 */
                    si522a_hard_reset();
                    si522a_reader_config_a();
                    bool ok = handle_card();
                    if (ok) {
                        if (s_acd_nocard > 0 ||
                            si522a_acd_get_sensitivity() != BOARD_ACD_SENSITIVITY) {
                            si522a_acd_set_sensitivity(BOARD_ACD_SENSITIVITY);
                            ESP_LOGI(TAG, "ACD 已恢复正常灵敏度 0x%02X",
                                     BOARD_ACD_SENSITIVITY);
                        }
                        s_acd_nocard = 0;
                        s_acd_sens_until_us = 0;
                        s_acd_probe_next_us = 0;
                    } else {
                        s_acd_nocard++;
                        /* 金属/手靠近会扰动场强：连续误触发时逐步降低灵敏度，
                         * 只读卡失败才算误触发，真正有卡读得到就不会走这里。 */
                        if (s_acd_nocard >= 5) {
                            int64_t tnow = esp_timer_get_time();
                            uint8_t cur = si522a_acd_get_sensitivity();
                            if (cur < 0x38) {
                                uint8_t next = (uint8_t)(cur + 0x08);
                                si522a_acd_set_sensitivity(next);
                                /* 迟滞保持 60 秒：金属扰动被更高门限压住，期间不再
                                 * 来回跳档；窗口内每秒主动探测一次，保证真卡照读。 */
                                s_acd_sens_until_us = tnow + 60LL * 1000 * 1000;
                                s_acd_probe_next_us = tnow;
                                ESP_LOGW(TAG, "ACD 抗干扰：连续 %d 次误触发，灵敏度 "
                                              "0x%02X -> 0x%02X，保持 60 秒（期间每秒主动探测）",
                                         s_acd_nocard, cur, next);
                            } else {
                                /* 已到 0x38 上限：不再重做 ACD 自动校准
                                 * （卡/金属还在天线时校准会把"有卡场强"学成无卡基准，
                                 *  基准被污染后 ACD 再也触发不了，只能重启恢复）。
                                 * 做法：维持 0x38，延长 60 秒保持窗口，期间每秒主动探测照常读卡。 */
                                s_acd_sens_until_us = tnow + 60LL * 1000 * 1000;
                                s_acd_probe_next_us = tnow;
                                ESP_LOGW(TAG, "ACD 抗干扰：灵敏度已到上限（0x%02X），"
                                              "维持 60 秒并每秒主动探测（不重校准，避免污染基准）",
                                         cur);
                            }
                            s_acd_nocard = 0;
                        }
                        /* 读不到卡时统一退避 800ms：
                         * 卡/手/金属还在场时立刻重新 arm，会马上又触发，
                         * 形成"触发→读卡→失败→重进 ACD"的每秒几十次热循环。 */
                        vTaskDelay(pdMS_TO_TICKS(800));
                    }
                    arm_acd();
                }
                if (s_pm_nfc_lock) {
                    esp_pm_lock_release(s_pm_nfc_lock);
                }
            }
        } else if (s_nfc_present) {
            /* ACD 校准失败降级：每次 200ms 节拍主动 REQA/WUPA 寻卡 */
            int64_t tscan = esp_timer_get_time();
            if (tscan - last_scan >= 300 * 1000) {
                last_scan = tscan;
                /* 降级轮询每周期只探 1 次（5 次重试会把主循环拖到 ~300ms） */
                s_card_attempts = 1;
                if (s_pm_nfc_lock) {
                    esp_pm_lock_acquire(s_pm_nfc_lock);
                }
                si522a_antenna_on();
                handle_card();
                /* 探完立刻关场：Reader 模式下 13.56MHz 载波常开要 50~100mA，
                 * 每隔 300ms 只探一次却让场一直开着，等于 100% 占空比满载。
                 * ACD 模式由芯片自己开关场，这条只影响"校准失败降级轮询"。 */
                si522a_antenna_off();
                if (s_pm_nfc_lock) {
                    esp_pm_lock_release(s_pm_nfc_lock);
                }
                s_card_attempts = NFC_READ_ATTEMPTS;
            }
        }

        /* 灵敏度迟滞窗口：保持 60 秒，期间每秒主动 WUPA 探测一次；
         * 到期（60 秒内没探到卡）就回默认，避免永久变钝。 */
        if (s_acd_ready && si522a_acd_get_sensitivity() != BOARD_ACD_SENSITIVITY) {
            int64_t tnow = esp_timer_get_time();
            if (s_acd_sens_until_us > 0 && tnow >= s_acd_sens_until_us) {
                uint8_t cur = si522a_acd_get_sensitivity();
                si522a_acd_set_sensitivity(BOARD_ACD_SENSITIVITY);
                s_acd_sens_until_us = 0;
                s_acd_probe_next_us = 0;
                ESP_LOGI(TAG, "ACD 灵敏度回退 0x%02X -> 0x%02X（60 秒保持结束）",
                         cur, BOARD_ACD_SENSITIVITY);
                if (s_acd_ready) {
                    arm_acd();
                }
            } else if (s_acd_ready && tnow >= s_acd_probe_next_us) {
                /* 主动探测：ACD 门限抬高后，原地卡片可能不再触发 ACD，
                 * 每秒自己 WUPA 一次，保证真卡仍然 1 秒内可读。 */
                s_acd_probe_next_us = tnow + 1000000;
                if (s_pm_nfc_lock) {
                    esp_pm_lock_acquire(s_pm_nfc_lock);
                }
                si522a_acd_exit();
                si522a_acd_end();
                si522a_reader_config_a();
                s_card_attempts = 1;
                bool probed = handle_card();
                s_card_attempts = NFC_READ_ATTEMPTS;
                if (probed) {
                    uint8_t cur = si522a_acd_get_sensitivity();
                    si522a_acd_set_sensitivity(BOARD_ACD_SENSITIVITY);
                    s_acd_sens_until_us = 0;
                    s_acd_probe_next_us = 0;
                    s_acd_nocard = 0;
                    ESP_LOGI(TAG, "主动探测读到卡，ACD 灵敏度恢复 0x%02X -> 0x%02X",
                             cur, BOARD_ACD_SENSITIVITY);
                }
                arm_acd();
                if (s_pm_nfc_lock) {
                    esp_pm_lock_release(s_pm_nfc_lock);
                }
            }
        }

#if BOARD_DEBUG_NFC_READER_DIAG
        /* 临时诊断：纯 Reader 模式每 300ms 发一次 WUPA，不碰 ACD。
         * 用来隔离“ACD 配置/校准坏了”还是“射频/硬件坏了”。
         * 注意：打开后芯片会一直停在 Reader 模式，ACD 不触发、日志刷屏。 */
        if (s_nfc_present) {
            static int64_t last_probe;
            static bool reader_ready;
            int64_t tp = esp_timer_get_time();
            if (tp - last_probe >= 300000) {
                last_probe = tp;
                if (!reader_ready) {
                    reader_ready = true;
                    si522a_hard_reset();
                    si522a_reader_config_a();
                    ESP_LOGW(TAG, "诊断: 已切换纯 Reader 模式（绕过 ACD），请把卡放上天线");
                }
                if (s_pm_nfc_lock) esp_pm_lock_acquire(s_pm_nfc_lock);
                uint8_t atqa[2] = {0}; uint8_t asz = sizeof(atqa);
                si522a_status_t st = si522a_picc_wakeup_a(atqa, &asz);
                if (st == SI522A_OK || st == SI522A_COLLISION) {
                    si522a_uid_t u = {0};
                    bool ok = si522a_picc_read_card_serial(&u);
                    ESP_LOGW(TAG, "诊断[Reader]: WUPA ok ATQA=%02X%02X 读UID=%s",
                             atqa[1], atqa[0], ok ? "成功" : "失败");
                    if (ok) {
                        char s[40]; uid_to_string(&u, s, sizeof(s));
                        ESP_LOGW(TAG, "诊断[Reader]: UID=%s SAK=0x%02X（Reader 模式可读！）",
                                 s, u.sak);
                    }
                    si522a_picc_halt_a();
                } else if ((esp_timer_get_time() >> 20 & 3) == 0) {
                    ESP_LOGW(TAG, "诊断[Reader]: 无卡应答 status=%s CMD=0x%02X TX=0x%02X",
                             si522a_status_name(st),
                             si522a_read_register(SI522A_REG_COMMAND),
                             si522a_read_register(SI522A_REG_TX_CONTROL));
                }
                if (s_pm_nfc_lock) esp_pm_lock_release(s_pm_nfc_lock);
            }
        }
#endif /* BOARD_DEBUG_NFC_READER_DIAG */

        if (events & WAKE_SAMPLE) {
            pressure_poll();
        }
        net_poll();
        ota_updater_confirm_healthy();
        if (events & WAKE_SAMPLE) idle_power_poll();


        int64_t now = esp_timer_get_time();
        /* 状态行降噪：只在"关键变化"或 5 分钟一次时才打印，
         * 避免每 10 秒刷一条。关键变化 = 坐起状态/报警等级/绑定/在线状态。 */
        static uint8_t hb_state = 0xFF, hb_alarm = 0xFF, hb_online = 0xFF;
        uint8_t cur_state = (uint8_t)s_seat.state;
        uint8_t cur_alarm = s_seat.alarm_level;
        uint8_t cur_online = s_http_online ? 1 : 0;
        bool hb_changed = (cur_state != hb_state) || (cur_alarm != hb_alarm) ||
                          (cur_online != hb_online);
        if (hb_changed || now - last_hb >= 300LL * 1000 * 1000) {
            last_hb = now;
            hb_state = cur_state;
            hb_alarm = cur_alarm;
            hb_online = cur_online;
            ESP_LOGI(TAG, "状态: %s 报警L%u 触发%lu次 队列%d HTTP=%s "
                          "| NFC=%s",
                     seat_state_name(s_seat.state), s_seat.alarm_level, (unsigned long)s_irq_count,
                     chair_http_pending(), s_http_online ? "在线" : "离线",
                     s_acd_ready ? "ACD" : (s_nfc_present ? "轮询" : "未识别"));
        }
    }
}

/* ======================== 初始化 ======================== */

static void nfc_init(void)
{
    esp_err_t err = si522a_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Si522A 初始化失败: %s", esp_err_to_name(err));
        return;
    }
    si522a_write_register(SI522A_REG_PAGE_SEL, 0x00);
    uint8_t version = 0;
    for (int i = 0; i < 5; i++) {
        version = si522a_read_register(SI522A_REG_VERSION);
        if (version == BOARD_NFC_VERSION_EXPECTED) {
            break;
        }
        si522a_hard_reset();
        si522a_write_register(SI522A_REG_PAGE_SEL, 0x00);
    }
    ESP_LOGI(TAG, "Si522A 版本寄存器 0x37 = 0x%02X%s", version,
             version == BOARD_NFC_VERSION_EXPECTED ? "（SPI 通信正常）" : "（异常！检查接线）");
    if (version != BOARD_NFC_VERSION_EXPECTED) {
        si522a_antenna_off();
        ESP_LOGW(TAG, "未识别 Si522A，本次启动跳过寻卡。断电安装后重新启动。");
        return;
    }
    s_nfc_present = true;
    nfc_irq_init();
    if (si522a_acd_auto_calibrate(&s_calib) == ESP_OK) {
        s_acd_ready = true;
        ESP_LOGI(TAG, "ACD 校准完成: GSN=%u K=0x%02X C=0x%02X", (unsigned)s_calib.gsn,
                 s_calib.config_k, s_calib.config_c);
    } else {
        /* 校准失败：配置 Reader 收发参数，退回普通轮询主动寻卡 */
        si522a_reader_config_a();
        ESP_LOGW(TAG, "ACD 校准失败，降级普通轮询（每 300ms 主动寻卡）");
    }
}

void app_main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    /* 串口日志：只保留业务模块 INFO */
    esp_log_level_set("*", ESP_LOG_WARN);
    esp_log_level_set("chair_nfc", ESP_LOG_INFO);
    esp_log_level_set("board", ESP_LOG_INFO);
    esp_log_level_set("si522a_acd", ESP_LOG_INFO);
    esp_log_level_set("pressure", ESP_LOG_INFO);
    esp_log_level_set("wifi_mgr", ESP_LOG_INFO);
    esp_log_level_set("watch_udp", ESP_LOG_INFO);
    esp_log_level_set("time", ESP_LOG_INFO);
    esp_log_level_set("report", ESP_LOG_INFO);
    esp_log_level_set("nfc_id", ESP_LOG_INFO);
    esp_log_level_set("seat", ESP_LOG_INFO);
    esp_log_level_set("http", ESP_LOG_INFO);
    esp_log_level_set("ota", ESP_LOG_INFO);
    esp_log_level_set("ble", ESP_LOG_INFO);
    esp_log_level_set("blecfg", ESP_LOG_INFO);
    esp_log_level_set("mqtt", ESP_LOG_INFO);
    esp_log_level_set("buzzer", ESP_LOG_INFO);
    esp_log_level_set("batt", ESP_LOG_INFO);   /* 电池采样（battery_adc.c 的 TAG） */

#if BOARD_VOFA_PURE
    /* VOFA 纯数据模式：关闭全部日志，串口只保留 FireWater 数据帧 */
    esp_log_level_set("*", ESP_LOG_NONE);
#endif

    ESP_LOGI(TAG, "==== 智能起坐报警器 P0（ESP32-C3 + Si522A + FSR + HTTP + BLE）====");
    board_config_print();
    s_config_closed = esp_reset_reason() == ESP_RST_DEEPSLEEP;
    if (s_config_closed) {
        gpio_deep_sleep_hold_dis();
        gpio_hold_dis(BOARD_PRESSURE_POWER_GPIO);
        s_key_wake = esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_GPIO &&
                     (esp_sleep_get_gpio_wakeup_status() & (1ULL << BOARD_KEY_GPIO));
        ESP_LOGI(TAG, "深睡唤醒：%s", s_key_wake ? "SW1" : esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_GPIO ? "GPIO5" : "定时器");
    }
    ESP_ERROR_CHECK(gpio_set_direction(BOARD_PRESSURE_IRQ_GPIO, GPIO_MODE_INPUT));
    ESP_ERROR_CHECK(gpio_set_pull_mode(BOARD_PRESSURE_IRQ_GPIO, GPIO_FLOATING));

    /* NVS（身份/队列/seq 持久化） */
    esp_err_t nerr = nvs_flash_init();
    if (nerr == ESP_ERR_NVS_NO_FREE_PAGES || nerr == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        nerr = nvs_flash_init();
    }
    if (nerr != ESP_OK) {
        ESP_LOGW(TAG, "NVS 初始化失败: %s", esp_err_to_name(nerr));
    }

    esp_err_t cfg_err = app_config_init();
    if (cfg_err != ESP_OK) {
        ESP_LOGE(TAG, "设备身份无效 (%s)，请用生产工具写入编号和密钥，当前未启动报警服务", esp_err_to_name(cfg_err));
        return;
    }

    if (!s_wake_verified && wake_verified_nvs_load()) {
        s_wake_verified = true;
        ESP_LOGI(TAG, "压力唤醒已验证（NVS 持久化），允许长深睡");
    }

    /* 设备编号 -> BLE 广播 BCD（必须在 app_config_init 之后，否则用默认编号） */
    equip_to_bcd(app_cfg_equipment(), s_equip_bcd);

    lowpower_init();
    const gpio_config_t key_gpio = {
        .pin_bit_mask = 1ULL << BOARD_KEY_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&key_gpio));
    ESP_ERROR_CHECK(gpio_sleep_sel_dis(BOARD_KEY_GPIO));
    seat_fsm_init(&s_seat);
    buzzer_init();      /* 蜂鸣器：上电静音，节奏由独立 50ms 定时器推进 */
    chair_http_init();
#if BOARD_ENABLE_MQTT_USER_REPORT
    mqtt_report_init();
#endif
#if BOARD_ENABLE_BLE
    /* 必须先设 sync/gap hook，再启动 NimBLE host：否则同步回调可能先跑，
     * 0xFF00 服务来不及注册 → 手机看不到配置通道 */
    s_config_closed = true;
    if (esp_reset_reason() != ESP_RST_DEEPSLEEP) open_config();
#endif
    ota_updater_start();

    /* 压力 / NFC */
    if (pressure_init() != ESP_OK) {
        ESP_LOGE(TAG, "压力驱动初始化失败（坐起判定不可用）");
    }
    /* 电池采样复用压力驱动创建好的 ADC1 单元，必须在 pressure_init() 之后 */
    if (battery_init() != ESP_OK) {
        ESP_LOGW(TAG, "电池采样初始化失败（电量上报不可用）");
    }
    nfc_init();
    arm_acd();

    /* 联网（失败不影响本地判定） */
    report_init();
    watch_udp_init();
    ESP_LOGI(TAG, "SW1 GPIO3 电平=%d", gpio_get_level(BOARD_KEY_GPIO));
    key_init();
    xTaskCreate(net_init_task, "net_init", 6144, NULL, 4, NULL);
#if !BOARD_ENABLE_MQTT_USER_REPORT
    chair_http_report("empty", "INIT", http_battery_value());
    s_last_http_heartbeat_us = esp_timer_get_time();
#endif

    run_awake_loop();
}
