/**
 * chair_report.c - 设备标识 / 身份信息
 *
 * 说明：上报只走 chair_http.c（HMAC + 离线队列 NVS 持久化；
 * 本模块只负责设备编号/身份等静态信息，不做任何上报。
 * 这里只保留上层还在用的三件事：
 *   1) 设备 ID（Wi-Fi STA MAC 派生，给日志/主题用）
 *   2) 当前绑定人员信息（刷卡身份）
 *   3) 为空实现的 flush/dump 接口（避免上层改调用点）
 */
#include "chair_report.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "board_config.h"

static const char *TAG = "report";

static char s_dev[24];
static char s_person_id[20] = "local";
static char s_person_name[20] = "";
static char s_identity_src[8] = "none";

esp_err_t report_init(void)
{
    uint8_t mac[6] = {0};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
        snprintf(s_dev, sizeof(s_dev), "%02X%02X%02X%02X%02X%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else {
        snprintf(s_dev, sizeof(s_dev), "UNKNOWN");
    }
    ESP_LOGI(TAG, "设备 ID: %s（上报通道: %s）", s_dev,
             BOARD_ENABLE_MQTT_USER_REPORT ? "MQTT 事件流" : "HTTP 状态上报");
    return ESP_OK;
}

const char *report_device_id(void)
{
    return s_dev;
}

void report_set_identity(const char *person_id, const char *person_name, const char *src)
{
    snprintf(s_person_id, sizeof(s_person_id), "%s",
             (person_id && person_id[0]) ? person_id : "local");
    snprintf(s_person_name, sizeof(s_person_name), "%s", person_name ? person_name : "");
    snprintf(s_identity_src, sizeof(s_identity_src), "%s", (src && src[0]) ? src : "none");
}

void report_flush(void)
{
    /* 离线队列由 chair_http.c 负责，这里保持空实现。 */
}

void report_dump_outbox(void)
{
    ESP_LOGD(TAG, "离线队列由 HTTP 模块管理，本模块不做上报");
}
