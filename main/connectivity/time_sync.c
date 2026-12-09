/**
 * time_sync.c - SNTP 时间同步实现（骨架）
 */
#include "time_sync.h"

#include <stdlib.h>
#include <sys/time.h>
#include <time.h>

#include "board_config.h"
#include "esp_log.h"
#include "esp_sntp.h"
#include "esp_timer.h"

static const char *TAG = "time";

/* 台架基准时间（2026-11-01 00:00:00 UTC 附近，仅用于让 ts 单调递增；接 NTP 后自动换成真实时间） */
#define TIME_SYNC_BENCH_EPOCH 1793721600u

static bool s_init;
/* 一旦 NTP 同步成功就锁存：esp_sntp_get_sync_status() 在下一轮 poll 期间会回退成
 * RESET/IN_PROGRESS，直接用它会导致 ts 在真实时间和基准时间之间来回跳。 */
static bool s_synced;

esp_err_t time_sync_init(void)
{
    if (s_init) {
        return ESP_OK;
    }
    setenv("TZ", BOARD_TIMEZONE, 1);
    tzset();

    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, BOARD_NTP_SERVER);
    esp_sntp_init();
    s_init = true;
    ESP_LOGI(TAG, "SNTP 已启动: %s（等待同步，未同步时先用基准时间兜底）", BOARD_NTP_SERVER);
    return ESP_OK;
}

bool time_sync_is_synced(void)
{
    if (!s_init) {
        return false;
    }
    if (!s_synced && esp_sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) {
        s_synced = true;
    }
    return s_synced;
}

uint32_t time_sync_now_ts(void)
{
    time_t now = 0;
    time(&now);
    if (now > 1700000000) { /* RTC 已被 SNTP 校时：直接用系统时间 */
        if (!s_synced) {
            s_synced = true;
            ESP_LOGI(TAG, "NTP 已同步，时间戳切换为真实时间: ts=%u", (unsigned)now);
        }
        return (uint32_t)now;
    }
    return TIME_SYNC_BENCH_EPOCH + (uint32_t)(esp_timer_get_time() / 1000000LL);
}

esp_err_t time_sync_set_unix(uint32_t ts)
{
    if (ts < 1700000000u) {
        return ESP_ERR_INVALID_ARG;
    }
    struct timeval tv = {.tv_sec = (time_t)ts, .tv_usec = 0};
    if (settimeofday(&tv, NULL) != 0) {
        return ESP_FAIL;
    }
    if (!s_synced) {
        s_synced = true;
        ESP_LOGI(TAG, "已用外部时间校准系统时钟: ts=%u", (unsigned)ts);
    }
    return ESP_OK;
}

void time_sync_poll(void)
{
    static int64_t s_last_us;
    if (!s_init || s_synced) {
        return;
    }
    int64_t now = esp_timer_get_time();
    if (now - s_last_us < 10LL * 1000 * 1000) {
        return;
    }
    s_last_us = now;
    ESP_LOGW(TAG, "SNTP 未同步: status=%d（0=RESET 1=IN_PROGRESS 2=COMPLETED），ts 仍用基准时间",
             (int)esp_sntp_get_sync_status());
}
