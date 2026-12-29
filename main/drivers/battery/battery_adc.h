/**
 * battery_adc.h - 1S 锂电电压采样（起坐报警器主固件）
 *
 * 采样网络（见 board_config.h「电池」段）:
 *
 *   电池+ -- 100kΩ --+-- GPIO0 / ADC1_CH0
 *                  |
 *                100kΩ
 *                  |
 *                 GND
 *
 *   分压比 2:1，4.2V -> 2.1V。
 *
 * 与压力采集共用 ADC1:
 *   ESP32-C3 只有一个 ADC1 单元。pressure_fsr.c 已经调过 adc_oneshot_new_unit()，
 *   对同一个 unit 再 new 一次会返回 ESP_ERR_INVALID_STATE。所以这里不新建单元，
 *   而是通过 pressure_adc_unit() 拿现成句柄，再单独 config_channel(CH0)。
 *   ⇒ battery_init() 必须在 pressure_init() 成功之后调用。
 *
 * 采样节奏:
 *   锂电电压变化很慢，30 s 一次足够，不跟 200 ms 的压力采样同频，
 *   也不占用 GPIO18 那条模拟供电支路（电池分压一直在线，静态 21µA）。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum {
    BATTERY_STATE_UNKNOWN = 0, /* 还没采过 / 采样失败 */
    BATTERY_STATE_ABSENT,      /* 没接电池或分压没焊（<1500mV） */
    BATTERY_STATE_CHARGING,    /* USB 插着在充电（>4150mV，读数不代表电量） */
    BATTERY_STATE_OK,
    BATTERY_STATE_LOW,         /* <=BOARD_BATTERY_LOW_PERCENT */
    BATTERY_STATE_CRITICAL,    /* <=BOARD_BATTERY_CRIT_PERCENT 或 <=REPLACE_MV */
} battery_state_t;

typedef struct {
    int raw;         /* 16 次过采样均值后的 ADC 原始值 */
    int mv_adc;      /* 引脚上的电压（已按校准曲线换算） */
    int mv;          /* 折算到电池端（乘分压比与校正系数） */
    int percent;     /* 0..100，-1 = 未知 */
    int spread;      /* 16 次过采样的 raw 极差：几十=真分压，上千=引脚悬空 */
    bool valid;      /* false = 没有可靠读数（未接电池 / 采样失败） */
    bool charging;   /* 电压高于充电判定门限 */
    battery_state_t state;
} battery_meas_t;

/** 初始化：复用 pressure 已创建的 ADC1 单元，配置 CH0 与校准曲线（幂等） */
esp_err_t battery_init(void);

/** 立即采样一次（不做节流），结果写入 out */
esp_err_t battery_read(battery_meas_t *out);

/** 主循环里调用：按 BOARD_BATTERY_PERIOD_S 节流采样，并更新内部缓存 */
void battery_poll(void);

/** 取走一次"刚掉到低电"的事件（读后清零）；没触发返回 false */
bool battery_low_event_consume(void);

/** 最近一次采样的电量 0..100，未知返回 -1 */
int battery_percent(void);

/** 最近一次采样的电池电压（mV），未知返回 -1 */
int battery_mv(void);

/** 有没有可靠读数（接没接电池） */
bool battery_is_available(void);

/** BLE 广播用：0..100，未知返回 0xFF（协议约定 255 = 无数据） */
uint8_t battery_ble_value(void);

const char *battery_state_name(battery_state_t st);

/** 打印一次当前状态（初始化后 / 调试用） */
void battery_print(void);
