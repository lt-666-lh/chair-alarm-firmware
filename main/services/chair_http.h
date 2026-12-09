/**
 * chair_http.h - 机构系统开放接口上报（HTTP + HMAC-SHA256 签名）
 *
 * 依据《压力检测设备开放接口设计文档》:
 *  - POST {base}{sign_path}  body: equipmentNumber / presenceStatus / connectStatus / battery
 *  - 请求头 X-Device-Id / X-Timestamp / X-Nonce / X-Signature
 *  - canonical = METHOD \n 业务路径 \n timestamp \n nonce \n hex(SHA256(body))
 *  - signature = Base64(HMAC-SHA256(deviceSecret, canonical))
 *
 * 离线时事件进入本地小队列（8 条），联网后按顺序补传；P0 只用现有 3 个业务字段。
 */
#ifndef CHAIR_HTTP_H
#define CHAIR_HTTP_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

esp_err_t chair_http_init(void);

/* presence: "occupied"/"empty"; connect: "INIT"/"ONLINE"/"OFFLINE"; battery: 0-100 或 -1=省略 */
esp_err_t chair_http_report(const char *presence, const char *connect, int battery);

/* 尝试补发离线队列 */
esp_err_t chair_http_flush(void);
void chair_http_poll(void);

/* 同步发一条状态（调用者保证网络已连）。
 * 用途：按需 Wi-Fi 的开网窗口里，在归还网络租约前把状态送到平台后台——
 * 后台列表只认这条 HTTP 接口，MQTT 那条它不看。返回 ESP_OK 表示已成功 POST。 */
esp_err_t chair_http_report_now(const char *presence, const char *connect, int battery);

/* BUG-23：MQTT 开网窗口期间暂停 HTTP 后台任务（C3 堆不够同时开两个 TLS 会话）。
 * 窗口内需要发状态时直接调 chair_http_report_now()。 */
void chair_http_suspend(bool on);
void chair_http_set_pressure(int pressure);

/* 传感器链路故障（BUG-01）：作为 sensorFault 字段上报，后台可据此判故障 */
void chair_http_set_fault(bool fault);

/* 离线队列待发条数 */
int chair_http_pending(void);

/* 最近一次上报结果（0=成功，负数=HTTP 错误码/内部错误，仅调试用） */
int chair_http_last_result(void);

#endif /* CHAIR_HTTP_H */
