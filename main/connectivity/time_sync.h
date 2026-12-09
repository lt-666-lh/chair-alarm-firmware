/**
 * time_sync.h - SNTP 时间同步（骨架）
 *
 * 作用：
 *   - TLS 证书校验、契约里的 ts（epoch 秒）都要求正确时间
 *   - 未同步前用"基准时间 + 运行秒数"兜底，保证 ts 单调递增（骨架阶段方便先看报文）
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/* 启动 SNTP（非阻塞，后台自动同步） */
esp_err_t time_sync_init(void);

/* 是否已从 NTP 同步成功 */
bool time_sync_is_synced(void);

/* 当前时间戳（秒）：已同步返回真实 Unix 时间，未同步返回 基准时间+uptime */
uint32_t time_sync_now_ts(void);

/* 用外部可信时间（如 HTTPS 响应的 Date 头）设置系统时间并标记已同步 */
esp_err_t time_sync_set_unix(uint32_t ts);

/* 周期诊断：未同步时每 10 s 打印一次 SNTP 状态（在 net_poll 里周期调用） */
void time_sync_poll(void);
