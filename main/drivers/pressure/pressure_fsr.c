/**
 * pressure_fsr.c - RP-L 薄膜压力传感器驱动实现（起坐报警器主固件）
 *
 * 采样链路: 上电(GPIO18 低) -> 等稳定(SETTLE_MS) -> 过采样 32 次 -> 断电
 *           -> 排序掐头去尾取均值 -> 校准曲线转 mV -> 分压公式算 Rs/G
 *           -> 迟滞判定按压 -> 电导折线插值力值。
 *
 * 调用周期 200ms（5Hz），满足需求文档 "压力采样 >=4Hz"。
 */

#include <math.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "board_config.h"
#include "pressure_fsr.h"

static const char *TAG = "pressure";

#define PRESSURE_ADC_GPIO_MIN 0 /* ESP32-C3 ADC1 只支持 GPIO0~4 */
#define PRESSURE_ADC_GPIO_MAX 4

/* 电导 -> 力 折线锚点（RP-L R@F 曲线数字化：100g~10kg，插值误差约 ±5%） */
typedef struct {
    float g_us;
    float force_g;
} pressure_cal_point_t;

static const pressure_cal_point_t s_cal[] = {
    {0.0f, 0.0f},       {78.0f, 100.0f},   {140.0f, 219.0f},
    {228.0f, 426.0f},   {364.0f, 832.0f},  {560.0f, 1624.0f},
    {877.0f, 3168.0f},  {1325.0f, 6180.0f}, {1658.0f, 10000.0f},
};
static const size_t s_cal_n = sizeof(s_cal) / sizeof(s_cal[0]);

static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_cali;
static bool s_cali_ok;
static bool s_pressed; /* 迟滞后的按压状态 */
static int s_vref_mv;  /* 实际使用的 ADC_VCC 基准（mV） */

/* ------------------------------------------------------------------ */
/* 电源控制                                                            */
/* ------------------------------------------------------------------ */

/** 模拟支路电源：本板 GPIO18 低电平 = 通电（R8 上拉，默认关断） */
static void pressure_power_apply(bool on)
{
#if (BOARD_PRESSURE_POWER_GPIO >= 0)
    int level = on ? 0 : 1;
    gpio_set_level((gpio_num_t)BOARD_PRESSURE_POWER_GPIO, level);
#else
    (void)on;
#endif
}

void pressure_power_set(bool on)
{
    pressure_power_apply(on);
}

/* ------------------------------------------------------------------ */
/* 初始化                                                              */
/* ------------------------------------------------------------------ */

static void pressure_gpio_init(void)
{
#if (BOARD_PRESSURE_POWER_GPIO >= 0)
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << BOARD_PRESSURE_POWER_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    pressure_power_apply(false); /* 先预置关断电平，再使能输出 */
    ESP_ERROR_CHECK(gpio_config(&io));
    /* 等待 C4 充电时允许浅睡，但 Q2 必须保持导通。 */
    ESP_ERROR_CHECK(gpio_sleep_sel_dis(BOARD_PRESSURE_POWER_GPIO));
#endif
}

esp_err_t pressure_init(void)
{
    if (s_adc != NULL) {
        return ESP_OK; /* 幂等 */
    }
    if (BOARD_PRESSURE_ADC_GPIO < PRESSURE_ADC_GPIO_MIN ||
        BOARD_PRESSURE_ADC_GPIO > PRESSURE_ADC_GPIO_MAX) {
        ESP_LOGE(TAG, "ADC GPIO%d 不在 ESP32-C3 ADC1 支持范围 (GPIO0~4)", BOARD_PRESSURE_ADC_GPIO);
        return ESP_ERR_INVALID_ARG;
    }

    pressure_gpio_init();

    adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id = BOARD_PRESSURE_ADC_UNIT,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    esp_err_t err = adc_oneshot_new_unit(&unit_cfg, &s_adc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "adc_oneshot_new_unit 失败: %s", esp_err_to_name(err));
        s_adc = NULL;
        return err;
    }

    adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    err = adc_oneshot_config_channel(s_adc, BOARD_PRESSURE_ADC_CHANNEL, &chan_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "adc_oneshot_config_channel 失败: %s", esp_err_to_name(err));
        adc_oneshot_del_unit(s_adc);
        s_adc = NULL;
        return err;
    }

    adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = BOARD_PRESSURE_ADC_UNIT,
        .chan = BOARD_PRESSURE_ADC_CHANNEL,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    s_cali_ok = (adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_cali) == ESP_OK);
    if (!s_cali_ok) {
        ESP_LOGW(TAG, "ADC 校准曲线不可用，退回线性 3100mV/4095 换算");
    }

    s_vref_mv = BOARD_PRESSURE_VREF_MV;
    s_pressed = false;

    ESP_LOGI(TAG,
             "压力驱动就绪: ADC1_CH%d(GPIO%d) R5=%dΩ Vref=%dmV 过采样=%d 稳定=%dms 校准=%s",
             (int)BOARD_PRESSURE_ADC_CHANNEL, BOARD_PRESSURE_ADC_GPIO,
             BOARD_PRESSURE_R_PULLUP_OHM, s_vref_mv, BOARD_PRESSURE_OVERSAMPLE,
             BOARD_PRESSURE_SETTLE_MS, s_cali_ok ? "曲线" : "线性");
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* 采样                                                                */
/* ------------------------------------------------------------------ */

static void sort_ints(int *v, int n)
{
    for (int i = 1; i < n; i++) {
        int key = v[i];
        int j = i - 1;
        while (j >= 0 && v[j] > key) {
            v[j + 1] = v[j];
            j--;
        }
        v[j + 1] = key;
    }
}

esp_err_t pressure_read(pressure_sample_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_adc == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    memset(out, 0, sizeof(*out));
    out->r_ohm = -1.0f;

    /* 1) 上电 + 等模拟前端稳定 */
    pressure_power_apply(true);
    vTaskDelay(pdMS_TO_TICKS(BOARD_PRESSURE_SETTLE_MS));

    /* 2) 过采样（取中值附近均值，抑制偶发毛刺） */
    int n = 0;
    int buf[BOARD_PRESSURE_OVERSAMPLE];
    for (int i = 0; i < BOARD_PRESSURE_OVERSAMPLE; i++) {
        int raw = 0;
        if (adc_oneshot_read(s_adc, BOARD_PRESSURE_ADC_CHANNEL, &raw) == ESP_OK) {
            buf[n++] = raw;
        }
    }

    /* 3) 采完立即断电 */
    pressure_power_apply(false);

    if (n == 0) {
        ESP_LOGW(TAG, "ADC 读取失败");
        return ESP_ERR_INVALID_STATE;
    }

    int trim = n / 4;
    sort_ints(buf, n);
    long sum = 0;
    int cnt = 0;
    for (int i = trim; i < n - trim; i++) {
        sum += buf[i];
        cnt++;
    }
    int raw_avg = (int)(sum / (cnt > 0 ? cnt : 1));

    int mv = 0;
    if (s_cali_ok) {
        if (adc_cali_raw_to_voltage(s_cali, raw_avg, &mv) != ESP_OK) {
            s_cali_ok = false;
            mv = raw_avg * 3100 / 4095;
        }
    } else {
        mv = raw_avg * 3100 / 4095;
    }

    out->raw = raw_avg;
    out->mv = mv;
    out->adc_saturated = (raw_avg >= 4087);

    const int vref = (s_vref_mv > 0) ? s_vref_mv : BOARD_PRESSURE_VREF_MV;

    /* 4) 空载/开路：无压力时 Rs > 10MΩ，分压几乎不拉低，mv ≈ Vref */
    if (out->adc_saturated || mv >= vref - PRESSURE_MV_OPEN_MARGIN) {
        out->state = PRESSURE_STATE_UNLOADED;
        out->pressed = false;
        s_pressed = false;
        out->r_ohm = -1.0f;
        out->g_us = 0.0f;
        out->force_g = 0.0f;
        return ESP_OK;
    }

    /* 5) 短路（传感器两端近乎短接） */
    if (mv <= PRESSURE_MV_SHORT) {
        out->state = PRESSURE_STATE_SHORT;
        out->pressed = false;
        s_pressed = false;
        return ESP_ERR_INVALID_RESPONSE;
    }

    /* R5 总电流减去 Q3 基极支路电流，剩余流经 H1。 */
    float sensor_us = 1e6f * (vref - mv) / (BOARD_PRESSURE_R_PULLUP_OHM * (float)mv);
    if (mv > BOARD_PRESSURE_Q3_VBE_MV) {
        sensor_us -= 1e6f * (mv - BOARD_PRESSURE_Q3_VBE_MV) /
                     (BOARD_PRESSURE_R_BASE_OHM * (float)mv);
    }
    if (sensor_us <= 0.0f) {
        out->state = PRESSURE_STATE_UNLOADED;
        s_pressed = false;
        return ESP_OK;
    }
    float r = 1e6f / sensor_us;
    out->r_ohm = r;
    out->g_us = sensor_us;

    /* 7) 按压迟滞：<200kΩ 判按压，>300kΩ 才释放 */
    if (!s_pressed) {
        if (r < PRESSURE_R_PRESS_OHM) {
            s_pressed = true;
        }
    } else {
        if (r > PRESSURE_R_RELEASE_OHM) {
            s_pressed = false;
        }
    }
    out->pressed = s_pressed;

    if (!s_pressed) {
        out->state = PRESSURE_STATE_UNLOADED;
        out->force_g = 0.0f;
        return ESP_OK;
    }

    /* 8) 按压：力值插值 + 量程判定 */
    out->force_g = pressure_force_from_g_us(out->g_us);
    if (out->g_us >= s_cal[s_cal_n - 1].g_us) {
        out->state = PRESSURE_STATE_OVER_RANGE;
    } else if (out->force_g < PRESSURE_FORCE_MIN_G) {
        out->state = PRESSURE_STATE_LIGHT;
    } else {
        out->state = PRESSURE_STATE_PRESSED;
    }
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* 力值换算                                                            */
/* ------------------------------------------------------------------ */

float pressure_force_from_g_us(float g_us)
{
    if (g_us <= s_cal[0].g_us) {
        return s_cal[0].force_g;
    }
    for (size_t i = 1; i < s_cal_n; i++) {
        if (g_us <= s_cal[i].g_us) {
            float g0 = s_cal[i - 1].g_us;
            float g1 = s_cal[i].g_us;
            float f0 = s_cal[i - 1].force_g;
            float f1 = s_cal[i].force_g;
            float t = (g_us - g0) / (g1 - g0);
            return f0 + t * (f1 - f0);
        }
    }
    /* 超出最后标定点：按最后一段斜率外推（限幅，避免无意义的大数） */
    const pressure_cal_point_t *a = &s_cal[s_cal_n - 2];
    const pressure_cal_point_t *b = &s_cal[s_cal_n - 1];
    float slope = (b->force_g - a->force_g) / (b->g_us - a->g_us);
    float f = b->force_g + (g_us - b->g_us) * slope;
    if (f > PRESSURE_FORCE_EXTRAP_MAX_G) {
        f = PRESSURE_FORCE_EXTRAP_MAX_G;
    }
    return f;
}

bool pressure_is_loaded(const pressure_sample_t *s)
{
    return (s != NULL) && (s->g_us >= BOARD_PRESSURE_PRESS_G_US);
}

const char *pressure_state_name(pressure_state_t state)
{
    switch (state) {
    case PRESSURE_STATE_UNLOADED:
        return "无压力";
    case PRESSURE_STATE_LIGHT:
        return "轻压(<100g)";
    case PRESSURE_STATE_PRESSED:
        return "正常受力";
    case PRESSURE_STATE_OVER_RANGE:
        return "超量程(>10kg)";
    case PRESSURE_STATE_SHORT:
        return "短路";
    default:
        return "未知";
    }
}

/* ------------------------------------------------------------------ */
/* 深睡保持                                                            */
/* ------------------------------------------------------------------ */

/* 深睡保持/释放：当前方案不进入深睡（BOARD_ENABLE_DEEP_SLEEP=0），
 * 保留接口位但不再编译函数体，避免死代码（后续电池版再启用）。 */

/* ------------------------------------------------------------------ */
/* ADC 单元共享                                                        */
/* ------------------------------------------------------------------ */

adc_oneshot_unit_handle_t pressure_adc_unit(void)
{
    return s_adc;
}
