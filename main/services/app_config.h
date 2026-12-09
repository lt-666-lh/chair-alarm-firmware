/**
 * app_config.h - 运行时可配置参数（NVS 持久化，BLE 配置通道写入）
 *
 * 设计：
 *   - 编译期默认值来自 board_config.h；
 *   - 开机从 NVS 读取覆盖项，读不到就用默认值；
 *   - BLE 写入后保存到 NVS，并立即生效（阈值类）或重启后生效（WiFi/设备编号）；
 *   - 所有读取都通过 getter，避免直接散用宏。
 */
#ifndef APP_CONFIG_H
#define APP_CONFIG_H

#include <stdint.h>
#include "esp_err.h"

typedef struct {
    /* 联网 */
    char wifi_ssid[33];
    char wifi_pass[65];
    /* 设备标识 */
    char equipment_number[16];
    /* 坐起判定（毫秒） */
    uint16_t sit_stable_ms;
    uint16_t leave_stable_ms;
    /* 报警（秒） */
    uint16_t leave_alarm_s;
    uint16_t escalate_s;
    /* 久坐（分钟） */
    uint16_t sedentary_min;
    /* 在线心跳（秒） */
    uint16_t heartbeat_s;
    /* BLE 配置通道 PIN（6 位数字） */
    char ble_pin[8];
} app_config_t;

/** 初始化：打开 NVS、载入配置（幂等；可重复调用） */
esp_err_t app_config_init(void);

/** 恢复默认值（不删除已保存的 NVS，除非调用 app_config_save） */
void app_config_defaults(void);

const app_config_t *app_cfg(void);

/* —— setter：返回 ESP_OK 表示校验通过且已更新（不自动保存） —— */
esp_err_t app_config_set_wifi(const char *ssid, const char *pass);
esp_err_t app_config_set_equipment(const char *equipment);
esp_err_t app_config_set_thresholds(const uint8_t *packed, uint8_t len); /* 6 x uint16 LE */

/* 后台下发：只改久坐/离座两项，-1 表示该项不改。范围 30–240 分钟 / 10–600 秒。 */
esp_err_t app_config_set_alarm_thr(int sedentary_min, int leave_alarm_s);
esp_err_t app_config_set_pin(const char *pin);

/** 把当前配置写入 NVS */
esp_err_t app_config_save(void);

/* —— 便捷 getter —— */
uint32_t app_cfg_sit_stable_ms(void);
uint32_t app_cfg_leave_stable_ms(void);
uint32_t app_cfg_leave_alarm_s(void);
uint32_t app_cfg_escalate_s(void);
uint32_t app_cfg_sedentary_min(void);
uint32_t app_cfg_heartbeat_s(void);
const char *app_cfg_equipment(void);
const char *app_cfg_wifi_ssid(void);
const char *app_cfg_wifi_pass(void);
const char *app_cfg_ble_pin(void);

#endif /* APP_CONFIG_H */
