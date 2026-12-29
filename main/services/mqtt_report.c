/**
 * mqtt_report.c - MQTT 事件上报 + 按需 Wi-Fi
 *
 * 结构：
 *   记录（RAM 环形队列 + NVS event_store 分区）-> wifi 窗口 -> MQTT publish
 *
 * 为什么窗口里才开 Wi-Fi：C3 单射频，常连时射频 24 h 待机约 60 mAh/天；
 * 按需 + 10 分钟心跳约 4 mAh/天（见《通信协议需求 1 页版》第 3 节）。
 * 窗口内 BLE 广播会抖一下，这是设计上接受的代价。
 */
#include "mqtt_report.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "board_config.h"
#include "esp_attr.h"
#include "esp_rtc_time.h"
#include "esp_system.h"
#include "app_config.h"
#include "battery_adc.h"
#include "chair_http.h"
#include "wifi_manager.h"
#include "time_sync.h"

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "mbedtls/md.h"
#include "mqtt_client.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "mqtt";

/* ---------------- 记录（事件） ---------------- */

typedef struct __attribute__((packed)) {
    uint32_t ts;        /* 事件发生时刻（epoch 秒；未校时=开机秒数） */
    uint32_t seq;       /* 单调递增，服务端按 (dev,seq) 去重 */
    uint16_t dur;       /* 持续秒数，0=无（stand_up=坐了多久） */
    uint8_t evt;        /* mqtt_evt_t */
    uint8_t state;      /* 事件发生后的状态 0..3 */
    uint8_t alarm_type; /* 0/1/2 */
    uint8_t level;      /* 0..3 */
    uint8_t time_sync;  /* 入队那一刻是否已校时 */
    uint32_t up;        /* 入队时的开机秒数：没校时的 ts 靠它在上报窗口里回算真实时刻 */
} evt_rec_t;

#define EVT_NVS_PART   "event_store"
#define EVT_NVS_NS     "mq"
#define EVT_NVS_KEY    "q"
#define EVT_BLOB_MAGIC 0x514D5455u   /* "QMTU"：加了 up 字段，旧 blob 直接作废重建 */

typedef struct {
    uint32_t magic;
    uint32_t seq_next;
    uint32_t count;
    uint32_t head;                      /* 最老一条的下标 */
    evt_rec_t items[BOARD_EVT_QUEUE_LEN];
} evt_store_t;

static evt_store_t s_q;
static SemaphoreHandle_t s_lock;
static TaskHandle_t s_task;
static atomic_bool s_urgent;            /* 新的坐起或报警事件可以立即开窗 */
static volatile bool s_dirty;           /* 队列有变化，需要落 NVS */
static atomic_bool s_kick;              /* 手动开窗（BLE 命令 M） */
static volatile int64_t s_prewarm_hold_us;  /* >0：本次窗口结束后保持连接等报警（A 方案） */
static bool s_ready;                    /* broker 地址已配置（占位符不算） */
static uint8_t s_net_state;             /* 0 空闲/1 联网中/2 成功/3 失败 */
static uint32_t s_last_ok_ts;
static RTC_DATA_ATTR atomic_uint s_last_hb_s;
static atomic_bool s_window_busy;
static int64_t s_pending_since_us;      /* 第一条事件入队的时刻，0=队列空（合并窗口起点） */
static volatile bool s_snap_dirty = true;  /* 状态快照需要重发（状态/报警/级别变了才置位） */
static int64_t s_next_window_us;        /* 失败退避：这个时刻之前不开窗 */
static RTC_DATA_ATTR uint32_t s_backoff_s = 3;
static RTC_DATA_ATTR atomic_uint s_retry_at_s;

/* 最近一次状态（心跳/快照用，由 app_main 每 200ms 喂一次） */
static atomic_uchar s_last_state;
static uint8_t s_last_alarm_type;
static uint8_t s_last_level;

static uint32_t heartbeat_s(void)
{
    return s_last_state == 0 ? BOARD_IDLE_HEARTBEAT_S : BOARD_NET_HEARTBEAT_S;
}

static uint32_t heartbeat_left(void)
{
    uint32_t elapsed = (uint32_t)(esp_rtc_get_time_us() / 1000000) - s_last_hb_s;
    uint32_t period = heartbeat_s();
    return elapsed < period ? period - elapsed : 0;
}

static uint32_t q_count(void);

uint32_t mqtt_report_sleep_budget_s(void)
{
    if (!s_ready || !s_task || s_window_busy || s_urgent || s_kick || s_dirty) return 0;
    if (s_retry_at_s) {
        uint32_t now = esp_rtc_get_time_us() / 1000000;
        return s_retry_at_s > now ? s_retry_at_s - now : 0;
    }
    if (q_count()) return 0;
    return heartbeat_left();
}

/* MQTT 运行时 */
static esp_mqtt_client_handle_t s_client;
static EventGroupHandle_t s_mqtt_eg;
#define MQTT_BIT_CONNECTED BIT0
#define MQTT_BIT_FAILED    BIT1     /* 握手/传输层报错：别再傻等满 CONNECT_TIMEOUT */
static volatile int s_pub_sent;
static volatile int s_pub_acked;

static char s_topic_evt[96];
static char s_topic_hb[96];
static char s_topic_state[96];
static char s_topic_cmd[96];
static char s_topic_ack[96];
static char s_pw[64];
static const char *s_dev = "0";

static const char *EVT_NAME[MQTT_EVT_COUNT] = {
    "power_on", "sit_down", "stand_up", "leave_alarm", "sedentary_alarm",
    "alarm_escalate", "alarm_confirm", "sensor_fault", "fault_clear",
    "low_battery", "wifi_lost", "wifi_conn", "ota_start", "ota_ok", "ota_fail",
};

const char *mqtt_report_evt_name(mqtt_evt_t evt)
{
    return (evt < MQTT_EVT_COUNT) ? EVT_NAME[evt] : "unknown";
}

/* 上报内容给人看，不是给机器看：中文事件名 + 一句人话。 */
static const char *EVT_CN[MQTT_EVT_COUNT] = {
    "开机", "坐下", "起身", "离座未归报警", "久坐报警",
    "报警升级", "报警解除", "传感器异常", "传感器恢复",
    "电量过低", "网络断开", "网络恢复", "开始升级", "升级完成", "升级失败",
};

static const char *evt_cn(uint8_t evt)
{
    return (evt < MQTT_EVT_COUNT) ? EVT_CN[evt] : "未知事件";
}

static const char *state_cn(uint8_t st)
{
    static const char *S[] = {"空闲", "有人", "报警", "故障", "绑定中", "低电"};
    return (st < 6) ? S[st] : "未知";
}

/* "2026-11-20 12:13:52"；设备不跑时区库，固定按东八区显示。
 * ts 还是兜底基准（未校时）时直接写"时间未校准"，不糊弄人。 */
static void fmt_time(uint32_t ts, char *out, size_t n)
{
    if (ts < 1600000000u) {
        snprintf(out, n, "时间未校准");
        return;
    }
    time_t t = (time_t)(ts + 8u * 3600u);
    struct tm tmv;
    gmtime_r(&t, &tmv);
    char tmp[64];
    snprintf(tmp, sizeof(tmp), "%04d-%02d-%02d %02d:%02d:%02d",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    if (n) {
        size_t k = strlen(tmp);
        if (k > n - 1) {
            k = n - 1;
        }
        memcpy(out, tmp, k);
        out[k] = '\0';
    }
}

/* 秒 -> "1 分 12 秒" */
static void fmt_dur(uint32_t s, char *out, size_t n)
{
    if (s < 60) {
        snprintf(out, n, "%u 秒", (unsigned)s);
    } else if (s < 3600) {
        snprintf(out, n, "%u 分 %u 秒", (unsigned)(s / 60), (unsigned)(s % 60));
    } else {
        snprintf(out, n, "%u 小时 %u 分", (unsigned)(s / 3600), (unsigned)((s % 3600) / 60));
    }
}

/* 一条事件翻译成人话 */
static void evt_detail(const evt_rec_t *r, char *out, size_t n)
{
    char d[40];
    switch (r->evt) {
    case MQTT_EVT_POWER_ON:          snprintf(out, n, "设备开机上线"); break;
    case MQTT_EVT_SIT_DOWN:          snprintf(out, n, "有人坐下了"); break;
    case MQTT_EVT_STAND_UP:
        fmt_dur(r->dur, d, sizeof(d));
        snprintf(out, n, "人起身离开，本次坐了 %s", d);
        break;
    case MQTT_EVT_LEAVE_ALARM:
        fmt_dur(r->dur, d, sizeof(d));
        snprintf(out, n, "离座未归：已经离开 %s，请安排人去看一下", d);
        break;
    case MQTT_EVT_SEDENTARY_ALARM:
        snprintf(out, n, "久坐提醒：已经连续坐了 %u 分钟", (unsigned)(r->dur / 60));
        break;
    case MQTT_EVT_ALARM_ESCALATE:
        snprintf(out, n, "报警升级到 L%u：一直没人处理", (unsigned)r->level);
        break;
    case MQTT_EVT_ALARM_CONFIRM:
        fmt_dur(r->dur, d, sizeof(d));
        snprintf(out, n, "护工已到现场刷卡解除报警（这次共 %s）", d);
        break;
    case MQTT_EVT_SENSOR_FAULT:      snprintf(out, n, "压力传感器异常，可能是垫子被压坏或线松了"); break;
    case MQTT_EVT_FAULT_CLEAR:       snprintf(out, n, "压力传感器已恢复正常"); break;
    default:
        snprintf(out, n, "%s", evt_cn(r->evt));
        break;
    }
}

/* ---------------- 队列 ---------------- */

static void q_reset(void)
{
    memset(&s_q, 0, sizeof(s_q));
    s_q.magic = EVT_BLOB_MAGIC;
}

static uint32_t q_count(void)
{
    return s_q.count;
}

static void q_push(const evt_rec_t *r)
{
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }
    if (s_q.count >= BOARD_EVT_QUEUE_LEN) {
        /* 满了丢最旧：新事件更重要（后台要的是最近发生了什么） */
        s_q.head = (s_q.head + 1) % BOARD_EVT_QUEUE_LEN;
        s_q.count--;
        ESP_LOGW(TAG, "事件队列已满（%d 条），丢弃最旧一条", BOARD_EVT_QUEUE_LEN);
    }
    uint32_t idx = (s_q.head + s_q.count) % BOARD_EVT_QUEUE_LEN;
    s_q.items[idx] = *r;
    s_q.count++;
    if (s_q.count == 1) {
        s_pending_since_us = esp_timer_get_time();   /* 合并窗口从这一刻开始算 */
    }
    s_dirty = true;
    xSemaphoreGive(s_lock);
}

/* 取第 i 条（0=最老），调用方持锁 */
static evt_rec_t *q_at(uint32_t i)
{
    return &s_q.items[(s_q.head + i) % BOARD_EVT_QUEUE_LEN];
}

static void q_pop(uint32_t n)
{
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }
    if (n > s_q.count) {
        n = s_q.count;
    }
    s_q.head = (s_q.head + n) % BOARD_EVT_QUEUE_LEN;
    s_q.count -= n;
    if (s_q.count == 0) {
        s_pending_since_us = 0;
    }
    s_dirty = true;
    xSemaphoreGive(s_lock);
}

static void q_save(void)
{
    if (!s_dirty) {
        return;
    }
    nvs_handle_t h;
    if (nvs_open_from_partition(EVT_NVS_PART, EVT_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) {
        nvs_close(h);
        return;
    }
    if (nvs_set_blob(h, EVT_NVS_KEY, &s_q, sizeof(s_q)) == ESP_OK && nvs_commit(h) == ESP_OK) {
        s_dirty = false;
    }
    xSemaphoreGive(s_lock);
    nvs_close(h);
}

static void q_load(void)
{
    q_reset();
    nvs_handle_t h;
    if (nvs_open_from_partition(EVT_NVS_PART, EVT_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    evt_store_t *tmp = malloc(sizeof(evt_store_t));
    if (tmp) {
        size_t len = sizeof(evt_store_t);
        if (nvs_get_blob(h, EVT_NVS_KEY, tmp, &len) == ESP_OK && len == sizeof(evt_store_t) &&
            tmp->magic == EVT_BLOB_MAGIC && tmp->count <= BOARD_EVT_QUEUE_LEN) {
            memcpy(&s_q, tmp, sizeof(s_q));
            ESP_LOGI(TAG, "恢复离线队列：%lu 条，下一个 seq=%lu",
                     (unsigned long)s_q.count, (unsigned long)s_q.seq_next);
        }
        free(tmp);
    }
    nvs_close(h);
}

/* ---------------- 密码：Base64(HMAC-SHA256(secret, dev)) ---------------- */

static void derive_password(void)
{
    uint8_t mac[32];
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (info == NULL ||
        mbedtls_md_hmac(info, (const uint8_t *)app_cfg_device_secret(), strlen(app_cfg_device_secret()),
                        (const uint8_t *)s_dev, strlen(s_dev), mac) != 0) {
        s_pw[0] = 0;
        return;
    }
    size_t olen = 0;
    if (mbedtls_base64_encode((unsigned char *)s_pw, sizeof(s_pw), &olen, mac, sizeof(mac)) != 0) {
        s_pw[0] = 0;
        return;
    }
    s_pw[olen] = 0;
}

/* ---------------- MQTT 客户端 ---------------- */

static void cmd_handle(const char *data, int len);

static void mqtt_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    esp_mqtt_event_handle_t ev = (esp_mqtt_event_handle_t)data;
    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        s_pub_sent = 0;
        s_pub_acked = 0;
        xEventGroupSetBits(s_mqtt_eg, MQTT_BIT_CONNECTED);
        esp_mqtt_client_subscribe(ev->client, s_topic_cmd, 1);
        ESP_LOGI(TAG, "MQTT 已连接 %s", s_topic_cmd);
        break;
    case MQTT_EVENT_DISCONNECTED:
        xEventGroupClearBits(s_mqtt_eg, MQTT_BIT_CONNECTED);
        ESP_LOGW(TAG, "MQTT 断开");
        break;
    case MQTT_EVENT_ERROR:
        if (ev->error_handle != NULL) {
            if (ev->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT ||
                ev->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
                xEventGroupSetBits(s_mqtt_eg, MQTT_BIT_FAILED);
            }
        }
        break;
    case MQTT_EVENT_PUBLISHED:
        s_pub_acked++;
        break;
    case MQTT_EVENT_DATA:
        if (ev->data && ev->data_len > 0) {
            static char buf[512];
            int n = ev->data_len < (int)sizeof(buf) - 1 ? ev->data_len : (int)sizeof(buf) - 1;
            memcpy(buf, ev->data, n);
            buf[n] = 0;
            cmd_handle(buf, n);
        }
        break;
    default:
        break;
    }
}

/* 电量片段：有采样才拼 ,"battery":xx；没采样(或引脚悬空被判 ABSENT)时返回空串，
 * 整段省略——和 HTTP 上报、需求 FR-06.6 的"省略不覆盖"保持一致。
 * 注意：MQTT 三条上行报文（state/evt/hb）以前压根没带电量，所以后台/订阅端
 * 只看 MQTT 是看不到电量的，这里补上。 */
static const char *batt_json(char *out, size_t n)
{
    int pct = battery_percent();
    if (pct < 0 || pct > 100) {
        out[0] = '\0';
        return out;
    }
    snprintf(out, n, ",\"battery\":%d", pct);
    return out;
}

static int mqtt_publish(const char *topic, const char *json, int qos, int retain){
    if (s_client == NULL) {
        return -1;
    }
    int len = (int)strlen(json);
    int id = esp_mqtt_client_publish(s_client, topic, json, len, qos, retain);
    if (id >= 0 && qos > 0) {
        s_pub_sent++;      /* 只有 QoS1 才有 PUBACK，QoS0 不算进等待 */
    }
    return id;
}

/* QoS1 等 PUBACK：都确认了才把这些事件从队列里删掉，否则下次补发 */
static bool mqtt_wait_acks(int timeout_ms)
{
    int64_t t0 = esp_timer_get_time();
    while (s_pub_acked < s_pub_sent) {
        if (esp_timer_get_time() - t0 > (int64_t)timeout_ms * 1000) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return true;
}

static esp_mqtt_client_handle_t mqtt_open(void)
{
    if (strncmp(BOARD_MQTT_URI, "mqtts://", 8) != 0) {
        ESP_LOGE(TAG, "BOARD_MQTT_URI 必须是 mqtts:// 开头（明文 1883 不接受）");
        return NULL;
    }
    if (s_pw[0] == 0) {
        ESP_LOGE(TAG, "MQTT 密码派生失败");
        return NULL;
    }

    static char lwt[64];
    snprintf(lwt, sizeof(lwt), "{\"online\":false,\"dev\":\"%s\"}", s_dev);

    esp_mqtt_client_config_t cfg = {0};
    cfg.broker.address.uri = BOARD_MQTT_URI;
    cfg.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.credentials.username = s_dev;
    cfg.credentials.authentication.password = s_pw;
    cfg.credentials.client_id = s_dev;
    cfg.session.keepalive = BOARD_MQTT_KEEPALIVE_S;
    cfg.session.disable_clean_session = true;   /* cleanSession=false：掉线期间的 QoS1 由 broker 存 */
    cfg.session.last_will.topic = s_topic_state;
    cfg.session.last_will.msg = lwt;
    cfg.session.last_will.msg_len = (int)strlen(lwt);
    cfg.session.last_will.qos = 1;
    cfg.session.last_will.retain = 1;
    cfg.network.timeout_ms = BOARD_MQTT_CONNECT_TIMEOUT;
    cfg.network.reconnect_timeout_ms = 3000;
    /* BUG-23：窗口由我们自己开关，不许 esp-mqtt 后台自动重连——
     * 否则关窗/失败后它会在窗口外偷偷再开一个 TLS，和 HTTP 抢堆。 */
    cfg.network.disable_auto_reconnect = true;

    esp_mqtt_client_handle_t c = esp_mqtt_client_init(&cfg);
    if (c == NULL) {
        return NULL;
    }
    esp_mqtt_client_register_event(c, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);

    xEventGroupClearBits(s_mqtt_eg, MQTT_BIT_CONNECTED | MQTT_BIT_FAILED);
    if (esp_mqtt_client_start(c) != ESP_OK) {
        esp_mqtt_client_destroy(c);
        return NULL;
    }
    /* 同时等「连上」和「报错」：TLS 握手挂了（实测 mbedtls_ssl_handshake -0x7280）时
     * esp-mqtt 自己会 abort 连接但不会通知我们，只能白等到超时。报错位一置立刻收摊。 */
    EventBits_t bits = xEventGroupWaitBits(s_mqtt_eg, MQTT_BIT_CONNECTED | MQTT_BIT_FAILED,
                                           pdFALSE, pdFALSE,
                                           pdMS_TO_TICKS(BOARD_MQTT_CONNECT_TIMEOUT));
    if ((bits & MQTT_BIT_CONNECTED) == 0) {
        if ((bits & MQTT_BIT_FAILED) == 0) {
            ESP_LOGW(TAG, "MQTT 连接超时（%d ms）", BOARD_MQTT_CONNECT_TIMEOUT);
        }
        esp_mqtt_client_stop(c);
        esp_mqtt_client_destroy(c);
        return NULL;
    }
    return c;
}

/* 关窗：disconnect + stop + destroy。
 * LWT（online:false，retain）由 broker 侧兜底，掉线判定不依赖这里等够时间，
 * 所以延时压到够 TCP 把 DISCONNECT 推出去就行：30ms + 20ms。 */
static void mqtt_close(void)
{
    if (s_client == NULL) {
        return;
    }
    esp_mqtt_client_disconnect(s_client);
    vTaskDelay(pdMS_TO_TICKS(30));
    esp_mqtt_client_stop(s_client);
    vTaskDelay(pdMS_TO_TICKS(20));
    esp_mqtt_client_destroy(s_client);
    s_client = NULL;
}

/* ---------------- 下行指令 ---------------- */

/* 从 JSON 里抠一个整数字段，找不到返回 def。只够解析下行指令用。 */
static int json_int_field(const char *json, const char *key, int def)
{
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (p == NULL) {
        return def;
    }
    p = strchr(p + strlen(pat), ':');
    if (p == NULL) {
        return def;
    }
    p++;
    while (*p == ' ' || *p == '"') {
        p++;
    }
    if (*p >= '0' && *p <= '9') {
        return atoi(p);
    }
    return def;
}

static void cmd_handle(const char *json, int len)
{
    (void)len;
    char cmd_id[40] = {0};
    char cmd[24] = {0};
    const char *p = strstr(json, "\"cmdId\"");
    if (p) {
        p = strchr(p, ':');
        if (p) {
            p++;
            while (*p == ' ' || *p == '"') {
                p++;
            }
            int i = 0;
            while (*p && *p != '"' && *p != ',' && *p != '}' && i < (int)sizeof(cmd_id) - 1) {
                cmd_id[i++] = *p++;
            }
            cmd_id[i] = 0;
        }
    }
    p = strstr(json, "\"cmd\"");
    if (p) {
        p = strchr(p, ':');
        if (p) {
            p++;
            while (*p == ' ' || *p == '"') {
                p++;
            }
            int i = 0;
            while (*p && *p != '"' && *p != ',' && *p != '}' && i < (int)sizeof(cmd) - 1) {
                cmd[i++] = *p++;
            }
            cmd[i] = 0;
        }
    }
    ESP_LOGI(TAG, "收到下行指令 cmdId=%s cmd=%s", cmd_id[0] ? cmd_id : "(无)", cmd[0] ? cmd : "(无)");

    /* 支持的下行指令：
     *   sync / report   -> 补一条状态快照
     *   set_thr         -> 后台改报警阈值（久坐分钟 / 离座秒），护工端无此权限
     * 其余一律回失败，不静默吞掉。 */
    bool ok = (strcmp(cmd, "sync") == 0 || strcmp(cmd, "report") == 0);
    bool is_set_thr = (strcmp(cmd, "set_thr") == 0);

    if (is_set_thr) {
        /* 解析 {"cmd":"set_thr","cmdId":"x","sedentaryMin":90,"leaveAlarmS":240}
         * 没写的字段按 -1 处理，即该项不改。 */
        int sed = json_int_field(json, "sedentaryMin", -1);
        int leave = json_int_field(json, "leaveAlarmS", -1);
        /* 后台也可能写下划线，两种都认 */
        if (sed < 0) sed = json_int_field(json, "sedentary_min", -1);
        if (leave < 0) leave = json_int_field(json, "leave_alarm_s", -1);

        esp_err_t terr = app_config_set_alarm_thr(sed, leave);
        if (terr == ESP_OK) {
            app_config_save();
            ok = true;
            ESP_LOGI(TAG, "后台改阈值：久坐 %d 分钟，离座 %d 秒（-1=不改）", sed, leave);
        } else {
            ok = false;
            ESP_LOGW(TAG, "后台改阈值被拒：久坐 %d，离座 %d（范围 30-240 分钟 / 10-600 秒）",
                     sed, leave);
        }
    }
    if (ok) {
        char snap[256];
        snprintf(snap, sizeof(snap),
                         "{\"online\":true,\"dev\":\"%s\",\"state\":%u,\"alarmType\":%u,\"level\":%u,"
                         "\"sedentaryMin\":%u,\"leaveAlarmS\":%u,"
                         "\"ts\":%lu,\"pending\":%lu,\"fw\":\"%s\"}",
                         s_dev, (unsigned)s_last_state, (unsigned)s_last_alarm_type,
                         (unsigned)s_last_level,
                         (unsigned)app_cfg_sedentary_min(), (unsigned)app_cfg_leave_alarm_s(),
                         (unsigned long)time_sync_now_ts(),
                         (unsigned long)q_count(), BOARD_FW_VERSION);
        mqtt_publish(s_topic_state, snap, 1, 1);
    }

    if (cmd_id[0]) {
        char ack[384];
        char atbuf[32];
        fmt_time((uint32_t)time_sync_now_ts(), atbuf, sizeof(atbuf));
        snprintf(ack, sizeof(ack),
                 "{\"设备\":\"%s\",\"时间\":\"%s\",\"事件\":\"指令回执\",\"指令ID\":\"%s\","
                 "\"成功\":%s,\"说明\":\"%s\",\"久坐分钟\":%u,\"离座秒\":%u}",
                 s_dev, atbuf, cmd_id, ok ? "true" : "false",
                 ok ? (is_set_thr ? "报警阈值已更新并保存" : "已执行，状态已重新上报")
                    : (is_set_thr ? "阈值超出范围：久坐 30–240 分钟，离座 10–600 秒"
                                  : "这条指令暂不支持"),
                 (unsigned)app_cfg_sedentary_min(), (unsigned)app_cfg_leave_alarm_s());
        mqtt_publish(s_topic_ack, ack, 1, 0);
    }
}

/* ---------------- 一个上报窗口 ---------------- */

static bool net_up(void)
{
    s_net_state = 1;
    if (wifi_manager_acquire() != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi 打不开（未配网？）");
        return false;
    }
    int64_t t0 = esp_timer_get_time();
    while (!wifi_manager_is_connected()) {
        if (esp_timer_get_time() - t0 > (int64_t)BOARD_NET_WIFI_WAIT_MS * 1000) {
            ESP_LOGW(TAG, "等 IP 超时（%d ms）", BOARD_NET_WIFI_WAIT_MS);
            wifi_manager_release();      /* 拿不到 IP 就把租约还回去，别让射频空转 */
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    /* 0.3.2：窗口内同步等 SNTP（最多 8 s）。ntp.aliyun.com 走 UDP 123，
     * 手机热点/受限 NAT 下经常不通，同步不上就等于每个窗口白烧满 8 秒
     * （实测 net+sntp 段 2.8~6.3 s，大半是这段空等）。 */
    if (!time_sync_is_synced()) {
        time_sync_init();
        int64_t t1 = esp_timer_get_time();
        while (!time_sync_is_synced() && esp_timer_get_time() - t1 < 8000000) {
            vTaskDelay(pdMS_TO_TICKS(200));
        }
    }
    return true;
}

/* 返回 true 表示这一轮把该发的都发出去了（队列可清） */
/* 把队列里前 limit 条按 seq 发出去（不弹队列），成功条数累加到 *sent_out */
static bool drain_events(uint32_t limit, uint32_t *sent_out)
{
    for (uint32_t i = 0; i < limit; i++) {
        evt_rec_t rec;
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
            rec = *q_at(i);
            xSemaphoreGive(s_lock);
        } else {
            return false;
        }
        /* 入队时没校时的 ts 是"基准时间+开机秒"，上报时若已校时，
         * 用 (当前真实时间 - 已过秒数) 回算成真实发生时刻。 */
        uint32_t ts = rec.ts;
        bool ts_ok = rec.time_sync != 0;
        if (!ts_ok && time_sync_is_synced()) {
            uint32_t now_up = (uint32_t)(esp_timer_get_time() / 1000000);
            uint32_t now_ts = (uint32_t)time_sync_now_ts();
            uint32_t age = (now_up >= rec.up) ? (now_up - rec.up) : 0;
            ts = (now_ts > age) ? (now_ts - age) : now_ts;
            ts_ok = true;
        }
        char etbuf[32];
        char edur[40];
        char edetail[160];
        char ebatt[24];
        char js[512];
        fmt_time(ts, etbuf, sizeof(etbuf));
        fmt_dur(rec.dur, edur, sizeof(edur));
        evt_detail(&rec, edetail, sizeof(edetail));
        batt_json(ebatt, sizeof(ebatt));
        snprintf(js, sizeof(js),
                 "{\"设备\":\"%s\",\"时间\":\"%s\",\"事件\":\"%s\",\"说明\":\"%s\","
                 "\"时长\":\"%s\",\"状态\":\"%s\",\"级别\":\"L%u\",\"序号\":%lu,"
                 "\"时间准\":%s,\"固件\":\"%s\"%s}",
                 s_dev, etbuf, evt_cn(rec.evt), edetail, edur,
                 state_cn(rec.state), (unsigned)rec.level, (unsigned long)rec.seq,
                 ts_ok ? "true" : "false", BOARD_FW_VERSION, ebatt);
        if (mqtt_publish(s_topic_evt, js, 1, 0) < 0) {
            return false;
        }
        (*sent_out)++;
        /* 每 10 条等一下 PUBACK，避免 outbox 塞满 */
        if ((*sent_out % 10) == 0 && !mqtt_wait_acks(BOARD_MQTT_ACK_TIMEOUT_MS)) {
            return false;
        }
    }
    return mqtt_wait_acks(BOARD_MQTT_ACK_TIMEOUT_MS);
}

/* 窗口计时：射频开着就是在烧电，必须知道这 15 秒花在哪一段 */
static int64_t s_t_all;
static int64_t s_t_mark;
#define WIN_MARK(stage) do { \
        int64_t _n = esp_timer_get_time(); \
        ESP_LOGI(TAG, "窗口计时: %s %d ms", stage, (int)((_n - s_t_mark) / 1000)); \
        s_t_mark = _n; \
    } while (0)

static void report_platform_status(bool heartbeat)
{
#if BOARD_ENABLE_HTTP_REPORT
    bool occupied = (s_last_state == 1) || (s_last_state == 2 && s_last_alarm_type == 2);
    esp_err_t err = chair_http_report_now(occupied ? "occupied" : "empty", "ONLINE",
                                          battery_percent(), heartbeat);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "后台状态同步失败（%s），下一窗口再试", esp_err_to_name(err));
    }
#endif
}

static bool do_window(void)
{
    s_t_all = esp_timer_get_time();
    s_t_mark = s_t_all;
    uint32_t pending = q_count();
    bool hb_due = heartbeat_left() == 0;
    ESP_LOGI(TAG, "开网窗口：待发 %lu 条，心跳%s（空闲堆 %u，最大块 %u）", (unsigned long)pending,
             hb_due ? "到期" : "未到", (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));

    /* 独占 TLS，允许和手表 UDP 共用同一条 Wi-Fi 连接。 */
    chair_http_suspend(true);
    if (!net_up()) {
        chair_http_suspend(false);
        s_net_state = 3;          /* net_up 失败时自己已经归还租约 */
        return false;
    }
    WIN_MARK("net+sntp");

    /* 静默窗口：没有待发事件、心跳未到、状态也没变 —— 这个窗口里没有任何东西要
     * 通过 MQTT 说。开 MQTT 光 TLS 握手就 2 s、等 PUBACK 再 1.4 s，纯属烧电。
     * 后台列表靠的是下面的 HTTP 状态接口，照发不误，新鲜度不受影响。 */
    bool mqtt_wanted = !(pending == 0 && !hb_due && !s_snap_dirty);
    bool all_ok = true;
    uint32_t sent = 0;

    if (!mqtt_wanted) {
        ESP_LOGI(TAG, "静默窗口：跳过 MQTT，检查 HTTP 是否需要同步");
        report_platform_status(false);
        wifi_manager_release();
        chair_http_suspend(false);
        ESP_LOGI(TAG, "窗口计时: 静默窗口全程 %d ms",
                 (int)((esp_timer_get_time() - s_t_all) / 1000));
        return true;
    }

    s_client = mqtt_open();
    if (s_client == NULL) {
        ESP_LOGI(TAG, "MQTT 连接失败，继续同步后台设备状态");
        report_platform_status(false);
        wifi_manager_release();
        chair_http_suspend(false);
        s_net_state = 3;
        return false;
    }
    WIN_MARK("mqtt-tls");
    /* 1) 状态快照（retained，后台一订阅就能看到当前状态）
     * 只有状态/报警/级别真的变了才重发：状态没变还发，每个心跳窗口都要白等一个
     * PUBACK（实测 1.3~1.8 s，全是公网往返），而 retained 值本来就是对的。 */
    if (s_snap_dirty) {
        char tbuf[32];
        char detail[128];
        char snap[480];
        char sbatt[24];
        fmt_time((uint32_t)time_sync_now_ts(), tbuf, sizeof(tbuf));
        if (s_last_state == 2) {
            snprintf(detail, sizeof(detail), "正在报警：%s，级别 L%u，还没人处理",
                     (s_last_alarm_type == 1) ? "离座未归" : "久坐", (unsigned)s_last_level);
        } else {
            snprintf(detail, sizeof(detail), "当前%s，没有报警", state_cn(s_last_state));
        }
        batt_json(sbatt, sizeof(sbatt));
        snprintf(snap, sizeof(snap),
                 "{\"设备\":\"%s\",\"时间\":\"%s\",\"事件\":\"状态快照\",\"说明\":\"%s\","
                 "\"状态\":\"%s\",\"级别\":\"L%u\",\"报警\":\"%s\",\"待上传\":%lu,"
                 "\"久坐分钟\":%u,\"离座秒\":%u,"
                 "\"在线\":true,\"固件\":\"%s\"%s}",
                 s_dev, tbuf, detail, state_cn(s_last_state), (unsigned)s_last_level,
                 (s_last_alarm_type == 1) ? "离座未归" : (s_last_alarm_type == 2 ? "久坐" : "无"),
                 (unsigned long)pending,
                 (unsigned)app_cfg_sedentary_min(), (unsigned)app_cfg_leave_alarm_s(),
                 BOARD_FW_VERSION, sbatt);
        if (mqtt_publish(s_topic_state, snap, 1, 1) < 0) {
            all_ok = false;
        } else if (!mqtt_wait_acks(BOARD_MQTT_ACK_TIMEOUT_MS)) {
            all_ok = false;
        } else {
            s_snap_dirty = false;
        }
    }
    WIN_MARK("snapshot+ACK");

    /* 2) 积压事件：按 seq 顺序补发，ts 用原始发生时刻 */
    if (all_ok) {
        all_ok = drain_events(pending, &sent);
    }
    WIN_MARK("drain-events");

    /* 2.5) A 方案预热：网已经连上了，先别关——报警一发生就在这条连接上发出去 */
    if (all_ok && s_prewarm_hold_us > 0) {
        s_prewarm_hold_us = 0;
        int64_t hold_end = esp_timer_get_time() + (int64_t)BOARD_PREWARM_HOLD_S * 1000000;
        ESP_LOGI(TAG, "预热：保持连接最多 %d 秒，等报警", BOARD_PREWARM_HOLD_S);
        while (esp_timer_get_time() < hold_end && q_count() == 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        uint32_t late = q_count();
        if (late > 0) {
            ESP_LOGI(TAG, "预热命中：%lu 条待发，立刻发", (unsigned long)late);
            if (!drain_events(late, &sent)) {
                all_ok = false;
            }
        } else {
            ESP_LOGI(TAG, "预热结束：这段时间没有报警");
        }
    }
    WIN_MARK("prewarm-hold");
    /* 3) 心跳 */
    if (hb_due) {
        char hbuf[32];
        char hdetail[192];
        char hb[352];
        char hbatt[24];
        uint32_t up_s = (uint32_t)(esp_timer_get_time() / 1000000);
        char updur[40];
        fmt_time((uint32_t)time_sync_now_ts(), hbuf, sizeof(hbuf));
        fmt_dur(up_s, updur, sizeof(updur));
        snprintf(hdetail, sizeof(hdetail),
                 "设备在线，Wi-Fi 信号 %d dBm，还有 %lu 条没上传，已连续运行 %s",
                 wifi_manager_get_rssi(), (unsigned long)q_count(), updur);
        batt_json(hbatt, sizeof(hbatt));
        snprintf(hb, sizeof(hb),
                 "{\"设备\":\"%s\",\"时间\":\"%s\",\"事件\":\"心跳\",\"说明\":\"%s\","
                 "\"固件\":\"%s\"%s}",
                 s_dev, hbuf, hdetail, BOARD_FW_VERSION, hbatt);
        mqtt_publish(s_topic_hb, hb, 0, 0);
        s_last_hb_s = esp_rtc_get_time_us() / 1000000;
    }
    WIN_MARK("heartbeat");

    /* 3.5) 平台后台查数据走的是 HTTP 状态接口（不是 MQTT）：
     * 先关 MQTT（释放它的 TLS 上下文），再发 HTTP——C3 同时开两条 TLS 会 -0x7F00。
     * 必须在 release() 之前发完，否则射频下电会掐断请求。 */
    mqtt_close();
    WIN_MARK("close-mqtt");

    /* 4) HTTP 状态同步 */
    report_platform_status(hb_due);
    WIN_MARK("http-post");

    wifi_manager_release();
    chair_http_suspend(false);
    WIN_MARK("rf-off");
    ESP_LOGI(TAG, "窗口计时: 全程 %d ms（射频开着这么久，按 100mA 折算 %d.%02d mAh）",
             (int)((esp_timer_get_time() - s_t_all) / 1000),
             (int)(((esp_timer_get_time() - s_t_all) / 1000) * 100 / 3600000),
             (int)((((esp_timer_get_time() - s_t_all) / 1000) * 100 % 3600000) / 36000));

    if (all_ok) {
        if (sent > 0) {
            q_pop(sent);
            q_save();
        }
        s_net_state = 2;
        s_last_ok_ts = time_sync_now_ts();
        s_backoff_s = 3;
        ESP_LOGI(TAG, "窗口完成：发出 %lu 条，剩 %lu 条", (unsigned long)sent,
                 (unsigned long)q_count());
    } else {
        s_net_state = 3;
        ESP_LOGW(TAG, "窗口未完成（PUBACK 超时），保留 %lu 条下次补发",
                 (unsigned long)q_count());
    }
    return all_ok;
}

/* ---------------- 上报任务 ---------------- */

static void mqtt_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (!s_ready) {
            /* 还没配 broker：只在本地排队，一个字节都不发（省电，也别去抖 BLE） */
            q_save();
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        int64_t now = esp_timer_get_time();
        uint32_t pending = q_count();
        bool hb_due = heartbeat_left() == 0;
        bool batch_due = s_retry_at_s || ((pending > 0) && (s_pending_since_us > 0) &&
                         (now - s_pending_since_us) >= (int64_t)BOARD_NET_BATCH_S * 1000000);
        bool ready_time = now >= s_next_window_us;
        bool immediate = (s_urgent && pending > 0) || s_kick;

        if (immediate || (ready_time && (batch_due || hb_due))) {
            s_window_busy = true;
            s_urgent = false;
            s_kick = false;
            bool ok = do_window();
            if (!ok) {
                if (s_last_state == 0 && s_backoff_s < 120) s_backoff_s = 120;
                s_retry_at_s = esp_rtc_get_time_us() / 1000000 + s_backoff_s;
                s_next_window_us = esp_timer_get_time() + (int64_t)s_backoff_s * 1000000;
                s_backoff_s *= 2;
                if (s_backoff_s > BOARD_NET_HEARTBEAT_S) {
                    s_backoff_s = BOARD_NET_HEARTBEAT_S;
                }
            } else {
                s_retry_at_s = 0;
                s_next_window_us = esp_timer_get_time() + (int64_t)BOARD_NET_COOLDOWN_MS * 1000;
            }
            q_save();
            s_window_busy = false;
            continue;
        }

        /* 睡到下一个决策点：合并窗口截止 / 心跳到期 / 退避结束 / 被新事件唤醒 */
        uint32_t wait_ms = 1000;
        if (pending > 0 && s_pending_since_us > 0) {
            int64_t left_ms = (s_pending_since_us + (int64_t)BOARD_NET_BATCH_S * 1000000 - now) / 1000;
            if (left_ms > 0 && left_ms < (int64_t)wait_ms) {
                wait_ms = (uint32_t)left_ms;
            }
        }
        if (ready_time == false) {
            int64_t left_ms = (s_next_window_us - now) / 1000;
            if (left_ms > 0 && left_ms < (int64_t)wait_ms) {
                wait_ms = (uint32_t)left_ms;
            }
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
    }
}

/* ---------------- 对外接口 ---------------- */

esp_err_t mqtt_report_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_mqtt_eg = xEventGroupCreate();
    if (s_lock == NULL || s_mqtt_eg == NULL) {
        return ESP_ERR_NO_MEM;
    }

    /* event_store 是独立的 NVS 分区（896 KB），队列写这里不挤主 nvs */
    esp_err_t err = nvs_flash_init_partition(EVT_NVS_PART);
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "event_store 分区需要擦除重建");
        nvs_flash_erase_partition(EVT_NVS_PART);
        err = nvs_flash_init_partition(EVT_NVS_PART);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "event_store 分区初始化失败: %s", esp_err_to_name(err));
    }
    q_load();
    if (s_retry_at_s) {
        uint32_t now = esp_rtc_get_time_us() / 1000000;
        if (s_retry_at_s > now) {
            s_next_window_us = esp_timer_get_time() + (s_retry_at_s - now) * 1000000LL;
        }
    }
    if (s_q.count > 0) {
        s_pending_since_us = esp_timer_get_time();   /* 断电容积：开机立刻算窗口起点 */
    }

    s_dev = app_cfg_equipment();
    if (s_dev == NULL || s_dev[0] == 0) {
        s_dev = "0";
    }
    derive_password();

    snprintf(s_topic_evt, sizeof(s_topic_evt), "chair/%s/%s/evt", BOARD_MQTT_ORG, s_dev);
    snprintf(s_topic_hb, sizeof(s_topic_hb), "chair/%s/%s/hb", BOARD_MQTT_ORG, s_dev);
    snprintf(s_topic_state, sizeof(s_topic_state), "chair/%s/%s/state", BOARD_MQTT_ORG, s_dev);
    snprintf(s_topic_cmd, sizeof(s_topic_cmd), "chair/%s/%s/cmd", BOARD_MQTT_ORG, s_dev);
    snprintf(s_topic_ack, sizeof(s_topic_ack), "chair/%s/%s/ack", BOARD_MQTT_ORG, s_dev);

    if (esp_reset_reason() != ESP_RST_DEEPSLEEP) s_last_hb_s = esp_rtc_get_time_us() / 1000000;
    s_net_state = 0;
    s_ready = (strstr(BOARD_MQTT_URI, "BROKER_HOST") == NULL);
    if (!s_ready) {
        ESP_LOGW(TAG, "BOARD_MQTT_URI 还是占位符（BROKER_HOST）：事件先只在本地排队，"
                      "填好 broker 地址重新编译就自动开始上报");
    }

    if (xTaskCreate(mqtt_task, "mqtt_rep", 6144, NULL, 3, &s_task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "MQTT 上报就绪：%s，org=%s，dev=%s，待发 %lu 条",
             BOARD_MQTT_URI, BOARD_MQTT_ORG, s_dev, (unsigned long)q_count());

    /* 上电事件：让后台知道设备起来了（离线排队，随下一个窗口发出） */
    if (esp_reset_reason() != ESP_RST_DEEPSLEEP) mqtt_report_event(MQTT_EVT_POWER_ON, 0);
    return ESP_OK;
}

void mqtt_report_event(mqtt_evt_t evt, uint32_t dur)
{
    if (evt >= MQTT_EVT_COUNT) {
        return;
    }
    evt_rec_t r = {0};
    r.ts = time_sync_now_ts();
    r.seq = s_q.seq_next++;
    r.dur = (dur > 0xFFFF) ? 0xFFFF : (uint16_t)dur;
    r.evt = (uint8_t)evt;
    r.state = s_last_state;
    r.alarm_type = s_last_alarm_type;
    r.level = s_last_level;
    r.time_sync = time_sync_is_synced() ? 1 : 0;
    r.up = (uint32_t)(esp_timer_get_time() / 1000000);
    q_push(&r);

    /* 坐起和报警事件立刻开窗，普通事件继续合并。 */
    switch (evt) {
    case MQTT_EVT_SIT_DOWN:
    case MQTT_EVT_STAND_UP:
    case MQTT_EVT_LEAVE_ALARM:
    case MQTT_EVT_SEDENTARY_ALARM:
    case MQTT_EVT_ALARM_ESCALATE:
    case MQTT_EVT_ALARM_CONFIRM:
        s_urgent = true;
        break;
    default:
        break;
    }
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
    ESP_LOGI(TAG, "事件入队：%s（seq=%lu，dur=%lu，待发 %lu）", mqtt_report_evt_name(evt),
             (unsigned long)r.seq, (unsigned long)dur, (unsigned long)q_count());
}

/* app_main 每 200ms 喂一次当前状态：快照/心跳/事件里都要带 */
void mqtt_report_set_state(uint8_t state, uint8_t alarm_type, uint8_t level)
{
    /* 只有真的变了才认为快照脏；200ms 无脑喂同一个状态不该触发重发 */
    if (state != s_last_state || alarm_type != s_last_alarm_type || level != s_last_level) {
        s_snap_dirty = true;
    }
    s_last_state = state;
    s_last_alarm_type = alarm_type;
    s_last_level = level;
}

void mqtt_report_prewarm(void)
{
    if (!s_ready) {
        return;
    }
    if (s_prewarm_hold_us > 0) {
        return;   /* 已经在预热了，别反复请求 */
    }
    s_prewarm_hold_us = 1;
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);
    }
}

void mqtt_report_kick(void)
{
    if (!s_ready) {
        ESP_LOGW(TAG, "还没配 broker（BOARD_MQTT_URI），开不了窗口");
        return;
    }
    s_kick = true;
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
    ESP_LOGI(TAG, "手动触发上报窗口（待发 %lu 条）", (unsigned long)q_count());
}

uint32_t mqtt_report_pending(void)
{
    return q_count();
}

uint8_t mqtt_report_net_state(void)
{
    return s_net_state;
}

uint32_t mqtt_report_last_ok_ts(void)
{
    return s_last_ok_ts;
}
