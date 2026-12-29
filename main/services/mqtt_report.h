/**
 * mqtt_report.h - MQTT 事件上报 + 按需 Wi-Fi（通信协议需求 1 页版 v1.1）
 *
 * 设计要点：
 *   - 老人的每一次「坐下 / 起来 / 报警 / 解除」都是一条带**发生时刻**的事件，
 *     进 NVS 环形队列（掉电不丢），有网就发走，没网等下一个窗口补发（ts 保留原值）。
 *   - Wi-Fi 平时是关的（esp_wifi_stop），只有窗口期才开：
 *       报警类事件 -> 立即开窗（目标 ≤3 s 到后台）
 *       普通事件   -> 攒 BOARD_NET_BATCH_S 秒合并成一次连接
 *       心跳       -> 空座 30 分钟，其余 10 分钟，一发即关
 *   - 一个窗口里把「state 快照 + 积压事件 + 心跳」全发完再 disconnect + 关射频。
 *   - HTTP（chair_http.c）只保留给 OTA 用，不再做状态上报。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum {
    MQTT_EVT_POWER_ON = 0,
    MQTT_EVT_SIT_DOWN,        /* 坐下 */
    MQTT_EVT_STAND_UP,        /* 起来（dur = 这次坐了多少秒） */
    MQTT_EVT_LEAVE_ALARM,     /* 离座未归报警 */
    MQTT_EVT_SEDENTARY_ALARM, /* 久坐报警 */
    MQTT_EVT_ALARM_ESCALATE,  /* 报警升级 */
    MQTT_EVT_ALARM_CONFIRM,   /* 刷卡确认（dur = 报警持续多少秒） */
    MQTT_EVT_SENSOR_FAULT,
    MQTT_EVT_FAULT_CLEAR,
    MQTT_EVT_LOW_BATTERY,
    MQTT_EVT_WIFI_LOST,
    MQTT_EVT_WIFI_CONN,
    MQTT_EVT_OTA_START,
    MQTT_EVT_OTA_OK,
    MQTT_EVT_OTA_FAIL,
    MQTT_EVT_COUNT
} mqtt_evt_t;

/* 初始化：加载 seq / 环形队列，起上报任务，补一条 power_on */
esp_err_t mqtt_report_init(void);
uint32_t mqtt_report_sleep_budget_s(void);

/* 记一条事件并唤醒上报任务（dur：持续秒数，没有就传 0） */
void mqtt_report_event(mqtt_evt_t evt, uint32_t dur);

/* app_main 每 200ms 喂一次当前状态：快照 / 心跳 / 事件里都要带 */
void mqtt_report_set_state(uint8_t state, uint8_t alarm_type, uint8_t level);

/* 待发条数（给 Q 状态串/日志用） */
uint32_t mqtt_report_pending(void);

/* 网络状态：0=空闲 1=联网中 2=刚成功 3=失败（给小程序显示"数据已上传 HH:MM"） */
uint8_t mqtt_report_net_state(void);

/* 最近一次上报成功的时刻（epoch 秒，0=还没成功过） */
uint32_t mqtt_report_last_ok_ts(void);

/* 立刻开一次上报窗口（BLE 命令 M / 现场验证用），不等 45 s 合并 */
void mqtt_report_kick(void);
/* A 方案：提前把网连上并保持，报警发生时直接发（省掉关联+TLS 的 5~7 秒） */
void mqtt_report_prewarm(void);

const char *mqtt_report_evt_name(mqtt_evt_t evt);
