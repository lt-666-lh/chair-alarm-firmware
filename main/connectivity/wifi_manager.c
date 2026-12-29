/**
 * wifi_manager.c - Wi-Fi STA 连接管理（骨架，台架直连）
 */
#include "wifi_manager.h"

#include "app_config.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "board_config.h"
#include "esp_attr.h"
#include "esp_coexist.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"

/* 注意：TAG 不能用 "wifi" —— 那会同时打开 ESP-IDF Wi-Fi 驱动的全部 INFO 日志，
 * 在 sys_evt 任务上刷大量日志会加剧栈占用 */
static const char *TAG = "wifi_mgr";

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

static EventGroupHandle_t s_wifi_events;
static bool s_started;
static bool s_stopping;   /* 按需模式主动关网：别把 disconnect 当成掉线去重连 */
static int s_retry_num;
static atomic_uchar s_last_ap_channel;
static atomic_bool s_wifi_held_for_card;

static void poll_card_grace(void);

static const char *wifi_reason_text(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_NO_AP_FOUND: return "未找到目标热点";
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY: return "安全模式不兼容";
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD: return "认证模式未达门限";
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD: return "信号未达门限";
    case WIFI_REASON_AUTH_EXPIRE: return "认证超时";
    case WIFI_REASON_AUTH_FAIL: return "认证失败";
    case WIFI_REASON_ASSOC_FAIL: return "关联失败";
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT: return "密钥握手超时";
    case WIFI_REASON_BEACON_TIMEOUT: return "信标超时";
    default: return "其他断开原因";
    }
}

static const char *wifi_auth_text(wifi_auth_mode_t mode)
{
    switch (mode) {
    case WIFI_AUTH_OPEN: return "OPEN";
    case WIFI_AUTH_WPA2_PSK: return "WPA2-Personal";
    case WIFI_AUTH_WPA_WPA2_PSK: return "WPA/WPA2-Personal";
    case WIFI_AUTH_WPA2_ENTERPRISE: return "WPA2-Enterprise";
    case WIFI_AUTH_WPA3_PSK: return "WPA3-Personal";
    case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2/WPA3-Personal";
    default: return "其他";
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    static int64_t connect_started_us;
    static int64_t associated_us;
    static int8_t initial_power;
    static bool limited;
    static RTC_DATA_ATTR char low_power_ssid[33];
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        if (s_stopping) {
            return; /* 配网只扫描，不与 STA 连接争用射频 */
        }
        if (limited && esp_wifi_set_max_tx_power(initial_power) == ESP_OK) {
            limited = false;
        }
        if (!limited && low_power_ssid[0] && strcmp(low_power_ssid, app_cfg_wifi_ssid()) == 0 &&
            esp_wifi_get_max_tx_power(&initial_power) == ESP_OK && initial_power > 44 &&
            esp_wifi_set_max_tx_power(44) == ESP_OK) {
            limited = true;
            ESP_LOGI(TAG, "复用上次连接成功的 11dBm 发射上限");
        }
        connect_started_us = esp_timer_get_time();
        associated_us = 0;
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED) {
        const wifi_event_sta_connected_t *event = event_data;
        atomic_store(&s_last_ap_channel, event->channel);
        associated_us = esp_timer_get_time();
        ESP_LOGI(TAG, "热点已关联: 信道=%u 认证=%s(%d)，等待 IP",
                 (unsigned)event->channel, wifi_auth_text(event->authmode), (int)event->authmode);
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        if (s_stopping) {
            return;          /* 我们自己关的射频，不是掉线 */
        }
        connect_started_us = esp_timer_get_time();
        associated_us = 0;
        const wifi_event_sta_disconnected_t *event = event_data;
        if (s_retry_num < BOARD_WIFI_MAX_RETRY) {
            s_retry_num++;
            /* 认证超时且接收信号足够时，试用 11dBm 降低发射峰值。 */
            if (event->reason == WIFI_REASON_AUTH_EXPIRE && event->rssi >= -75 &&
                event->rssi < 0 && !limited && s_retry_num <= 2 &&
                esp_wifi_get_max_tx_power(&initial_power) == ESP_OK && initial_power > 44 &&
                esp_wifi_set_max_tx_power(44) == ESP_OK) {
                limited = true;
                ESP_LOGI(TAG, "认证超时，尝试 11dBm 发射上限");
            } else if (limited && s_retry_num >= 3 &&
                       esp_wifi_set_max_tx_power(initial_power) == ESP_OK) {
                limited = false;
                low_power_ssid[0] = 0;
                ESP_LOGI(TAG, "恢复原发射上限");
            }
            ESP_LOGW(TAG, "Wi-Fi 断开 reason=%u(%s) RSSI=%d，重连 %d/%d",
                     (unsigned)event->reason, wifi_reason_text(event->reason), (int)event->rssi,
                     s_retry_num, BOARD_WIFI_MAX_RETRY);
            esp_wifi_connect();
        } else {
            xEventGroupSetBits(s_wifi_events, WIFI_FAIL_BIT);
            ESP_LOGE(TAG, "Wi-Fi 重连失败 reason=%u(%s) RSSI=%d",
                     (unsigned)event->reason, wifi_reason_text(event->reason), (int)event->rssi);
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        if (associated_us > 0 && connect_started_us > 0) {
            ESP_LOGI(TAG, "获取 IP: %d.%d.%d.%d（Wi-Fi 关联 %dms，DHCP %dms）",
                     IP2STR(&event->ip_info.ip), (int)((associated_us - connect_started_us) / 1000),
                     (int)((esp_timer_get_time() - associated_us) / 1000));
            associated_us = 0;
        } else {
            ESP_LOGI(TAG, "获取 IP: %d.%d.%d.%d", IP2STR(&event->ip_info.ip));
        }
        /* 关联和 DHCP 完成后，预热等待与上报期间允许射频休眠。 */
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_ps(WIFI_PS_MIN_MODEM));
        snprintf(low_power_ssid, sizeof(low_power_ssid), "%s", limited ? app_cfg_wifi_ssid() : "");
        s_retry_num = 0;
        xEventGroupClearBits(s_wifi_events, WIFI_FAIL_BIT);
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

void wifi_manager_poll(void)
{
    poll_card_grace();
    static int64_t s_last_kick_us;
    if (!s_started || wifi_manager_is_connected()) {
        return;
    }
    /* 最后一次重连仍可能在进行，等断开回调明确置位后再接管。 */
    if (!(xEventGroupGetBits(s_wifi_events) & WIFI_FAIL_BIT)) {
        return;
    }
    int64_t now = esp_timer_get_time();
    if (now - s_last_kick_us < 10 * 1000 * 1000) {
        return;
    }
    s_last_kick_us = now;
    xEventGroupClearBits(s_wifi_events, WIFI_FAIL_BIT);
    if (esp_wifi_connect() != ESP_OK) {
        xEventGroupSetBits(s_wifi_events, WIFI_FAIL_BIT);
    }
    ESP_LOGW(TAG, "Wi-Fi 重试用尽，后台每 10 秒继续尝试重连");
}

/* SSID/密码是否还是占位符（未配置就不启动，避免台架上反复重连刷屏） */
static bool wifi_credentials_unset(void)
{
    const char *ssid = app_cfg_wifi_ssid();
    const char *pass = app_cfg_wifi_pass();
    return (ssid[0] == 0) ||
           (strcmp(ssid, "YOUR_WIFI_SSID") == 0) ||
           (strcmp(pass, "YOUR_WIFI_PASSWORD") == 0);
}

/* 驱动只初始化一次：esp_netif / esp_wifi_init / 事件注册 / 配置写入。
 * 按需 Wi-Fi 每次只是 start/stop，绝不能重复 init（会返回 ESP_ERR_INVALID_STATE
 * 并且重建 netif，之前连上的 socket 全废）。 */
static bool s_inited;

static esp_err_t wifi_init_once(void)
{
    if (s_inited) {
        return ESP_OK;
    }
    s_wifi_events = xEventGroupCreate();
    if (s_wifi_events == NULL) {
        return ESP_ERR_NO_MEM;
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    /* 国家码 CN：默认 "01" 会限制 12/13 信道，路由正好在那两个信道上就一个也扫不到 */
    esp_wifi_set_country_code("CN", true);
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        &wifi_event_handler, NULL, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20));
    wifi_config_t wifi_cfg = {0};
    snprintf((char *)wifi_cfg.sta.ssid, sizeof(wifi_cfg.sta.ssid), "%s", app_cfg_wifi_ssid());
    snprintf((char *)wifi_cfg.sta.password, sizeof(wifi_cfg.sta.password), "%s", app_cfg_wifi_pass());
    wifi_cfg.sta.threshold.authmode = (app_cfg_wifi_pass()[0] == 0) ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));
    /* 软件低功耗：保持连接与 IP，只让射频在 DTIM 间隙休眠；
     * 不用 PS_NONE（射频常开），也不频繁断开重连（重连+TLS 更耗电）。 */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_MIN_MODEM));
    s_inited = true;
    return ESP_OK;
}

esp_err_t wifi_manager_start(void)
{
    if (s_started) {
        return ESP_OK;
    }
    if (wifi_credentials_unset()) {
        ESP_LOGW(TAG, "Wi-Fi 未配置：请用 BLE 配置通道写入 SSID/密码后重启，跳过联网");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = wifi_init_once();
    if (err != ESP_OK) {
        return err;
    }
    /* 只指定从哪个信道开始扫描，路由器换信道时仍能自动找到。 */
    const uint8_t channel = atomic_load(&s_last_ap_channel);
    wifi_config_t config;
    if (channel != 0 && esp_wifi_get_config(WIFI_IF_STA, &config) == ESP_OK &&
        config.sta.channel != channel) {
        config.sta.channel = channel;
        if (esp_wifi_set_config(WIFI_IF_STA, &config) != ESP_OK) {
            ESP_LOGW(TAG, "设置 Wi-Fi 首选信道 %u 失败", (unsigned)channel);
        }
    }
    xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
    s_retry_num = 0;
    s_stopping = false;      /* 重新开网，恢复正常掉线重连 */
    ESP_ERROR_CHECK(esp_wifi_start());

    s_started = true;
    ESP_LOGI(TAG, "Wi-Fi 已启动，SSID=%s（等待连接）", app_cfg_wifi_ssid());
    return ESP_OK;
}

esp_err_t wifi_manager_set_on(bool on)
{
    if (on) {
        if (s_started) {
            return ESP_OK;      /* 已经在窗口里，别重复 start（会打断 MQTT 连接） */
        }
        esp_err_t e = wifi_manager_start();
        if (e == ESP_OK) {
            /* 窗口内关省电：手机热点（尤其开了"省电"的）在 MIN_MODEM 下常常
             * 四次握手/ DHCP 超时，短窗口没必要省这点电。 */
            esp_wifi_set_ps(WIFI_PS_NONE);
        }
        return e;
    }
    if (!s_started) {
        return ESP_OK;
    }
    s_stopping = true;
    esp_wifi_disconnect();
    esp_err_t err = esp_wifi_stop();     /* 射频下电，功耗回落到浅睡水平 */
    s_started = false;
    s_retry_num = 0;
    if (s_wifi_events) {
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
    }
    ESP_LOGI(TAG, "Wi-Fi 已关闭（按需模式，等下一次上报窗口再开）");
    return err;
}

/* ---------------- 网络租约（BUG-22） ---------------- */

static SemaphoreHandle_t s_lease_mutex;
static int s_lease_cnt;
static int64_t s_card_grace_until_us;   /* 由网络租约锁保护 */

static void lease_lock(void)
{
    if (s_lease_mutex == NULL) {
        s_lease_mutex = xSemaphoreCreateMutex();
    }
    if (s_lease_mutex) {
        xSemaphoreTake(s_lease_mutex, portMAX_DELAY);
    }
}

static void lease_unlock(void)
{
    if (s_lease_mutex) {
        xSemaphoreGive(s_lease_mutex);
    }
}

void wifi_manager_set_card_grace(bool enabled)
{
    lease_lock();
    s_card_grace_until_us = enabled ? esp_timer_get_time() + 20000000LL : 0;
    lease_unlock();
}

static void poll_card_grace(void)
{
    if (!atomic_load(&s_wifi_held_for_card)) {
        return;
    }
    lease_lock();
    if (s_lease_cnt == 0 && (esp_timer_get_time() >= s_card_grace_until_us ||
                             !wifi_manager_is_connected())) {
        atomic_store(&s_wifi_held_for_card, false);
        wifi_manager_set_on(false);
    }
    lease_unlock();
}

esp_err_t wifi_manager_acquire(void)
{
    lease_lock();
    esp_err_t err = ESP_OK;
    if (s_lease_cnt <= 0) {
        err = wifi_manager_set_on(true);
        if (err != ESP_OK) {
            lease_unlock();
            ESP_LOGW(TAG, "网络租约：申请失败（%s）", esp_err_to_name(err));
            return err;
        }
    }
    s_lease_cnt++;
    int n = s_lease_cnt;
    lease_unlock();
    ESP_LOGI(TAG, "网络租约：取得（持有 %d）", n);
    return ESP_OK;
}

bool wifi_manager_retain_connected(void)
{
    lease_lock();
    bool retained = s_lease_cnt > 0 && wifi_manager_is_connected();
    if (retained) {
        s_lease_cnt++;
    }
    lease_unlock();
    return retained;
}

void wifi_manager_release(void)
{
    if (s_lease_mutex == NULL) {
        return;                  /* 从没申请过，什么都不用做 */
    }
    lease_lock();
    if (s_lease_cnt <= 0) {
        /* 没持有就 release：绝不能顺手把别人的射频关掉 */
        lease_unlock();
        ESP_LOGW(TAG, "网络租约：当前没有持有，忽略这次 release");
        return;
    }
    s_lease_cnt--;
    int n = s_lease_cnt;
    if (n == 0) {
        if (esp_timer_get_time() < s_card_grace_until_us && wifi_manager_is_connected()) {
            if (!atomic_exchange(&s_wifi_held_for_card, true)) {
                esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
                ESP_LOGI(TAG, "Wi-Fi 进入刷卡保留期（省电模式）");
            }
        } else {
            atomic_store(&s_wifi_held_for_card, false);
            wifi_manager_set_on(false);
        }
    }
    lease_unlock();
    ESP_LOGI(TAG, "网络租约：释放（持有 %d）", n);
}

int wifi_manager_lease_count(void)
{
    return s_lease_cnt;
}

bool wifi_manager_net_busy(void)
{
    return s_lease_cnt > 0;
}

int wifi_manager_scan(wifi_ap_t *out, int max)
{
    if (out == NULL || max <= 0) {
        return -1;
    }
    if (wifi_init_once() != ESP_OK) {
        return -1;
    }
    bool was_on = s_started;
    if (!was_on) {
        s_stopping = true;          /* 扫完就关，期间不要把"断开"当成掉线 */
        if (esp_wifi_start() != ESP_OK) {
            s_stopping = false;
            return -1;
        }
        /* WiFi 刚 start 时射频还没稳，马上 scan 经常一台都扫不到 */
        vTaskDelay(pdMS_TO_TICKS(300));
    }

    /* 配网时 BLE 连接是活的，C3 只有一套射频：先把射频优先给 Wi-Fi，否则驻留时间
     * 被切成碎片，表现就是扫不到 AP。 */
    esp_wifi_set_ps(WIFI_PS_NONE);
    esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
    esp_coex_preference_set(ESP_COEX_PREFER_WIFI);

    wifi_scan_config_t cfg = {0};
    cfg.show_hidden = false;
    cfg.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    cfg.scan_time.active.min = 100;   /* 独占射频时不用等那么久，越快越好 */
    cfg.scan_time.active.max = 400;    /* 全信道约 1.3–3.9 秒扫完，手机等着重连 */

    /* C3 只有一套射频，BLE 连着时驻留时间被切得很碎，一轮很可能 0 台；
     * 连扫 3 轮，每轮之间让射频喘口气。 */
    int found = -1;
    /* 配网扫描时 BLE 已断开、射频独占，一轮就能扫全；轮数多了手机要干等。 */
    for (int round = 0; round < 2 && found <= 0; round++) {
        if (round > 0) {
            vTaskDelay(pdMS_TO_TICKS(300));
        }
        esp_err_t serr = esp_wifi_scan_start(&cfg, true);
        if (serr != ESP_OK) {
            ESP_LOGW(TAG, "扫描第 %d 轮起不来：%s", round + 1, esp_err_to_name(serr));
            continue;
        }
        uint16_t num = 0;
        if (esp_wifi_scan_get_ap_num(&num) != ESP_OK) {
            continue;
        }
        ESP_LOGI(TAG, "扫描第 %d 轮：%u 台", round + 1, (unsigned)num);
        if (num > (uint16_t)max) {
            num = (uint16_t)max;
        }
        if (num == 0) {
            found = 0;
            continue;
        }
        wifi_ap_record_t *recs = calloc(num, sizeof(wifi_ap_record_t));
        if (recs == NULL) {
            continue;
        }
        if (esp_wifi_scan_get_ap_records(&num, recs) == ESP_OK) {
            for (uint16_t i = 0; i < num; i++) {
                snprintf(out[i].ssid, sizeof(out[i].ssid), "%s", (const char *)recs[i].ssid);
                out[i].rssi = recs[i].rssi;
                out[i].authmode = recs[i].authmode;
                if (strcmp(out[i].ssid, app_cfg_wifi_ssid()) == 0 && out[i].ssid[0]) {
                    ESP_LOGI(TAG, "配网扫描命中目标: 信道=%u RSSI=%d dBm 认证=%s(%d)",
                             (unsigned)recs[i].primary, (int)recs[i].rssi,
                             wifi_auth_text(recs[i].authmode), (int)recs[i].authmode);
                }
            }
            found = (int)num;
        }
        free(recs);
    }

    /* 扫描结束把射频优先级还给共存调度，别让 BLE 一直吃亏 */
    esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
    if (was_on && wifi_manager_is_connected()) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_ps(WIFI_PS_MIN_MODEM));
    }

    if (!was_on) {
        esp_wifi_stop();
        s_stopping = false;
        if (s_wifi_events) {
            xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
        }
    }
    ESP_LOGI(TAG, "Wi-Fi 扫描完成：%d 台（radio %s）", found, was_on ? "原本开着" : "已关回");
    return found;
}

bool wifi_manager_is_on(void)
{
    return s_started;
}

bool wifi_manager_is_connected(void)
{
    if (!s_started || s_wifi_events == NULL) {
        return false;
    }
    return (xEventGroupGetBits(s_wifi_events) & WIFI_CONNECTED_BIT) != 0;
}

int wifi_manager_get_rssi(void)
{
    if (!wifi_manager_is_connected()) {
        return -127;
    }
    wifi_ap_record_t ap = {0};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        return ap.rssi;
    }
    return -127;
}

bool wifi_manager_wait_connected(uint32_t timeout_ms)
{
    if (!s_started || s_wifi_events == NULL) {
        return false;
    }
    EventBits_t bits = xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
                                           pdFALSE, pdFALSE, pdMS_TO_TICKS(timeout_ms));
    return (bits & WIFI_CONNECTED_BIT) != 0;
}

void wifi_manager_stop(void)
{
    if (!s_started) {
        return;
    }
    esp_wifi_stop();
    s_started = false;
}
