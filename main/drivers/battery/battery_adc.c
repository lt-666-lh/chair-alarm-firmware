/**
 * battery_adc.c - 1S 锂电电压采样实现
 *
 * 依赖顺序：pressure_init() -> battery_init()（ADC1 单元由 pressure 持有）
 */

#include "battery_adc.h"

#include <string.h>

#include "board_config.h"
#include "pressure_fsr.h"

#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "batt";

#if BOARD_HAS_BATTERY_ADC

/* ---------------- 内部状态 ---------------- */

static adc_oneshot_unit_handle_t s_unit;
static adc_cali_handle_t s_cali;
static bool s_cali_ok;
static bool s_ready;

static battery_meas_t s_last = { .percent = -1, .mv = -1 };
static int64_t s_last_us;
static bool s_low_reported;   /* 已经报过 LOW_BATTERY，避免每 30 s 刷一条 */
static bool s_low_pending;    /* 供上层取走的一次性事件 */
static bool s_first_done;

/* 1S 锂电放电曲线（523450 / 1000mAh 经验值，非厂家实测；换电池型号需重标）。
 * 电压 -> 电量，按段线性插值；高于 4200 直接 100，低于 3000 直接 0。 */
static const struct {
    int mv;
    int pct;
} k_soc[] = {
    { 4200, 100 }, { 4100, 95 }, { 4000, 88 }, { 3900, 78 }, { 3800, 65 },
    { 3750, 58 },  { 3700, 50 }, { 3650, 42 }, { 3600, 32 }, { 3550, 22 },
    { 3500, 15 },  { 3400, 7 },  { 3300, 3 },  { 3200, 1 },  { 3000, 0 },
};
#define SOC_POINTS ((int)(sizeof(k_soc) / sizeof(k_soc[0])))

static int soc_from_mv(int mv)
{
    if (mv >= k_soc[0].mv) {
        return 100;
    }
    if (mv <= k_soc[SOC_POINTS - 1].mv) {
        return 0;
    }
    for (int i = 1; i < SOC_POINTS; i++) {
        if (mv >= k_soc[i].mv) {
            int hi_mv = k_soc[i - 1].mv, lo_mv = k_soc[i].mv;
            int hi_pct = k_soc[i - 1].pct, lo_pct = k_soc[i].pct;
            return lo_pct + (mv - lo_mv) * (hi_pct - lo_pct) / (hi_mv - lo_mv);
        }
    }
    return 0;
}

/* ---------------- 初始化 ---------------- */

esp_err_t battery_init(void)
{
    if (s_ready) {
        return ESP_OK; /* 幂等 */
    }

    s_unit = pressure_adc_unit();
    if (s_unit == NULL) {
        ESP_LOGW(TAG, "ADC1 单元还没创建（pressure_init 未成功），电池采样暂不可用");
        return ESP_ERR_INVALID_STATE;
    }

    adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    esp_err_t err = adc_oneshot_config_channel(s_unit, BOARD_BATTERY_ADC_CHANNEL, &chan_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "配置 ADC1_CH%d 失败: %s", (int)BOARD_BATTERY_ADC_CHANNEL,
                 esp_err_to_name(err));
        return err;
    }

    adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = BOARD_BATTERY_ADC_UNIT,
        .chan = BOARD_BATTERY_ADC_CHANNEL,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    s_cali_ok = (adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_cali) == ESP_OK);
    if (!s_cali_ok) {
        ESP_LOGW(TAG, "ADC 校准曲线不可用，电池电压退回 3100mV/4095 线性换算");
    }

    s_ready = true;
    ESP_LOGI(TAG, "电池采样就绪: ADC1_CH%d(GPIO%d) 分压比 %.2f 周期 %ds 校准=%s",
             (int)BOARD_BATTERY_ADC_CHANNEL, BOARD_BATTERY_ADC_GPIO,
             (double)BOARD_BATTERY_DIVIDER_RATIO, BOARD_BATTERY_PERIOD_S,
             s_cali_ok ? "曲线" : "线性");

    /* 立刻采一次，上电日志里就能看到电压，不用等 30 s */
    battery_meas_t m;
    if (battery_read(&m) == ESP_OK) {
        s_last = m;
        s_first_done = true;
        /* raw / mv_adc 一起打：判断"是没接电池"还是"分压没焊/引脚悬空"全靠这两个数。
         * 正常 100k+100k 分压：mv_adc ≈ 电池电压的一半（3.7V 电池 → 1.85V）。 */
        ESP_LOGI(TAG, "上电电池: raw=%d 抖动=%d mv_adc=%dmV -> %dmV (%d%%) %s",
                 m.raw, m.spread, m.mv_adc, m.mv, m.percent, battery_state_name(m.state));
        if (m.state == BATTERY_STATE_ABSENT) {
            if (m.spread > BOARD_BATTERY_FLOAT_SPREAD) {
                ESP_LOGW(TAG, "GPIO%d 采样抖动 %d（均值 %dmV=电池 %dmV）远超 %d：引脚悬空/高阻，"
                              "读数不可信，按未接电池处理",
                         BOARD_BATTERY_ADC_GPIO, m.spread, m.mv_adc, m.mv,
                         BOARD_BATTERY_FLOAT_SPREAD);
            } else {
                ESP_LOGW(TAG, "GPIO%d 只读到 %dmV（引脚 %dmV），低于 %dmV 门限："
                              "分压电阻没焊 / 没接到电池正极 / 引脚悬空",
                         BOARD_BATTERY_ADC_GPIO, m.mv, m.mv_adc, BOARD_BATTERY_ABSENT_MV);
            }
        }
    }
    return ESP_OK;
}

/* ---------------- 采样 ---------------- */

esp_err_t battery_read(battery_meas_t *out)
{
    if (!s_ready || out == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    int acc = 0;
    int n = 0;
    int raw_min = 4095;
    int raw_max = 0;
    for (int i = 0; i < BOARD_BATTERY_OVERSAMPLE; i++) {
        int raw = 0;
        if (adc_oneshot_read(s_unit, BOARD_BATTERY_ADC_CHANNEL, &raw) == ESP_OK) {
            acc += raw;
            n++;
            if (raw < raw_min) raw_min = raw;
            if (raw > raw_max) raw_max = raw;
        }
    }
    if (n == 0) {
        return ESP_FAIL;
    }

    int raw = acc / n;
    int mv_adc = 0;
    if (!s_cali_ok || adc_cali_raw_to_voltage(s_cali, raw, &mv_adc) != ESP_OK) {
        mv_adc = raw * 3100 / 4095;
    }

    float vbat_f = (float)mv_adc * BOARD_BATTERY_DIVIDER_RATIO * BOARD_BATTERY_MV_SCALE;
    int mv = (int)(vbat_f + 0.5f);

    memset(out, 0, sizeof(*out));
    out->raw = raw;
    out->mv_adc = mv_adc;
    out->mv = mv;
    out->percent = -1;
    out->valid = false;
    out->charging = false;
    out->state = BATTERY_STATE_UNKNOWN;
    out->spread = raw_max - raw_min;

    if (mv < BOARD_BATTERY_ABSENT_MV) {
        /* 没接电池、分压电阻没焊、或电池被拔掉 */
        out->state = BATTERY_STATE_ABSENT;
        return ESP_OK;
    }

    if (out->spread > BOARD_BATTERY_FLOAT_SPREAD) {
        /* 引脚悬空：没有低阻源给采样电容定电荷，16 次读数在量程里乱跳，
         * 均值可能落在 1.5~2.5V，折算后被当成 3~4V 电池，报出一个看着挺像的假电量。
         * 这种数比"没读数"更坑：valid=true 后低电事件永远不会触发。
         * 真分压(100k/100k + 100nF)极差通常几十以内，远小于门限。 */
        out->state = BATTERY_STATE_ABSENT;
        return ESP_OK;
    }

    out->valid = true;
    out->charging = (mv > BOARD_BATTERY_CHG_DETECT_MV);
    out->percent = soc_from_mv(mv);

    if (out->charging) {
        /* 充电中端电压被拉高，SOC 不可信，只标记不打低电 */
        out->state = BATTERY_STATE_CHARGING;
    } else if (out->percent <= BOARD_BATTERY_CRIT_PERCENT || mv <= BOARD_BATTERY_REPLACE_MV) {
        out->state = BATTERY_STATE_CRITICAL;
    } else if (out->percent <= BOARD_BATTERY_LOW_PERCENT) {
        out->state = BATTERY_STATE_LOW;
    } else {
        out->state = BATTERY_STATE_OK;
    }
    return ESP_OK;
}

void battery_poll(void)
{
    if (!s_ready) {
        return;
    }

    int64_t now = esp_timer_get_time();
    if (s_last_us != 0 && (now - s_last_us) < (int64_t)BOARD_BATTERY_PERIOD_S * 1000000) {
        return;
    }
    s_last_us = now;

    battery_meas_t m;
    if (battery_read(&m) != ESP_OK) {
        ESP_LOGW(TAG, "电池采样失败，沿用上次读数");
        return;
    }

    battery_state_t prev = s_last.state;
    s_last = m;

    /* 只在状态翻转时打日志，避免 30 s 一条刷屏 */
    if (!s_first_done || m.state != prev) {
        s_first_done = true;
        ESP_LOGI(TAG, "电池 %dmV (%d%%) %s | raw=%d 抖动=%d",
                 m.mv, m.percent, battery_state_name(m.state), m.raw, m.spread);
    }

    /* 低电事件：掉到 LOW/CRITICAL 报一次，充回 5% 以上再重新武装 */
    if (m.state == BATTERY_STATE_LOW || m.state == BATTERY_STATE_CRITICAL) {
        if (!s_low_reported) {
            s_low_reported = true;
            s_low_pending = true;
            ESP_LOGW(TAG, "电池低电 %d%% (%dmV)，触发 LOW_BATTERY", m.percent, m.mv);
        }
    } else if (m.valid && m.percent > (BOARD_BATTERY_LOW_PERCENT + 5)) {
        s_low_reported = false;
    }
}

bool battery_low_event_consume(void)
{
    if (!s_low_pending) {
        return false;
    }
    s_low_pending = false;
    return true;
}

int battery_percent(void)
{
    if (!s_last.valid) {
        return -1;
    }
    /* 滞回：ADC 在 3.8V 附近自身就有 ±10mV 量级的漂移，换算过来正好 ±2%，
     * 不滞回的话后台/小程序会看到 70→69→68 一路"掉电"，其实电池没动。
     * 真放电是持续单向的，跨过 2% 门限照样会更新，不会掩盖真实下降。 */
    static int s_reported = -1;
    int d = s_last.percent - s_reported;
    if (d < 0) {
        d = -d;
    }
    if (s_reported < 0 || d >= BOARD_BATTERY_REPORT_HYST) {
        s_reported = s_last.percent;
    }
    return s_reported;
}

int battery_mv(void)
{
    return s_last.valid ? s_last.mv : -1;
}

bool battery_is_available(void)
{
    return s_last.valid;
}

uint8_t battery_ble_value(void)
{
    /* 走 battery_percent() 的 2% 滞回，不能用裸 s_last.percent：
     * 否则 ADC 在阈值附近抖一格（92↔93）就会让 app_main 每 30 秒重启一次 BLE 广播，
     * 而且 BLE 报 92、HTTP 报 93，两处数字对不上。 */
    int pct = battery_percent();
    if (pct < 0 || pct > 100) {
        return 0xFF; /* 协议约定：255 = 无数据 */
    }
    return (uint8_t)pct;
}

const char *battery_state_name(battery_state_t st)
{
    switch (st) {
    case BATTERY_STATE_ABSENT:
        return "未接电池";
    case BATTERY_STATE_CHARGING:
        return "充电中";
    case BATTERY_STATE_OK:
        return "正常";
    case BATTERY_STATE_LOW:
        return "低电";
    case BATTERY_STATE_CRITICAL:
        return "电量严重不足";
    default:
        return "未知";
    }
}

void battery_print(void)
{
    if (!s_ready) {
        ESP_LOGW(TAG, "电池采样未初始化");
        return;
    }
    ESP_LOGI(TAG, "电池: %dmV (%d%%) %s | raw=%d 抖动=%d mv_adc=%dmV",
             s_last.mv, s_last.percent, battery_state_name(s_last.state),
             s_last.raw, s_last.spread, s_last.mv_adc);
}

#else /* !BOARD_HAS_BATTERY_ADC ------------------------------- 无采样通路 */

esp_err_t battery_init(void)
{
    ESP_LOGI(TAG, "板级没配电池采样（BOARD_HAS_BATTERY_ADC=0），battery 字段将省略");
    return ESP_ERR_NOT_SUPPORTED;
}
esp_err_t battery_read(battery_meas_t *out)
{
    (void)out;
    return ESP_ERR_NOT_SUPPORTED;
}
void battery_poll(void) {}
bool battery_low_event_consume(void) { return false; }
int battery_percent(void) { return -1; }
int battery_mv(void) { return -1; }
bool battery_is_available(void) { return false; }
uint8_t battery_ble_value(void) { return 0xFF; }
const char *battery_state_name(battery_state_t st) { (void)st; return "未支持"; }
void battery_print(void) {}

#endif /* BOARD_HAS_BATTERY_ADC */
