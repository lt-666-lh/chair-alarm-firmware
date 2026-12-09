/**
 * pressure_fsr.h - RP-L 薄膜压力传感器驱动（起坐报警器主固件）
 *
 * 硬件拓扑（依据原理图 SC-CHAIR-HW-001 与 base.zip 网表核对）:
 *
 *   3.3V -- R102(10k 上拉) -- Q100(SI2302 N-MOS) -- VCC_OUT_TL431
 *                              |                          |
 *                          GPIO19(ADC_PWR_CON)      U102(TL431) + R107(510R)
 *                                                          |
 *                                                       ADC_VCC (实测约 1.70V)
 *                                                          |
 *                                                      R103(10k)
 *                                                          |
 *     P102.2(R_ADC) -- GPIO4 / ADC1_CH4 -- 传感器 RP-L -- P102.1(GND)
 *
 *   无压力: Rs > 10MΩ  -> ADC 读数 ≈ ADC_VCC（约 1700mV）
 *   有压力: Rs 下降     -> ADC 读数下降，V = Vref * Rs / (R103 + Rs)
 *
 * 数据模型（依据厂商《应用手册 V5.0》推荐的 F-C 力-电导线性关系）:
 *   G = 1/Rs（µS），用多点折线把 G 插值成力值；默认锚点来自 RP-L 规格书的
 *   R@F 曲线数字化结果（100g~10kg，插值误差约 ±5%）。
 *   注意 FSR 不是精密测力元件（±5%~±25%），这里给的是"量级估算"。
 *
 * 低功耗:
 *   pressure_read() 每次采样前给模拟支路供电、采完立即断电（duty-cycle），
 *   避免 TL431 支路常开消耗约 1.5mA。
 *   深睡前调用 pressure_deep_sleep_hold()，把 GPIO19 锁在"断电"电平，
 *   否则深睡时引脚浮空、R102 上拉会把模拟支路重新打开（漏电）。
 */
#ifndef PRESSURE_FSR_H
#define PRESSURE_FSR_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_adc/adc_oneshot.h"
#include "esp_err.h"

/* 压力采集模拟前端参数（板级实测值，见 board_config.h 说明） */
#ifndef BOARD_PRESSURE_VREF_MV
#define BOARD_PRESSURE_VREF_MV        1700    /* ADC_VCC 实测值 */
#endif
#ifndef BOARD_PRESSURE_R_PULLUP_OHM
#define BOARD_PRESSURE_R_PULLUP_OHM   10000   /* R103 */
#endif
#ifndef BOARD_PRESSURE_OVERSAMPLE
#define BOARD_PRESSURE_OVERSAMPLE     32
#endif
#ifndef BOARD_PRESSURE_SETTLE_MS
#define BOARD_PRESSURE_SETTLE_MS      10
#endif

/* 状态判定阈值（电阻） */
#define PRESSURE_R_PRESS_OHM          200000.0f  /* Rs < 200kΩ 开始判按压（厂商触发阈值） */
#define PRESSURE_R_RELEASE_OHM        300000.0f  /* Rs > 300kΩ 才释放（迟滞，防抖） */
#define PRESSURE_MV_OPEN_MARGIN       30         /* mv >= Vref-30mV 视为开路/无压力 */
#define PRESSURE_MV_SHORT             20         /* mv <= 20mV 视为短路 */

/* 力值折线范围 */
#define PRESSURE_FORCE_MIN_G          100.0f
#define PRESSURE_FORCE_MAX_G          10000.0f
#define PRESSURE_FORCE_EXTRAP_MAX_G   30000.0f   /* 超量程后按最后一段斜率外推的限幅 */

typedef enum {
    PRESSURE_STATE_UNLOADED = 0, /* 无压力/开路 */
    PRESSURE_STATE_LIGHT,        /* 按压但力 < 100g（轻触） */
    PRESSURE_STATE_PRESSED,      /* 正常受力 */
    PRESSURE_STATE_OVER_RANGE,   /* 超过 10kg（按最后一段外推估算） */
    PRESSURE_STATE_SHORT,        /* 短路（mv 接近 0） */
} pressure_state_t;

typedef struct {
    int raw;              /* 过采样均值后的 ADC 原始值 */
    int mv;               /* 电压（mV，已用 ADC 校准曲线换算） */
    float r_ohm;          /* 传感器电阻（Ω），<0 表示开路/无效 */
    float g_us;           /* 电导（µS），0 表示无接触 */
    float force_g;        /* 估算力值（g），0 表示无接触 */
    pressure_state_t state;
    bool pressed;         /* 迟滞后的"按压"标志 */
    bool adc_saturated;   /* ADC 是否饱和（空载电压超过 12dB 档满量程） */
} pressure_sample_t;

/** 初始化 ADC/w 电源控制脚（幂等，可重复调用） */
esp_err_t pressure_init(void);

/**
 * 采样一次：内部完成 上电 -> 稳定 -> 过采样 -> 断电，返回全部派生量。
 * 调用周期建议 CHAIR_SAMPLE_PERIOD_MS（200ms，5Hz）。
 */
esp_err_t pressure_read(pressure_sample_t *out);

/** 直接控制模拟支路电源（高=通电），调试用；正常采样由 pressure_read 自动管理 */
void pressure_power_set(bool on);

/** 判断"有负载"（坐下候选）：G >= BOARD_PRESSURE_PRESS_G_US */
bool pressure_is_loaded(const pressure_sample_t *s);

/** G(µS) -> 力(g) 折线插值（含超量程外推） */
float pressure_force_from_g_us(float g_us);

const char *pressure_state_name(pressure_state_t state);

/** 深睡前调用：断电 + 锁存 GPIO19 低电平，防止深睡漏电 */


/** 唤醒后调用：释放 GPIO19 的深睡保持 */
void pressure_deep_sleep_release(void);

/**
 * 复用 pressure 已创建的 ADC1 单元句柄（ESP32-C3 只有一个 ADC1，
 * 对同一 unit 再调 adc_oneshot_new_unit() 会返回 ESP_ERR_INVALID_STATE）。
 * 电池采样等其它模拟量必须走这个句柄，且必须在 pressure_init() 成功之后调用。
 * 返回 NULL 表示 pressure_init() 还没跑或失败了。
 */
adc_oneshot_unit_handle_t pressure_adc_unit(void);

#endif /* PRESSURE_FSR_H */
