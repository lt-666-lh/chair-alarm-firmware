/**
 * wake_manager.h - 低功耗唤醒管理（深睡 + NFC IRQ 唤醒）
 *
 * 依据《起坐报警器代码框架说明》第 9 章：
 *  - Si522A 的 ACD IRQ 作深睡唤醒源，由读卡事件把 MCU 叫醒
 *  - 深睡期间必须保持 Si522A 的 CS/RST 高电平，避免模块被误复位或片选浮动
 *  - ESP32-C3 只有 RTC GPIO（GPIO0~GPIO5）能做深睡唤醒，其它 GPIO 会返回
 *    ESP_ERR_INVALID_ARG，调用方应退回常驻轮询模式
 */
#ifndef WAKE_MANAGER_H
#define WAKE_MANAGER_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum {
    WAKE_CAUSE_COLD = 0,   /* 上电 / 复位 / 看门狗 */
    WAKE_CAUSE_NFC_IRQ,    /* 深睡中被 Si522A 的 ACD IRQ（GPIO7）唤醒 */
    WAKE_CAUSE_OTHER,
} wake_cause_t;

/** 读取本次启动的唤醒原因（基于 esp_sleep_get_wakeup_cause） */
wake_cause_t wake_manager_get_cause(void);

/**
 * 进入深睡：
 *  - 保持片选/复位高电平
 *  - 配置两路 IRQ 低电平唤醒（NFC_IRQ / PRS_IRQ，均低有效并保持到被清零）
 *  - 调用 esp_deep_sleep_start()，成功时不返回；配置失败时返回错误码，
 *    调用方应退化为常驻 ACD 轮询，不要盲目睡下去
 */
esp_err_t wake_manager_enter_deep_sleep(void);

#endif /* WAKE_MANAGER_H */
