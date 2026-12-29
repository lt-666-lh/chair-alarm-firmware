/**
 * ota_updater.c - 远程升级实现（详见 ota_updater.h）
 *
 * 接口：GET {BOARD_HTTP_BASE_URL}{BOARD_OTA_URL_PATH}?equipmentNumber={设备编号}
 * 签名：与上报接口同一套（canonical = METHOD\\nsignPath\\ntimestamp\\nnonce\\nsha256(body)）
 * 返回：data.version / data.downloadUrl
 */
#include "ota_updater.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "app_config.h"
#include "board_config.h"
#include "esp_attr.h"
#include <stdatomic.h>
#include "esp_rtc_time.h"
#include "esp_system.h"
#include "chair_http.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "mbedtls/md.h"
#include "time_sync.h"
#include "wifi_manager.h"

static const char *TAG = "ota";

/* 版本查询响应缓冲（实测约 900 字节） */
static char s_resp[2048];
static int s_resp_len;

/* ---------------- 杂项工具 ---------------- */

/* 32 字节 → 64 位小写十六进制 */
static void hex_encode(const unsigned char *in, size_t len, char *out)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2] = digits[in[i] >> 4];
        out[i * 2 + 1] = digits[in[i] & 0x0F];
    }
    out[len * 2] = '\0';
}

/* SHA-256(data) → 64 位小写十六进制 */
static esp_err_t sha256_hex(const void *data, size_t len, char out[65])
{
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (info == NULL) {
        return ESP_FAIL;
    }
    unsigned char digest[32];
    if (mbedtls_md(info, (const unsigned char *)data, len, digest) != 0) {
        return ESP_FAIL;
    }
    hex_encode(digest, sizeof(digest), out);
    return ESP_OK;
}

/* Base64(HMAC-SHA256(key, msg)) */
static esp_err_t hmac_b64(const char *key, const char *msg, char *out, size_t out_size)
{
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (info == NULL) {
        return ESP_FAIL;
    }
    mbedtls_md_context_t ctx;
    mbedtls_md_init(&ctx);
    esp_err_t ret = ESP_FAIL;
    unsigned char mac[32];
    size_t mac_len = 0;
    size_t b64_len = 0;
    if (mbedtls_md_setup(&ctx, info, 1) == 0 &&
        mbedtls_md_hmac_starts(&ctx, (const unsigned char *)key, strlen(key)) == 0 &&
        mbedtls_md_hmac_update(&ctx, (const unsigned char *)msg, strlen(msg)) == 0 &&
        mbedtls_md_hmac_finish(&ctx, mac) == 0) {
        mac_len = sizeof(mac);
        if (mbedtls_base64_encode((unsigned char *)out, out_size, &b64_len, mac, mac_len) == 0) {
            ret = ESP_OK;
        }
    }
    mbedtls_md_free(&ctx);
    return ret;
}

/* 16 字节随机数 → 32 位十六进制 nonce */
static void make_nonce(char out[33])
{
    unsigned char rnd[16];
    esp_fill_random(rnd, sizeof(rnd));
    hex_encode(rnd, sizeof(rnd), out);
}

/* 从 JSON 里取字符串字段（容忍冒号两侧空格），只处理 "key":"value" */
static bool json_get_str(const char *json, const char *key, char *out, size_t out_len)
{
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (p == NULL) {
        return false;
    }
    p += strlen(pat);
    while (*p != '\0' && *p != ':') {
        p++;
    }
    if (*p != ':') {
        return false;
    }
    p++;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p != '"') {
        return false;
    }
    p++;
    size_t i = 0;
    while (*p != '\0' && *p != '"' && (i + 1) < out_len) {
        out[i++] = *p++;
    }
    out[i] = '\0';
    return i > 0;
}

/* 版本号比较：a>b 返回 1，相等 0，小于 -1（按 major.minor.patch） */
static int version_cmp(const char *a, const char *b)
{
    int a1 = 0, a2 = 0, a3 = 0;
    int b1 = 0, b2 = 0, b3 = 0;
    sscanf(a, "%d.%d.%d", &a1, &a2, &a3);
    sscanf(b, "%d.%d.%d", &b1, &b2, &b3);
    if (a1 != b1) {
        return a1 > b1 ? 1 : -1;
    }
    if (a2 != b2) {
        return a2 > b2 ? 1 : -1;
    }
    if (a3 != b3) {
        return a3 > b3 ? 1 : -1;
    }
    return 0;
}

/* ---------------- HTTP 查询版本 ---------------- */

static esp_err_t http_evt(esp_http_client_event_t *evt)
{
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data != NULL && evt->data_len > 0) {
        if (s_resp_len + evt->data_len < (int)sizeof(s_resp)) {
            memcpy(s_resp + s_resp_len, evt->data, (size_t)evt->data_len);
            s_resp_len += evt->data_len;
            s_resp[s_resp_len] = '\0';
        }
    }
    return ESP_OK;
}

/* 查询平台最新版本；成功返回 ESP_OK 并填 out_version / out_url */
static esp_err_t query_latest_version(char *out_version, size_t version_len,
                                      char *out_url, size_t url_len)
{
    char url[192];
    /* 平台要求带设备编号查询参数；编号取自 NVS 配置（app_cfg_equipment），不是编译期常量 */
    snprintf(url, sizeof(url), "%s%s?equipmentNumber=%s",
             BOARD_HTTP_BASE_URL, BOARD_OTA_URL_PATH, app_cfg_equipment());

    uint32_t ts = time_sync_now_ts();
    char ts_str[16];
    snprintf(ts_str, sizeof(ts_str), "%lu", (unsigned long)ts);

    char nonce[33];
    make_nonce(nonce);

    char body_hash[65];
    if (sha256_hex("", 0, body_hash) != ESP_OK) {
        return ESP_FAIL;
    }

    char canonical[320];
    /* 签名只拼业务路径，不含 query（平台按 getRequestURI 校验）；改这里前先用 probe 脚本验签名 */
    snprintf(canonical, sizeof(canonical), "GET\n%s\n%s\n%s\n%s",
             BOARD_OTA_SIGN_PATH, ts_str, nonce, body_hash);

    char sig[64];
    if (hmac_b64(app_cfg_device_secret(), canonical, sig, sizeof(sig)) != ESP_OK) {
        ESP_LOGE(TAG, "签名失败");
        return ESP_FAIL;
    }

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = BOARD_OTA_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .keep_alive_enable = false,
        .event_handler = http_evt,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        return ESP_FAIL;
    }
    esp_http_client_set_header(client, "X-Device-Id", app_cfg_equipment());
    esp_http_client_set_header(client, "X-Timestamp", ts_str);
    esp_http_client_set_header(client, "X-Nonce", nonce);
    esp_http_client_set_header(client, "X-Signature", sig);

    s_resp_len = 0;
    s_resp[0] = '\0';
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "查询版本失败: %s", esp_err_to_name(err));
        return err;
    }
    if (status != 200) {
        ESP_LOGW(TAG, "查询版本 HTTP %d：%s", status, s_resp);
        return ESP_FAIL;
    }
    if (!json_get_str(s_resp, "version", out_version, version_len) ||
        !json_get_str(s_resp, "downloadUrl", out_url, url_len)) {
        ESP_LOGW(TAG, "响应里没有 version/downloadUrl（平台未配置版本？）：%s", s_resp);
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* ---------------- 下载并升级 ---------------- */

static void do_ota(const char *url, const char *new_version)
{
    ESP_LOGW(TAG, "开始升级到 %s：%s", new_version, url);

    esp_http_client_config_t http_cfg = {
        .url = url,
        .timeout_ms = 20000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .keep_alive_enable = false,
    };
    esp_https_ota_config_t ota_cfg = {
        .http_config = &http_cfg,
    };

    esp_https_ota_handle_t handle = NULL;
    esp_err_t err = esp_https_ota_begin(&ota_cfg, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA 开始失败: %s", esp_err_to_name(err));
        return;
    }

    int total = esp_https_ota_get_image_size(handle);
    ESP_LOGI(TAG, "固件大小 %d 字节", total);

    int last_pct = -10;
    for (;;) {
        err = esp_https_ota_perform(handle);
        if (err != ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
            break;
        }
        int read = esp_https_ota_get_image_len_read(handle);
        int pct = (total > 0) ? (int)((int64_t)read * 100 / total) : 0;
        if (pct >= last_pct + 10) {
            last_pct = pct;
            ESP_LOGI(TAG, "下载中 %d%%（%d/%d 字节）", pct, read, total);
        }
    }

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "下载失败: %s，放弃本次升级", esp_err_to_name(err));
        esp_https_ota_abort(handle);
        return;
    }
    if (!esp_https_ota_is_complete_data_received(handle)) {
        ESP_LOGE(TAG, "固件数据不完整，放弃本次升级");
        esp_https_ota_abort(handle);
        return;
    }

    err = esp_https_ota_finish(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "烧写/镜像校验失败: %s（坏包不会生效）", esp_err_to_name(err));
        return;
    }

    ESP_LOGW(TAG, "升级完成，2 秒后重启");
    vTaskDelay(pdMS_TO_TICKS(2000));
    esp_restart();
}

/* ---------------- 后台任务 ---------------- */

/* 深睡保留检查期限，避免每次压力唤醒都重新查版本。0 表示正在检查。 */
static RTC_DATA_ATTR atomic_uint s_ota_due_s;

uint32_t ota_sleep_budget_s(void)
{
    uint32_t due = s_ota_due_s;
    uint32_t now = esp_rtc_get_time_us() / 1000000;
    return due > now ? due - now : 0;
}

static void ota_wait(uint32_t seconds)
{
    s_ota_due_s = esp_rtc_get_time_us() / 1000000 + seconds;
    vTaskDelay((TickType_t)seconds * configTICK_RATE_HZ);
    s_ota_due_s = 0;
}

static void ota_task(void *arg)
{
    (void)arg;
    uint32_t first = esp_reset_reason() == ESP_RST_DEEPSLEEP ? ota_sleep_budget_s() : BOARD_OTA_FIRST_DELAY_S;
    ESP_LOGI(TAG, "OTA 任务启动：本地版本 %s，%d 秒后首次检查（每 %d 秒一次），剩余 heap=%u",
             BOARD_FW_VERSION, (int)first, BOARD_OTA_CHECK_INTERVAL_S,
             (unsigned)esp_get_free_heap_size());

    ota_wait(first);

    for (;;) {
        /* BUG-22：按需 Wi-Fi 下 OTA 必须自己拿网络。
         * 以前只判断 wifi_manager_is_connected()，正好在 MQTT 开网窗口里通过，
         * 窗口一关射频下电，DNS 立刻 getaddrinfo()=202(EAI_FAIL)。
         * 现在的顺序：拿租约 → 等 IP → 等 SNTP 对上时间 → 查版本 → 用完释放。 */
        bool net_ok = false;
        /* BUG-23：MQTT/HTTP 开网窗口正在用网时让路。两个 TLS 同时 setup 会把 C3 的堆抽干
         * （mbedtls_ssl_setup -0x7F00 = ALLOC_FAILED），谁也连不上。 */
        if (wifi_manager_lease_count() > 0) {
            ESP_LOGI(TAG, "OTA：网络正被上报窗口占用（持有 %d），等它结束再查版本",
                     wifi_manager_lease_count());
            ota_wait(60);
            continue;
        }
        chair_http_suspend(true);
        if (wifi_manager_acquire() != ESP_OK) {
            ESP_LOGW(TAG, "OTA：Wi-Fi 打不开（未配网？），2 分钟后重试");
            chair_http_suspend(false);
            ota_wait(120);
            continue;
        } else {
            ESP_LOGI(TAG, "OTA 取得网络（租约，持有 %d，空闲堆 %u）", wifi_manager_lease_count(),
                     (unsigned)esp_get_free_heap_size());
            if (!wifi_manager_is_connected() && !wifi_manager_wait_connected(BOARD_NET_WIFI_WAIT_MS)) {
                ESP_LOGW(TAG, "OTA：%d 秒内没连上 Wi-Fi，本轮跳过", BOARD_NET_WIFI_WAIT_MS / 1000);
            } else {
                if (!time_sync_is_synced()) {
                    ESP_LOGW(TAG, "OTA：时间未校准，先校时（最长 15 秒）");
                    time_sync_init();
                    for (int i = 0; i < 30 && !time_sync_is_synced(); i++) {
                        vTaskDelay(pdMS_TO_TICKS(500));
                    }
                }
                net_ok = time_sync_is_synced();
                if (!net_ok) {
                    ESP_LOGW(TAG, "OTA：还没对上时间，本轮跳过");
                }
            }
        }

        if (!net_ok) {
            wifi_manager_release();
            chair_http_suspend(false);
            ota_wait(120);
            continue;
        }

        char version[24] = {0};
        char url[256] = {0};
        esp_err_t qerr = query_latest_version(version, sizeof(version), url, sizeof(url));
        if (qerr == ESP_OK) {
            ESP_LOGI(TAG, "平台版本 %s，本地版本 %s", version, BOARD_FW_VERSION);
            if (version_cmp(version, BOARD_FW_VERSION) > 0) {
                do_ota(url, version);
                ESP_LOGE(TAG, "本次升级未完成，5 分钟后重试");
                wifi_manager_release();
                chair_http_suspend(false);
                ota_wait(300);
                continue;
            }
            ESP_LOGI(TAG, "已是最新版本，无需升级");
            wifi_manager_release();
            chair_http_suspend(false);
            /* BUG-24：这里原来是 pdMS_TO_TICKS(BOARD_OTA_CHECK_INTERVAL_S * 1000)。
             * pdMS_TO_TICKS 内部还要再乘一次 configTICK_RATE_HZ(1000)，
             * 21600*1000*1000 = 2.16e10 撑爆 uint32 后回绕成 125163520，
             * 于是"6 小时"实际变成 125136 tick ≈ 125 秒 ——
             * 设备每两分钟就开一次网查版本，白白吃掉 3~5% 射频占空比。
             * 直接按 tick 计数：21600 * 1000 = 21,600,000 tick，刚好 6 小时。 */
            ota_wait(BOARD_OTA_CHECK_INTERVAL_S);
        } else {
            /* 网络瞬时故障（刚连上 Wi-Fi 时常见）：2 分钟后重试，不要等 6 小时 */
            ESP_LOGW(TAG, "版本查询失败（%s），2 分钟后重试", esp_err_to_name(qerr));
            wifi_manager_release();
            chair_http_suspend(false);
            ota_wait(120);
        }
    }
}

esp_err_t ota_updater_start(void)
{
#if BOARD_ENABLE_OTA
    BaseType_t ok = xTaskCreate(ota_task, "ota", 10240, NULL, 3, NULL);
    if (ok != pdPASS) {
        ESP_LOGW(TAG, "10KB 栈创建失败（heap=%u），改 7KB 重试", (unsigned)esp_get_free_heap_size());
        ok = xTaskCreate(ota_task, "ota", 7168, NULL, 3, NULL);
    }
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "OTA 任务创建失败（heap=%u），本次启动不支持远程升级",
                 (unsigned)esp_get_free_heap_size());
        return ESP_FAIL;
    }
    return ESP_OK;
#else
    return ESP_OK;
#endif
}

void ota_updater_confirm_healthy(void)
{
    static bool done;
    if (done) {
        return;
    }
    /* 稳定运行 60 秒后才确认，避免"刚启动就崩"也把新固件标成有效 */
    if (esp_timer_get_time() < 60LL * 1000 * 1000) {
        return;
    }
    done = true;
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (running == NULL || esp_ota_get_state_partition(running, &state) != ESP_OK) {
        return;
    }
    if (state == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        ESP_LOGI(TAG, "新固件运行正常，已确认启动（取消回滚）：%s", esp_err_to_name(err));
    }
}
