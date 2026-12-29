/**
 * chair_http.c - 机构系统开放接口上报（签名 + 离线小队列）
 */
#include "chair_http.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "board_config.h"
#include "app_config.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "mbedtls/base64.h"
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"
#include "nvs.h"
#include "time_sync.h"
#include "wifi_manager.h"

static const char *TAG = "http";

#define OUTBOX_CAP 8

typedef struct {
    char presence[12];
    char connect[12];
    int16_t battery;
    int32_t pressure;   /* 压力值（力估算 g），-1=无 */
    uint32_t ts;
} report_item_t;

static report_item_t s_q[OUTBOX_CAP];
static int s_head;
static int s_tail;
static int s_count;
static bool s_inited;
static int s_last_result;
static int64_t s_next_try_us;
static uint32_t s_backoff_s = 5;
static char s_resp[256];
static uint32_t s_date_ts;
static volatile int32_t s_latest_pressure = -1; /* 最近一次压力值（g），跨任务读 */
static volatile bool s_fault;                   /* 传感器链路故障标志（BUG-01） */
/* MQTT、OTA 和 HTTP 后台发送共用此锁，设备一次只打开一个 TLS 会话。 */
static StaticSemaphore_t s_transport_lock_storage;
static SemaphoreHandle_t s_transport_lock;
static atomic_bool s_suspend;

/* ---------------- 离线队列持久化（掉电不丢报警） ----------------
 * 之前队列只在 RAM，掉电后报警全丢。这里把队列快照写进 NVS：
 *  - 状态变化（presence 变化）立即落盘；
 *  - 重复心跳最多 10 分钟落一次，控制 NVS 写磨损；
 *  - 队列清空时擦除 key。 */
#define OUTBOX_NVS_NS   "outbox"
#define OUTBOX_NVS_KEY  "q"
#define OUTBOX_BLOB_MAGIC 0x43484F51u   /* "CHOQ" */
typedef struct {
    uint32_t magic;
    uint16_t count;
    report_item_t items[OUTBOX_CAP];
} outbox_blob_t;

static int64_t s_outbox_saved_us;
static char s_outbox_last_presence[12];
static bool s_outbox_dirty;

static void outbox_save(void)
{
    nvs_handle_t h;
    if (nvs_open(OUTBOX_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (s_count == 0) {
        nvs_erase_key(h, OUTBOX_NVS_KEY);
        s_outbox_dirty = false;
    } else {
        outbox_blob_t b;
        memset(&b, 0, sizeof(b));
        b.magic = OUTBOX_BLOB_MAGIC;
        b.count = (uint16_t)s_count;
        for (int i = 0; i < s_count; i++) {
            b.items[i] = s_q[(s_head + i) % OUTBOX_CAP];
        }
        nvs_set_blob(h, OUTBOX_NVS_KEY, &b, sizeof(b));
        s_outbox_dirty = true;
        snprintf(s_outbox_last_presence, sizeof(s_outbox_last_presence), "%s",
                 s_q[(s_head + s_count - 1) % OUTBOX_CAP].presence);
    }
    nvs_commit(h);
    nvs_close(h);
    s_outbox_saved_us = esp_timer_get_time();
}

static void outbox_save_maybe(void)
{
    if (s_count <= 0) {
        return;
    }
    const char *newest = s_q[(s_head + s_count - 1) % OUTBOX_CAP].presence;
    bool changed = strcmp(newest, s_outbox_last_presence) != 0;
    int64_t now = esp_timer_get_time();
    if (!changed && s_outbox_saved_us != 0 &&
        (now - s_outbox_saved_us) < 600LL * 1000 * 1000) {
        return;    /* 心跳类重复项：10 分钟内不重复写 NVS */
    }
    outbox_save();
}

static void outbox_load(void)
{
    nvs_handle_t h;
    if (nvs_open(OUTBOX_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    outbox_blob_t b;
    size_t len = sizeof(b);
    esp_err_t err = nvs_get_blob(h, OUTBOX_NVS_KEY, &b, &len);
    nvs_close(h);
    if (err != ESP_OK || len != sizeof(b) || b.magic != OUTBOX_BLOB_MAGIC ||
        b.count > OUTBOX_CAP) {
        return;
    }
    s_head = 0;
    s_tail = 0;
    s_count = 0;
    for (int i = 0; i < b.count; i++) {
        s_q[s_tail] = b.items[i];
        s_tail = (s_tail + 1) % OUTBOX_CAP;
        s_count++;
    }
    s_outbox_dirty = true;
    if (s_count > 0) {
        snprintf(s_outbox_last_presence, sizeof(s_outbox_last_presence), "%s",
                 s_q[(s_head + s_count - 1) % OUTBOX_CAP].presence);
        ESP_LOGW(TAG, "从 NVS 恢复离线队列: %d 条（掉电前未上报）", s_count);
    }
}
void chair_http_set_pressure(int pressure) { s_latest_pressure = pressure; }
void chair_http_set_fault(bool fault) { s_fault = fault; }

/* ---------------- 异步上报命令队列 ----------------
 * 主循环里绝不能直接做 TLS 上报（一次握手/请求可能阻塞几秒，
 * 会把压力采样和 VOFA 波形输出饿死）。这里只入队，
 * 真正的发送由独立任务 http_worker 执行。 */
#define CMD_CAP 8
typedef struct {
    char presence[12];
    char connect[12];
    int16_t battery;
    int32_t pressure;
} http_cmd_t;

static http_cmd_t s_cmds[CMD_CAP];
static int s_cmd_head;
static int s_cmd_tail;
static int s_cmd_count;
static SemaphoreHandle_t s_cmd_lock;
static TaskHandle_t s_worker;

static void http_worker(void *arg);
static esp_err_t flush_queue_locked(void);

static void cmd_push(const char *presence, const char *connect, int battery, int pressure)
{
    if (s_cmd_lock) {
        xSemaphoreTake(s_cmd_lock, portMAX_DELAY);
    }
    if (s_cmd_count >= CMD_CAP) {
        s_cmd_head = (s_cmd_head + 1) % CMD_CAP;
        s_cmd_count--;
    }
    http_cmd_t *c = &s_cmds[s_cmd_tail];
    memset(c, 0, sizeof(*c));
    strncpy(c->presence, presence, sizeof(c->presence) - 1);
    strncpy(c->connect, connect, sizeof(c->connect) - 1);
    c->battery = (int16_t)battery;
    c->pressure = pressure;
    s_cmd_tail = (s_cmd_tail + 1) % CMD_CAP;
    s_cmd_count++;
    if (s_cmd_lock) {
        xSemaphoreGive(s_cmd_lock);
    }
    /* 低功耗：唤醒 worker 立即处理，不再靠 100ms 空轮询 */
    if (s_worker) {
        xTaskNotifyGive(s_worker);
    }
}

static bool cmd_pop(http_cmd_t *out)
{
    bool ok = false;
    if (s_cmd_lock) {
        xSemaphoreTake(s_cmd_lock, portMAX_DELAY);
    }
    if (s_cmd_count > 0) {
        *out = s_cmds[s_cmd_head];
        s_cmd_head = (s_cmd_head + 1) % CMD_CAP;
        s_cmd_count--;
        ok = true;
    }
    if (s_cmd_lock) {
        xSemaphoreGive(s_cmd_lock);
    }
    return ok;
}

static void hex_encode(const uint8_t *in, size_t len, char *out)
{
    static const char *hex = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2] = hex[(in[i] >> 4) & 0x0F];
        out[i * 2 + 1] = hex[in[i] & 0x0F];
    }
    out[len * 2] = '\0';
}

static void make_nonce(char out[33])
{
    uint8_t rnd[16];
    esp_fill_random(rnd, sizeof(rnd));
    hex_encode(rnd, sizeof(rnd), out);
}

static void sha256_hex(const char *data, char out[65])
{
    uint8_t hash[32] = {0};
    mbedtls_sha256((const unsigned char *)data, strlen(data), hash, 0);
    hex_encode(hash, sizeof(hash), out);
}

static int hmac_sha256_b64(const char *key, const char *msg, char *out, size_t out_len)
{
    uint8_t mac[32] = {0};
    size_t olen = 0;
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!info) {
        return -1;
    }
    int rc = mbedtls_md_hmac(info, (const unsigned char *)key, strlen(key),
                             (const unsigned char *)msg, strlen(msg), mac);
    if (rc != 0) {
        return rc;
    }
    rc = mbedtls_base64_encode((unsigned char *)out, out_len - 1, &olen, mac, sizeof(mac));
    if (rc != 0) {
        return rc;
    }
    out[olen] = '\0';
    return 0;
}

static void q_push(const char *presence, const char *connect, int battery, int pressure, uint32_t ts)
{
    /* 状态是"快照"不是"流水"：同一个 presence/connect 已有一条待发就直接更新它，
     * 不要排成一串重复的（以前会攒到 8 条，把队列挤满、日志刷"队列已满"）。 */
    for (int i = 0; i < s_count; i++) {
        report_item_t *o = &s_q[(s_head + i) % OUTBOX_CAP];
        if (strncmp(o->presence, presence, sizeof(o->presence)) == 0 &&
            strncmp(o->connect, connect, sizeof(o->connect)) == 0) {
            o->battery = (int16_t)battery;
            o->pressure = pressure;
            o->ts = (ts != 0) ? ts : time_sync_now_ts();
            s_outbox_dirty = true;
            return;
        }
    }
    if (s_count >= OUTBOX_CAP) {
        /* 丢最旧 */
        s_head = (s_head + 1) % OUTBOX_CAP;
        s_count--;
        ESP_LOGW(TAG, "上报队列已满，丢弃最旧一条");
    }
    report_item_t *it = &s_q[s_tail];
    strncpy(it->presence, presence, sizeof(it->presence) - 1);
    it->presence[sizeof(it->presence) - 1] = '\0';
    strncpy(it->connect, connect, sizeof(it->connect) - 1);
    it->connect[sizeof(it->connect) - 1] = '\0';
    it->battery = (int16_t)battery;
    it->pressure = pressure;
    /* BUG-13：补发必须保留原始时间戳（调用方传 now，补发队列沿用入队时间） */
    it->ts = (ts != 0) ? ts : time_sync_now_ts();
    s_tail = (s_tail + 1) % OUTBOX_CAP;
    s_count++;
    outbox_save_maybe();   /* 状态变化立即落盘；心跳类 10 分钟一次 */
}

static bool q_pop(report_item_t *out)
{
    if (s_count <= 0) {
        return false;
    }
    *out = s_q[s_head];
    s_head = (s_head + 1) % OUTBOX_CAP;
    s_count--;
    return true;
}


/* 把 HTTP Date 头（RFC 1123, GMT）转成 Unix 秒：Tue, 17 Nov 2026 03:19:01 GMT */
static int days_from_civil(int y, unsigned m, unsigned d)
{
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153u * (m + (m > 2 ? -3u : 9u)) + 2u) / 5u + d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (int)doe - 719468;
}

static bool parse_http_date(const char *s, uint32_t *out)
{
    char mon[4] = {0};
    int day = 0, year = 0, hh = 0, mm = 0, ss = 0;
    if (sscanf(s, "%*3s, %d %3s %d %d:%d:%d", &day, mon, &year, &hh, &mm, &ss) != 6) {
        return false;
    }
    static const char *mons[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    int mi = -1;
    for (int i = 0; i < 12; i++) {
        if (strcasecmp(mon, mons[i]) == 0) {
            mi = i + 1;
            break;
        }
    }
    if (mi < 0) {
        return false;
    }
    int64_t sec = (int64_t)days_from_civil(year, (unsigned)mi, (unsigned)day) * 86400 +
                  (int64_t)hh * 3600 + (int64_t)mm * 60 + ss;
    if (sec < 1700000000) {
        return false;
    }
    *out = (uint32_t)sec;
    return true;
}

/* 抓响应 Date 头（用来在没有 NTP 时校准时钟）与响应体（报错时打印） */
static esp_err_t http_evt(esp_http_client_event_t *evt)
{
    switch (evt->event_id) {
    case HTTP_EVENT_ON_HEADER:
        if (evt->header_key && evt->header_value && strcasecmp(evt->header_key, "Date") == 0) {
            uint32_t t = 0;
            if (parse_http_date(evt->header_value, &t)) {
                s_date_ts = t;
            }
        }
        break;
    case HTTP_EVENT_ON_DATA:
        if (evt->data && evt->data_len > 0) {
            size_t used = strlen(s_resp);
            if (used + (size_t)evt->data_len < sizeof(s_resp)) {
                memcpy(s_resp + used, evt->data, (size_t)evt->data_len);
                s_resp[used + (size_t)evt->data_len] = '\0';
            }
        }
        break;
    default:
        break;
    }
    return ESP_OK;
}

static int do_http_report(const char *body, const char *ts, const char *nonce, const char *sig)
{
    char url[192];
    snprintf(url, sizeof(url), "%s%s", BOARD_HTTP_BASE_URL, BOARD_HTTP_SIGN_PATH);

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = BOARD_HTTP_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .keep_alive_enable = false,
        .event_handler = http_evt,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        return -1;
    }
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "X-Device-Id", app_cfg_equipment());
    esp_http_client_set_header(client, "X-Timestamp", ts);
    esp_http_client_set_header(client, "X-Nonce", nonce);
    esp_http_client_set_header(client, "X-Signature", sig);
    esp_http_client_set_post_field(client, body, (int)strlen(body));

    s_resp[0] = '\0';
    s_date_ts = 0;
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    /* 没有 NTP 时用服务器 Date 头校准时钟（HTTPS 下可信） */
    if (s_date_ts && !time_sync_is_synced()) {
        time_sync_set_unix(s_date_ts);
    }
    esp_http_client_cleanup(client);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "HTTP 请求失败: %s", esp_err_to_name(err));
        return -2;
    }
    if (status != 200) {
        ESP_LOGW(TAG, "HTTP 返回 %d body=%s（签名/设备状态/参数错误，见接口文档错误码）", status,
                 s_resp[0] ? s_resp : "(空)");
        return status;
    }
    ESP_LOGI(TAG, "后台响应 HTTP 200: %s", s_resp);
    return 0;
}

esp_err_t chair_http_init(void)
{
    if (s_transport_lock == NULL) {
        s_transport_lock = xSemaphoreCreateMutexStatic(&s_transport_lock_storage);
    }
#if !BOARD_ENABLE_HTTP_REPORT
    ESP_LOGI(TAG, "HTTP 状态上报已关闭：不建任务、不开射频");
    return ESP_OK;
#endif
    if (s_inited) {
        return ESP_OK;
    }
    s_head = s_tail = s_count = 0;
    s_last_result = 0;
    s_inited = true;
    outbox_load();
    ESP_LOGI(TAG, "HTTP 上报就绪: %s%s 设备=%s", BOARD_HTTP_BASE_URL, BOARD_HTTP_SIGN_PATH,
             app_cfg_equipment());

    /* 异步上报任务：主循环只入队，TLS 收发放到这里做 */
    if (!s_cmd_lock) {
        s_cmd_lock = xSemaphoreCreateMutex();
    }
    if (!s_worker) {
        xTaskCreate(http_worker, "http_rep", 12288, NULL, 4, &s_worker);  /* BUG-18：8KB 跑 mbedTLS 偏紧 */
    }
    return ESP_OK;
}

/* BUG-14：n 是 snprintf 的"想要长度"，截断后 n > sizeof(body)，
 * 用 n 去算剩余空间会下溢成巨大 size_t（越界写）。这里统一按剩余空间裁剪。 */
#define BODY_APPEND(...)                                                       \
    do {                                                                       \
        if (n < (int)sizeof(body)) {                                           \
            int _r = snprintf(body + n, sizeof(body) - (size_t)n, __VA_ARGS__);\
            if (_r > 0) {                                                      \
                n += _r;                                                       \
                if (n > (int)sizeof(body)) {                                   \
                    n = (int)sizeof(body);                                     \
                }                                                              \
            }                                                                  \
        }                                                                      \
    } while (0)

static esp_err_t send_item(const report_item_t *it)
{
    char body[320];
    int n = snprintf(body, sizeof(body),
                     "{\"equipmentNumber\":\"%s\",\"presenceStatus\":\"%s\",\"connectStatus\":\"%s\"",
                     app_cfg_equipment(), it->presence, it->connect);
    if (n < 0) {
        return ESP_FAIL;
    }
    if (n > (int)sizeof(body)) {
        n = (int)sizeof(body);
    }
    if (it->battery >= 0 && it->battery <= 100) {
        BODY_APPEND(",\"battery\":%d", it->battery);
    }
    if (it->pressure >= 0) {
        int pressure = strcmp(it->presence, "empty") == 0 ? 0 : (int)it->pressure;
        BODY_APPEND(",\"pressure\":%d", pressure);
    }
    if (s_fault) {
        BODY_APPEND(",\"sensorFault\":1");
    }
    /* BUG-13：离线补发要带原始时间戳（接口按可选字段处理；后台不认识会忽略） */
    if (it->ts > 0) {
        BODY_APPEND(",\"ts\":%u", (unsigned)it->ts);
    }
    BODY_APPEND("}");

    char body_hash[65];
    sha256_hex(body, body_hash);

    /* 首次可能因未校时被服务端 40103（请求已过期）拒绝；HTTPS 响应的 Date 头会顺手校准时钟，
     * 这时用新时间戳重新签名再发一次（只重试一次）。 */
    for (int attempt = 0; attempt < 2; attempt++) {
        char ts[24];
        snprintf(ts, sizeof(ts), "%u", (unsigned)time_sync_now_ts());
        char nonce[33];
        make_nonce(nonce);
        char canonical[256];
        snprintf(canonical, sizeof(canonical), "POST\n%s\n%s\n%s\n%s",
                 BOARD_HTTP_SIGN_PATH, ts, nonce, body_hash);
        char sig[128];
        if (hmac_sha256_b64(app_cfg_device_secret(), canonical, sig, sizeof(sig)) != 0) {
            ESP_LOGE(TAG, "签名计算失败");
            return ESP_FAIL;
        }
        int rc = do_http_report(body, ts, nonce, sig);
        s_last_result = rc;
        /* BUG-15：401/403 是密钥/设备注册问题，重试多少次都不会好，
         * 直接丢弃该条并提示，避免每天上千次无效请求。 */
        if (rc == 401 || rc == 403) {
            ESP_LOGE(TAG, "HTTP %d：设备未注册或 deviceSecret 错误，丢弃该条不重试（核对设备编号/密钥）", rc);
            return ESP_ERR_INVALID_STATE;
        }
        if (rc == 0) {
            ESP_LOGI(TAG, "上报成功: %s", body);
            return ESP_OK;
        }
        if (attempt == 0 && time_sync_is_synced()) {
            ESP_LOGI(TAG, "已用服务器 Date 头校准时钟，重新签名重试一次");
            continue;
        }
        break;
    }
    return ESP_FAIL;
}

/* 同步和后台任务共用这份记录，只有成功的实时状态才重置心跳计时。 */
static esp_err_t send_live_item(const report_item_t *it, bool heartbeat)
{
    static int64_t last_sent_us;
    static char last_presence[sizeof(it->presence)];
    static char last_connect[sizeof(it->connect)];
    static bool last_fault;
    const bool fault = s_fault;
    const uint32_t heartbeat_s = BOARD_ENABLE_MQTT_USER_REPORT
                               ? (strcmp(it->presence, "empty") == 0 ? BOARD_IDLE_HEARTBEAT_S : BOARD_NET_HEARTBEAT_S)
                               : app_cfg_heartbeat_s();
    if (!heartbeat && last_sent_us != 0 && fault == last_fault &&
        strcmp(it->presence, last_presence) == 0 && strcmp(it->connect, last_connect) == 0 &&
        esp_timer_get_time() - last_sent_us < (int64_t)heartbeat_s * 1000000) {
        return ESP_ERR_NOT_FINISHED;
    }

    esp_err_t err = send_item(it);
    if (err == ESP_OK) {
        last_sent_us = esp_timer_get_time();
        memcpy(last_presence, it->presence, sizeof(last_presence));
        memcpy(last_connect, it->connect, sizeof(last_connect));
        last_fault = fault;
    }
    return err;
}

/* 节流：状态变化先记"待上报"，由 chair_http_poll() 按最小间隔发出，
 * 避免压力/状态抖动导致高频请求把后台压垮。 */
static char s_pend_presence[12];
static char s_pend_connect[12];
static int s_pend_battery = -1;   /* -1=无采样，发送时整段省略 battery 字段 */
static bool s_pend_valid;
static int64_t s_last_tx_us;
static bool s_tx_once;

esp_err_t chair_http_report(const char *presence, const char *connect, int battery)
{
#if !BOARD_ENABLE_HTTP_REPORT
    (void)presence; (void)connect; (void)battery;
    return ESP_OK;
#endif
    if (!s_inited) {
        chair_http_init();
    }
    strncpy(s_pend_presence, presence ? presence : "empty", sizeof(s_pend_presence) - 1);
    strncpy(s_pend_connect, connect ? connect : "ONLINE", sizeof(s_pend_connect) - 1);
    s_pend_battery = battery;   /* BUG：以前这里 (void)battery 丢掉了电量，后台永远收不到 */
    s_pend_valid = true;
    ESP_LOGI(TAG, "上报请求（节流）: %s/%s", s_pend_presence, s_pend_connect);
    return ESP_OK;
}

/* 主循环里调用：满足最小间隔才真正入队发送。
 * 网络由 MQTT 上报窗口开/关；窗口里 wifi_manager_net_busy() 为真，
 * 本任务被 s_suspend 按住，poll() 只在没人占 TLS 时排队。 */
void chair_http_poll(void)
{
#if !BOARD_ENABLE_HTTP_REPORT
    return;
#endif
    if (s_suspend || wifi_manager_net_busy()) {
        return;                     /* BUG-23：别人正占着 TLS，别插队 */
    }
    if (!s_pend_valid) {
        return;
    }
    int64_t now_us = esp_timer_get_time();
    /* BUG-09：心跳允许配到 30s，但最小上报间隔写死 60s 会把一半心跳吞掉。
     * 节流窗口取 min(默认最小间隔, 配置心跳)，保证心跳按配置发出。 */
    uint32_t min_s = BOARD_HTTP_MIN_INTERVAL_S;
    uint32_t hb_s = app_cfg_heartbeat_s();
    if (hb_s > 0 && hb_s < min_s) {
        min_s = hb_s;
    }
    if (s_tx_once && (now_us - s_last_tx_us) < (int64_t)min_s * 1000000) {
        return;
    }
    char presence[12];
    char connect[12];
    strncpy(presence, s_pend_presence, sizeof(presence) - 1);
    strncpy(connect, s_pend_connect, sizeof(connect) - 1);
    int battery = s_pend_battery;
    s_pend_valid = false;
    s_last_tx_us = now_us;
    s_tx_once = true;
    cmd_push(presence, connect, battery, s_latest_pressure);
    ESP_LOGI(TAG, "上报已排队: %s/%s（后台发送）", presence, connect);
}

/* 同步上报一条（按需 Wi-Fi 窗口用）：调用者必须先确认网络已连，
 * 并且必须在归还网络租约之前调用，否则请求会随射频下电被掐断。 */
esp_err_t chair_http_report_now(const char *presence, const char *connect, int battery, bool heartbeat)
{
#if !BOARD_ENABLE_HTTP_REPORT
    (void)presence;
    (void)connect;
    (void)battery;
    (void)heartbeat;
    return ESP_ERR_NOT_SUPPORTED;
#else
    if (!wifi_manager_is_connected()) {
        return ESP_ERR_INVALID_STATE;
    }
    /* 这条就是当前最权威的状态：清掉待发标记，免得同一窗口里 poll() 再排一条重复的 */
    s_pend_valid = false;
    report_item_t it;
    memset(&it, 0, sizeof(it));
    strncpy(it.presence, (presence && presence[0]) ? presence : "empty", sizeof(it.presence) - 1);
    strncpy(it.connect, (connect && connect[0]) ? connect : "ONLINE", sizeof(it.connect) - 1);
    it.battery = (int16_t)battery;
    it.pressure = s_latest_pressure;      /* 力估算（g），-1 表示这轮没有采样 */
    it.ts = 0;                            /* 实时上报不带 ts，后台按接收时间记 */
    esp_err_t err = send_live_item(&it, heartbeat);
    if (err == ESP_ERR_NOT_FINISHED) {
        return ESP_OK;
    }
    s_last_result = (err == ESP_OK) ? 0 : -1;
    s_last_tx_us = esp_timer_get_time();
    s_tx_once = true;
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "状态已同步到平台后台: %s/%s", it.presence, it.connect);
        /* 刚发的这条比队列里任何同状态都新：把同状态的历史项丢掉，别排着一串重复的 */
        int i = 0;
        while (i < s_count) {
            report_item_t *o = &s_q[(s_head + i) % OUTBOX_CAP];
            if (strncmp(o->presence, it.presence, sizeof(o->presence)) == 0 &&
                strncmp(o->connect, it.connect, sizeof(o->connect)) == 0) {
                for (int j = i; j < s_count - 1; j++) {
                    s_q[(s_head + j) % OUTBOX_CAP] = s_q[(s_head + j + 1) % OUTBOX_CAP];
                }
                s_count--;
                continue;
            }
            i++;
        }
        s_tail = (s_head + s_count) % OUTBOX_CAP;
        s_outbox_dirty = true;
    } else {
        ESP_LOGW(TAG, "同步上报失败: %s", esp_err_to_name(err));
    }
    return err;
#endif
}

static void http_worker(void *arg)
{
    (void)arg;
    for (;;) {
        if (xSemaphoreTake(s_transport_lock, 0) != pdTRUE) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(200));
            continue;
        }
        /* 复用已连上的窗口，并在本次上报完成前保留自己的网络租约。 */
        if (!wifi_manager_retain_connected()) {
            xSemaphoreGive(s_transport_lock);
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
            continue;
        }
        http_cmd_t c;
        bool handled = false;
        while (cmd_pop(&c)) {
            report_item_t it = {0};
            strncpy(it.presence, c.presence, sizeof(it.presence) - 1);
            strncpy(it.connect, c.connect, sizeof(it.connect) - 1);
            it.battery = c.battery;
            it.pressure = c.pressure;
            it.ts = time_sync_now_ts();
            esp_err_t src = send_live_item(&it, false);
            if (src == ESP_ERR_NOT_FINISHED) {
                continue;
            }
            if (src == ESP_ERR_INVALID_STATE) {
                ESP_LOGW(TAG, "该条被后台拒绝（凭证/注册问题），丢弃：%s/%s", it.presence, it.connect);
            } else if (src != ESP_OK) {
                q_push(it.presence, it.connect, it.battery, it.pressure, it.ts);
                ESP_LOGI(TAG, "上报失败，已入离线队列（待发 %d 条）", s_count);
            }
            handled = true;
        }
        if (!handled) {
            flush_queue_locked();
        }
        wifi_manager_release();
        xSemaphoreGive(s_transport_lock);
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(200));
    }
}

void chair_http_suspend(bool on)
{
    if (on) {
        xSemaphoreTake(s_transport_lock, portMAX_DELAY);
        s_suspend = true;
        return;
    }

    s_suspend = false;
    xSemaphoreGive(s_transport_lock);
    if (s_worker != NULL) {
        xTaskNotifyGive(s_worker);
    }
}

/* 补发离线队列。前提：调用者已持有网络租约且已连上 Wi-Fi（否则碰 esp_http_client_*
 * 会让 lwIP assert，见 chair_http_flush 注释）。worker 在窗口内直接调它。 */
static esp_err_t flush_queue_locked(void)
{
    if (s_count == 0) {
        return ESP_OK;
    }
    int64_t now_us = esp_timer_get_time();
    if (now_us < s_next_try_us) { /* 退避：失败后 5s 起，逐次翻倍到 60s */
        return ESP_OK;
    }
    ESP_LOGI(TAG, "补发离线队列：%d 条", s_count);
    while (s_count > 0) {
        report_item_t it;
        if (!q_pop(&it)) {
            break;
        }
        esp_err_t src = send_item(&it);
        if (src == ESP_ERR_INVALID_STATE) {
            s_backoff_s = 60;   /* 凭证问题：本轮不再补发，留着等人工修配置 */
            continue;
        }
        if (src != ESP_OK) {
            /* 失败：放回队列头，等下次 */
            s_head = (s_head + OUTBOX_CAP - 1) % OUTBOX_CAP;
            s_q[s_head] = it;
            s_count++;
            s_next_try_us = esp_timer_get_time() + (int64_t)s_backoff_s * 1000 * 1000;
            s_backoff_s = (s_backoff_s < 60) ? s_backoff_s * 2 : 60;
            return ESP_FAIL;
        }
    }
    s_next_try_us = 0;
    s_backoff_s = 5;
    if (s_outbox_dirty) {
        outbox_save();    /* 计数归零：擦除 NVS 快照 */
    }
    return ESP_OK;
}

/* 对外的补发入口：前提是调用者已持有网络租约且已连上 Wi-Fi（否则碰 esp_http_client_*
 * 会让 lwIP assert，见 BUG-21 注释）。 */
esp_err_t chair_http_flush(void)
{
#if !BOARD_ENABLE_HTTP_REPORT
    return ESP_OK;
#endif
    if (s_suspend || s_count == 0) {
        return ESP_OK;
    }
    if (wifi_manager_net_busy() || !wifi_manager_is_connected()) {
        return ESP_OK;
    }
    return flush_queue_locked();
}

bool chair_http_idle(void)
{
    return !s_pend_valid && !s_cmd_count && !s_suspend && !s_count;
}

int chair_http_pending(void)
{
    return s_count;
}

int chair_http_last_result(void)
{
    return s_last_result;
}
