/**
 * app_config.c - 运行时可配置参数实现（NVS 命名空间 "appcfg"）
 */
#include "app_config.h"

#include <string.h>
#include <stdio.h>

#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "nvs_flash.h"
#include "esp_log.h"

#include "board_config.h"

static const char *TAG = "appcfg";
#define NVS_NS "appcfg"

static app_config_t s_cfg;
static bool s_ready;
static char s_equipment[16];
static char s_secret[129];

/* 身份仅由生产工具成对写入，不从用户 NVS 或旧设备默认值回退。 */
static esp_err_t load_identity(void)
{
    esp_err_t err = nvs_flash_init_partition("identity");
    if (err != ESP_OK) return err;
    nvs_handle_t h;
    err = nvs_open_from_partition("identity", "device", NVS_READONLY, &h);
    if (err != ESP_OK) return err;
    size_t n = sizeof(s_equipment), k = sizeof(s_secret);
    err = nvs_get_str(h, "number", s_equipment, &n);
    if (err == ESP_OK) err = nvs_get_str(h, "secret", s_secret, &k);
    nvs_close(h);
    if (err != ESP_OK) return err;
    if (n < 2 || strspn(s_equipment, "0123456789") != n - 1 ||
        k < 2 || strlen(s_secret) != k - 1) return ESP_ERR_INVALID_ARG;
    return ESP_OK;
}
/* BUG-18：BLE 配置通道写设备编号/SSID 时，HTTP/上报任务可能同时读，
 * 字符串写到一半会被读到（半截字符串）。用自旋锁保护 s_cfg 的字符串写入。 */
static portMUX_TYPE s_cfg_lock = portMUX_INITIALIZER_UNLOCKED;

static void copy_str(char *dst, size_t dst_len, const char *src)
{
    if (!dst || dst_len == 0) {
        return;
    }
    portENTER_CRITICAL(&s_cfg_lock);
    if (!src) {
        dst[0] = '\0';
        portEXIT_CRITICAL(&s_cfg_lock);
        return;
    }
    strncpy(dst, src, dst_len - 1);
    dst[dst_len - 1] = '\0';
    portEXIT_CRITICAL(&s_cfg_lock);
}

void app_config_defaults(void)
{
    memset(&s_cfg, 0, sizeof(s_cfg));
    copy_str(s_cfg.wifi_ssid, sizeof(s_cfg.wifi_ssid), BOARD_WIFI_SSID);
    copy_str(s_cfg.wifi_pass, sizeof(s_cfg.wifi_pass), BOARD_WIFI_PASSWORD);
    s_cfg.sit_stable_ms = BOARD_PRESSURE_SIT_STABLE_MS;
    s_cfg.leave_stable_ms = BOARD_PRESSURE_LEAVE_STABLE_MS;
    s_cfg.leave_alarm_s = BOARD_LEAVE_ALARM_S;
    s_cfg.escalate_s = BOARD_ALARM_ESCALATE_S;
    s_cfg.sedentary_min = BOARD_SEDENTARY_MIN;
    s_cfg.heartbeat_s = BOARD_HTTP_HEARTBEAT_S;
    copy_str(s_cfg.ble_pin, sizeof(s_cfg.ble_pin), "123456");
}

static esp_err_t load_from_nvs(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) {
        return err;   /* 首次启动没有命名空间：保留默认值 */
    }

    size_t len;

    len = sizeof(s_cfg.wifi_ssid);
    nvs_get_str(h, "ssid", s_cfg.wifi_ssid, &len);
    len = sizeof(s_cfg.wifi_pass);
    nvs_get_str(h, "pass", s_cfg.wifi_pass, &len);
    len = sizeof(s_cfg.ble_pin);
    nvs_get_str(h, "pin", s_cfg.ble_pin, &len);

    uint16_t v;
    if (nvs_get_u16(h, "sit_ms", &v) == ESP_OK && v >= 100 && v <= 5000) s_cfg.sit_stable_ms = v;
    if (nvs_get_u16(h, "leave_ms", &v) == ESP_OK && v >= 100 && v <= 5000) s_cfg.leave_stable_ms = v;
    if (nvs_get_u16(h, "leave_s", &v) == ESP_OK && v >= 10 && v <= 600) s_cfg.leave_alarm_s = v;
    if (nvs_get_u16(h, "esc_s", &v) == ESP_OK && v >= 10 && v <= 600) s_cfg.escalate_s = v;
    if (nvs_get_u16(h, "sed_min", &v) == ESP_OK && v >= 30 && v <= 240) s_cfg.sedentary_min = v;
    if (nvs_get_u16(h, "hb_s", &v) == ESP_OK && v >= 30 && v <= 600) s_cfg.heartbeat_s = v;

    nvs_close(h);
    return ESP_OK;
}

esp_err_t app_config_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }
    esp_err_t err = load_identity();
    if (err != ESP_OK) return err;
    app_config_defaults();
    load_from_nvs();
    s_ready = true;
    ESP_LOGI(TAG, "配置已载入: SSID=%s 设备=%s 坐下=%ums 离开=%ums 离座报警=%us 升级=%us 久坐=%umin 心跳=%us",
             s_cfg.wifi_ssid, s_equipment, (unsigned)s_cfg.sit_stable_ms,
             (unsigned)s_cfg.leave_stable_ms, (unsigned)s_cfg.leave_alarm_s,
             (unsigned)s_cfg.escalate_s, (unsigned)s_cfg.sedentary_min, (unsigned)s_cfg.heartbeat_s);
    return ESP_OK;
}

const app_config_t *app_cfg(void)
{
    return &s_cfg;
}

esp_err_t app_config_set_wifi(const char *ssid, const char *pass)
{
    if (!ssid || strlen(ssid) == 0 || strlen(ssid) > 32) {
        return ESP_ERR_INVALID_ARG;
    }
    if (pass && strlen(pass) > 64) {
        return ESP_ERR_INVALID_ARG;
    }
    copy_str(s_cfg.wifi_ssid, sizeof(s_cfg.wifi_ssid), ssid);
    copy_str(s_cfg.wifi_pass, sizeof(s_cfg.wifi_pass), pass ? pass : "");
    return ESP_OK;
}

esp_err_t app_config_set_thresholds(const uint8_t *packed, uint8_t len)
{
    if (!packed || len < 12) {
        return ESP_ERR_INVALID_ARG;
    }
    uint16_t v[6];
    for (int i = 0; i < 6; i++) {
        v[i] = (uint16_t)(packed[i * 2] | (packed[i * 2 + 1] << 8));
    }
    /* 校验范围（与需求文档配置表一致） */
    if (v[0] < 100 || v[0] > 5000 || v[1] < 100 || v[1] > 5000) return ESP_ERR_INVALID_ARG;
    if (v[2] < 10 || v[2] > 600 || v[3] < 10 || v[3] > 600) return ESP_ERR_INVALID_ARG;
    if (v[4] < 30 || v[4] > 240 || v[5] < 30 || v[5] > 600) return ESP_ERR_INVALID_ARG;

    s_cfg.sit_stable_ms = v[0];
    s_cfg.leave_stable_ms = v[1];
    s_cfg.leave_alarm_s = v[2];
    s_cfg.escalate_s = v[3];
    s_cfg.sedentary_min = v[4];
    s_cfg.heartbeat_s = v[5];
    return ESP_OK;
}

/* 后台下发：只改这两项，其余 4 项原值不动。
 * 传入 -1 表示该项不改。范围与需求文档配置表一致。 */
esp_err_t app_config_set_alarm_thr(int sedentary_min, int leave_alarm_s)
{
    if (sedentary_min >= 0 && (sedentary_min < 30 || sedentary_min > 240)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (leave_alarm_s >= 0 && (leave_alarm_s < 10 || leave_alarm_s > 600)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (sedentary_min < 0 && leave_alarm_s < 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (sedentary_min >= 0) {
        s_cfg.sedentary_min = (uint16_t)sedentary_min;
    }
    if (leave_alarm_s >= 0) {
        s_cfg.leave_alarm_s = (uint16_t)leave_alarm_s;
    }
    return ESP_OK;
}

esp_err_t app_config_set_pin(const char *pin)
{
    size_t n = pin ? strlen(pin) : 0;
    if (n < 4 || n > 6) {
        return ESP_ERR_INVALID_ARG;
    }
    for (size_t i = 0; i < n; i++) {
        if (pin[i] < '0' || pin[i] > '9') {
            return ESP_ERR_INVALID_ARG;
        }
    }
    copy_str(s_cfg.ble_pin, sizeof(s_cfg.ble_pin), pin);
    return ESP_OK;
}

esp_err_t app_config_save(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    nvs_set_str(h, "ssid", s_cfg.wifi_ssid);
    nvs_set_str(h, "pass", s_cfg.wifi_pass);
    nvs_set_str(h, "pin", s_cfg.ble_pin);
    nvs_set_u16(h, "sit_ms", s_cfg.sit_stable_ms);
    nvs_set_u16(h, "leave_ms", s_cfg.leave_stable_ms);
    nvs_set_u16(h, "leave_s", s_cfg.leave_alarm_s);
    nvs_set_u16(h, "esc_s", s_cfg.escalate_s);
    nvs_set_u16(h, "sed_min", s_cfg.sedentary_min);
    nvs_set_u16(h, "hb_s", s_cfg.heartbeat_s);
    err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "配置已保存到 NVS");
    }
    return err;
}

uint32_t app_cfg_sit_stable_ms(void)   { return s_cfg.sit_stable_ms; }
uint32_t app_cfg_leave_stable_ms(void) { return s_cfg.leave_stable_ms; }
uint32_t app_cfg_leave_alarm_s(void)   { return s_cfg.leave_alarm_s; }
uint32_t app_cfg_escalate_s(void)      { return s_cfg.escalate_s; }
uint32_t app_cfg_sedentary_min(void)   { return s_cfg.sedentary_min; }
uint32_t app_cfg_heartbeat_s(void)     { return s_cfg.heartbeat_s; }
const char *app_cfg_device_secret(void) { return s_secret; }
const char *app_cfg_equipment(void)    { return s_equipment; }
const char *app_cfg_wifi_ssid(void)    { return s_cfg.wifi_ssid; }
const char *app_cfg_wifi_pass(void)    { return s_cfg.wifi_pass; }
const char *app_cfg_ble_pin(void)      { return s_cfg.ble_pin; }
