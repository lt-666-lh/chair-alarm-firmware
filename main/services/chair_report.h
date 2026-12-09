/**
 * chair_report.h - 设备标识 / 身份信息（轻量接口）
 *
 * 实际上报走 HTTP（chair_http.c）。这里仅保留设备 ID、绑定人员信息，
 * 以及上层仍在调用的 report_init()/report_flush()/report_dump_outbox()。
 * 契约: D:\chair-alarm\docs\ 需求文档 / 后台开放接口
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/* 兼容旧代码的事件类型定义（HTTP 上报不吃这个枚举） */
typedef enum {
    REPORT_EVENT = 0,
    REPORT_ALARM,
} report_kind_t;

/* 初始化：取 Wi-Fi STA MAC 生成设备 ID */
esp_err_t report_init(void);

/* 设置当前绑定人员（绑定成功后调用；未绑定传 "local"） */
void report_set_identity(const char *person_id, const char *person_name, const char *src);

/* 当前设备 ID */
const char *report_device_id(void);

/* 空实现：保留调用点兼容（上报由 chair_http.c 负责） */
void report_flush(void);

/* 打印通道状态（调试用） */
void report_dump_outbox(void);
