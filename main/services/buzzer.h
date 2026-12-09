/**
 * buzzer.h - 蜂鸣器节奏引擎（需求文档 v2.1 第 3.7 节）
 *
 * 硬件：3 脚有源蜂鸣器模块（VCC / I/O / GND），低电平触发，接 GPIO5。
 * 设计要点：
 *  - 节奏由独立的 50ms esp_timer 驱动，不挂在 200ms 主循环上：
 *    开 Wi-Fi、读卡、OTA 都不能把报警音卡断或拉长。
 *  - 上电/复位不响：init 先把引脚拉到"静音电平"再切换成输出。
 *  - 报警节奏只由 buzzer_update() 的入参决定（幂等），app_main 每个采样周期调一次即可，
 *    不需要额外的"进报警/解除报警"事件管道。
 *  - BOARD_HAS_BUZZER=0 时全部接口是空实现，换板子不用改调用方。
 */
#ifndef BUZZER_H
#define BUZZER_H

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    BUZZER_MODE_SILENT = 0,
    BUZZER_MODE_ALARM,      /* 报警节奏（按 L1/L2/L3，连响 5 分钟后降频） */
    BUZZER_MODE_NAG,        /* 久坐提醒：三短鸣，响完自动停 */
    BUZZER_MODE_TEST,       /* BLE 'B' 命令试鸣 */
} buzzer_mode_t;

/** 初始化 GPIO / LEDC 与节奏定时器。上电静音。可重复调用（幂等）。 */
void buzzer_init(void);

/**
 * 状态同步（幂等，可任意频率调用）：
 *   occupied    当前是否有人坐着（久坐提醒用）
 *   occupied_s  本次就座累计秒数（seat_fsm.occupied_total_s）
 *   alarm_level 0=无报警，1=L1，2=L2，3=L3
 *   alarm_type  0=无，1=离座未归，2=久坐
 */
void buzzer_update(bool occupied, uint32_t occupied_s, uint8_t alarm_level, uint8_t alarm_type);

/** 试鸣（BLE 'B' 命令）。ms 会被夹到 50..3000。 */
void buzzer_test(uint16_t ms);

/** 立即静音并清掉节奏状态（刷卡确认/回座/出厂复位时调用）。 */
void buzzer_stop(void);


/** 1=蜂鸣器正处于需要人注意的鸣叫状态（报警/降频/试鸣）。供 Q 状态串的 buz 位使用。 */
bool buzzer_is_alarming(void);

/** 1=引脚当前正在发声（调试/自检用）。 */
bool buzzer_is_sounding(void);

/** 当前节奏模式（调试/自检用）。 */
buzzer_mode_t buzzer_mode(void);

#endif /* BUZZER_H */
