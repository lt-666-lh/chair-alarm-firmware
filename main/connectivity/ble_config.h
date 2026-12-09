/**
 * ble_config.h - BLE GATT 配置通道（P1）
 *
 * 服务 UUID 0xFF00（16 位厂商自定义）：
 *   0xFF01  写通道（配置命令，需 PIN 鉴权）
 *   0xFF02  读通道（当前阈值配置，12 字节）
 *
 * 写通道命令格式（首字节 = op）：
 *   'P' + 4~6 位数字         PIN 鉴权（成功后本次连接内可写其它命令）
 *   'W' + SSID(1~32 字节)    写 WiFi SSID
 *   'K' + 密码(0~64 字节)    写 WiFi 密码（长度受 ATT MTU 限制，默认 <=20）
 *   'E' + 10 位数字          写设备编号（equipmentNumber）
 *   'T' + 12 字节           写阈值：sit_ms, leave_ms, leave_alarm_s, escalate_s,
 *                          sedentary_min, heartbeat_s（各 uint16 小端）
 *   'S'                      保存到 NVS
 *   'R'                      保存并重启
 *   'C'                      清除绑定关系 + 白名单
 *   'B' [+ 2 字节小端 seconds] 进入工作人员卡登记窗口（默认 120s，5~600s）
 *                           仅鉴权后可用；窗口内贴卡 3 秒才允许登记，
 *                           超时/登记成功自动退出。
 * 每次写入后把结果写回 0xFF01：成功 "OK"、失败 "ERR:<code>"
 *
 * 安全约束（评审修复 2026-11-18）：
 *   未知 NFC 卡默认拒绝，不再"贴 3 秒自动入白名单"；
 *   登记必须由持 PIN 的管理员经 BLE 主动开窗，且窗口限时。
 */
#ifndef BLE_CONFIG_H
#define BLE_CONFIG_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

/** 初始化（在 ble_broadcaster_init() 之后调用） */
esp_err_t ble_config_init(void);

/* 登记窗口回调：由 app 层实现，返回 true 表示成功开窗；window_s 为窗口秒数 */
typedef bool (*ble_config_enroll_fn)(uint32_t window_s);
void ble_config_set_enroll_handler(ble_config_enroll_fn fn);

/* 状态查询回调：'Q' 命令调用，返回一行状态字符串（如 "OK:ST,1,0,0,255,1,0.2.3"）；
 * 返回 NULL 表示 app 层不支持，回 ERR:NOFN。 */
typedef const char *(*ble_config_status_fn)(void);
void ble_config_set_status_handler(ble_config_status_fn fn);

/** 供 ble_broadcaster 的 GAP 回调转发连接/断开事件（内部使用） */
struct ble_gap_event;
void ble_config_on_gap_event(struct ble_gap_event *event);

#endif /* BLE_CONFIG_H */
