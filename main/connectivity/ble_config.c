/**
 * ble_config.c - BLE GATT 配置通道实现（NimBLE）
 */
#include "ble_config.h"

#include <string.h>

#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "host/ble_uuid.h"
#include "host/util/util.h"
#include "services/gatt/ble_svc_gatt.h"

#include "app_config.h"
#include "wifi_manager.h"
#include "esp_wifi.h"
#include "board_config.h"
#include "mqtt_report.h"
#include "buzzer.h"
#include "nfc_identity.h"
#include "ble_broadcaster.h"

static const char *TAG = "blecfg";

#define BLE_CFG_SVC_UUID   0xFF00
#define BLE_CFG_WRITE_UUID 0xFF01
#define BLE_CFG_READ_UUID  0xFF02

static bool s_enabled;
/* 免鉴权：按需求文档 v1.7，BLE 是固件给微信小程序用的内部通道，
 * 护工不接触命令、也没有账号/PIN；小程序点按钮直接下发命令。
 * s_authed 保留只是兼容旧的 'P' 命令，实际不再拦截其它命令。 */
static bool s_authed;
static ble_config_enroll_fn s_enroll_fn;
static ble_config_status_fn s_status_fn;

void ble_config_set_status_handler(ble_config_status_fn fn)
{
    s_status_fn = fn;
}
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint8_t s_rx[128];            /* 收到的命令 */

static uint8_t s_ack[160];           /* 最近一次命令的应答（0xFF01 可读；Wi-Fi 扫描条目带中文 SSID 会超 64） */
static uint16_t s_ack_len;
static uint8_t s_read_val[12];       /* 当前阈值（0xFF02 可读） */
static int s_pin_fail;               /* 本次连接 PIN 失败次数（BUG-08） */
static int64_t s_pin_lock_until_us;  /* 锁定截止时间 */

static void read_val_refresh(void)
{
    const app_config_t *c = app_cfg();
    s_read_val[0] = (uint8_t)(c->sit_stable_ms & 0xFF);
    s_read_val[1] = (uint8_t)(c->sit_stable_ms >> 8);
    s_read_val[2] = (uint8_t)(c->leave_stable_ms & 0xFF);
    s_read_val[3] = (uint8_t)(c->leave_stable_ms >> 8);
    s_read_val[4] = (uint8_t)(c->leave_alarm_s & 0xFF);
    s_read_val[5] = (uint8_t)(c->leave_alarm_s >> 8);
    s_read_val[6] = (uint8_t)(c->escalate_s & 0xFF);
    s_read_val[7] = (uint8_t)(c->escalate_s >> 8);
    s_read_val[8] = (uint8_t)(c->sedentary_min & 0xFF);
    s_read_val[9] = (uint8_t)(c->sedentary_min >> 8);
    s_read_val[10] = (uint8_t)(c->heartbeat_s & 0xFF);
    s_read_val[11] = (uint8_t)(c->heartbeat_s >> 8);
}

void ble_config_set_enroll_handler(ble_config_enroll_fn fn) { s_enroll_fn = fn; }

#define BLE_SCAN_MAX 20
static wifi_ap_t s_scan_ap[BLE_SCAN_MAX];
static uint8_t   s_scan_cnt;
static volatile bool s_scan_done;    /* 扫描已完成，结果等手机重连后用 L 取 */
static volatile bool s_scan_busy;
static void scan_task(void *arg);

/* 截断到不超过 max 字节，且不切断 UTF-8 字符（中文 SSID 不会被砍成半个字） */
static size_t utf8_prefix(const char *s, size_t max)
{
    size_t n = strlen(s);
    if (n <= max) {
        return n;
    }
    size_t k = max;
    while (k > 0 && ((uint8_t)s[k] & 0xC0) == 0x80) {
        k--;
    }
    return k;
}

static void ack(const char *msg)
{
    size_t n = strlen(msg);
    if (n > sizeof(s_ack)) {
        n = sizeof(s_ack);
    }
    memcpy(s_ack, msg, n);
    s_ack_len = (uint16_t)n;
    /* 状态查询（Q）由小程序每 2~3 秒轮询一次，回 OK:ST,... 不刷 INFO；
     * 其它配置命令的应答仍然打 INFO，方便现场排查。 */
    if (strncmp(msg, "OK:ST,", 6) == 0) {
        ESP_LOGD(TAG, "状态查询应答: %s", msg);
    } else {
        ESP_LOGI(TAG, "配置通道应答: %s", msg);
    }
}

static void reboot_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

/* 后台扫描任务：BLE 连着的时候 C3 的射频被切碎，Wi-Fi 扫描实测连扫 3 轮都是 0 台。
 * 所以这里干脆先断开 BLE，让射频完全归 Wi-Fi；扫完广播会自动重启，
 * 手机重连后再发一次 L 把结果取走（s_scan_done 保证不会重复扫）。 */
static void scan_task(void *arg)
{
    (void)arg;

    vTaskDelay(pdMS_TO_TICKS(250));          /* 先让 OK:SCAN 回执发出去 */
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGI(TAG, "扫描前断开 BLE，把射频让给 Wi-Fi");
        ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        vTaskDelay(pdMS_TO_TICKS(450));      /* 等连接真正断开、广播重启 */
    }

    int cnt = wifi_manager_scan(s_scan_ap, BLE_SCAN_MAX);
    if (cnt < 0) {
        ESP_LOGW(TAG, "独占射频扫描失败：%d", cnt);
        cnt = 0;
    }
    s_scan_cnt = (uint8_t)cnt;
    ESP_LOGI(TAG, "独占射频扫描完成：%d 台（等手机重连来取）", cnt);
    s_scan_done = true;
    s_scan_busy = false;
    vTaskDelete(NULL);
}

static int handle_write(const uint8_t *data, uint16_t len)
{
    if (len < 1) {
        ack("ERR:EMPTY");
        return 0;
    }
    uint8_t op = data[0];
    const uint8_t *p = data + 1;
    uint16_t n = len - 1;

    if (op == 'P') {
        /* 免鉴权：不再校验 PIN，P 命令一律回 OK（兼容旧小程序） */
        s_authed = true;
        s_pin_fail = 0;
        ack("OK:AUTH");
        return 0;
    }

    if (false) {   /* 免鉴权：不再拦截，保留结构方便以后加开关 */
        ack("ERR:AUTH");
        return 0;
    }

    switch (op) {
    case 'W': {
        if (n == 0 || n > 32) { ack("ERR:LEN"); break; }
        char ssid[33] = {0};
        memcpy(ssid, p, n);
        if (app_config_set_wifi(ssid, app_cfg_wifi_pass()) != ESP_OK) { ack("ERR:PARAM"); break; }
        app_config_save();
        ack("OK:SSID");
        break;
    }
    case 'K': {
        char pass[65] = {0};
        if (n > 64) { ack("ERR:LEN"); break; }
        memcpy(pass, p, n);
        if (app_config_set_wifi(app_cfg_wifi_ssid(), pass) != ESP_OK) { ack("ERR:PARAM"); break; }
        app_config_save();
        ack("OK:PASS");
        break;
    }
    case 'E': {
        char eq[16] = {0};
        if (n == 0 || n > 15) { ack("ERR:LEN"); break; }
        memcpy(eq, p, n);
        if (app_config_set_equipment(eq) != ESP_OK) { ack("ERR:PARAM"); break; }
        app_config_save();
        ack("OK:EQ");
        break;
    }
    case 'T': {
        /* 阈值只允许后台下发（MQTT set_thr），护工端没有修改权限。
         * 这里保留命令解析，但一律拒绝，避免网页/小程序绕过权限模型。 */
        if (n < 12) { ack("ERR:LEN"); break; }
        ESP_LOGW(TAG, "拒绝改阈值：护工端无权限，请后台下发 set_thr");
        ack("ERR:PERM");
        break;
    }
    case 'Q': {
        /* 实时状态查询（小程序轮询用）：返回一行状态，避免等广播 */
        const char *st = s_status_fn ? s_status_fn() : NULL;
        ack(st ? st : "ERR:NOFN");
        break;
    }
    case 'L': {
        /* 附近 Wi-Fi 扫描（网页配网用）：L 触发一次扫描并返回条数，L<序号> 逐条取。
         * 设备自己扫 2.4 GHz，网页只需选名字 + 输密码，不用手打 SSID。 */
        if (n == 0) {
            /* 扫描要独占射频，期间 BLE 会断开：这里先回 OK:SCAN，
             * 手机重连后再发一次 L 取结果（s_scan_done 分支）。 */
            if (s_scan_busy) { ack("ERR:BUSY"); break; }
            if (s_scan_done) {
                s_scan_done = false;
                char msg[20];
                snprintf(msg, sizeof(msg), "OK:LS,%u", (unsigned)s_scan_cnt);
                ack(msg);
                break;
            }
            s_scan_busy = true;
            ack("OK:SCAN");
            if (xTaskCreate(scan_task, "cfg_scan", 5120, NULL, 4, NULL) != pdPASS) {
                s_scan_busy = false;
                ack("ERR:SCAN");
            }
        } else {
            int idx = 0;
            if (n > 2) { ack("ERR:LEN"); break; }
            for (uint16_t i = 0; i < n; i++) {
                if (p[i] < '0' || p[i] > '9') { idx = -1; break; }
                idx = idx * 10 + (p[i] - '0');
            }
            if (idx < 0 || idx >= (int)s_scan_cnt) { ack("ERR:RANGE"); break; }
            const wifi_ap_t *a = &s_scan_ap[idx];
            char name[42];
            size_t keep = utf8_prefix(a->ssid, sizeof(name) - 1);
            memcpy(name, a->ssid, keep);
            name[keep] = '\0';
            char msg[96];
            snprintf(msg, sizeof(msg), "OK:AP,%d,%d,%d,%s", idx, a->rssi,
                     (a->authmode == WIFI_AUTH_OPEN) ? 0 : 1, name);
            ack(msg);
        }
        break;
    }
    case 'M': {
        /* 立刻开一次上报窗口（不等 45 s 合并）：现场验 MQTT 通不通用。
         * MQTT 没启用时回 ERR:OFF，避免误以为发走了。 */
#if BOARD_ENABLE_MQTT_USER_REPORT
        mqtt_report_kick();
        ack("OK:MQ");
#else
        ack("ERR:OFF");
#endif
        break;
    }    case 'B': {
        /* 试鸣：B（默认 300ms）或 B<毫秒数>（50..3000，最多 4 位数字）。
         * 现场验线/验响用；试鸣结束若还在报警，节奏会自己接回来。 */
        uint16_t ms = BOARD_BUZZER_TEST_MS;
        if (n > 0) {
            if (n > 4) { ack("ERR:LEN"); break; }
            uint32_t v = 0;
            bool ok = true;
            for (int i = 0; i < (int)n; i++) {
                if (p[i] < '0' || p[i] > '9') { ok = false; break; }
                v = v * 10u + (uint32_t)(p[i] - '0');
            }
            if (!ok) { ack("ERR:PARAM"); break; }
            if (v < 50 || v > 3000) { ack("ERR:RANGE"); break; }
            ms = (uint16_t)v;
        }
        buzzer_test(ms);
        ack("OK:BUZ");
        break;
    }

    case 'S':
        app_config_save();
        ack("OK:SAVE");
        break;
    case 'R':
        app_config_save();
        ack("OK:REBOOT");
        xTaskCreate(reboot_task, "cfg_reboot", 2048, NULL, 3, NULL);
        break;
    case 'C':
        nfc_id_unbind();
        nfc_id_clear_all();
        ack("OK:CLEAR");
        break;
    default:
        ack("ERR:CMD");
        break;
    }
    return 0;
}

static int access_cb(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;

    /* NimBLE 一个 characteristic 只能挂一个 access_cb：
     * READ 和 WRITE 都进这里，必须按 ctxt->op 分派，
     * 否则读 0xFF01 会误进写分支（PKTLEN==0 -> ERR:EMPTY），手机永远读不到应答。 */
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        if (ctxt->chr != NULL && ctxt->chr->uuid != NULL &&
            ctxt->chr->uuid->type == BLE_UUID_TYPE_16 &&
            BLE_UUID16(ctxt->chr->uuid)->value == BLE_CFG_WRITE_UUID) {
            int rc = os_mbuf_append(ctxt->om, s_ack, s_ack_len);
            return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        read_val_refresh();
        int rc = os_mbuf_append(ctxt->om, s_read_val, sizeof(s_read_val));
        return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }

    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
        if (len == 0) {
            ack("ERR:EMPTY");
            return 0;
        }
        if (len > sizeof(s_rx)) {
            ack("ERR:LONGPKT");
            return 0;
        }
        if (os_mbuf_copydata(ctxt->om, 0, len, s_rx) != 0) {
            ack("ERR:COPY");
            return 0;
        }
        (void)len;
        return handle_write(s_rx, len);
    }

    return BLE_ATT_ERR_UNLIKELY;
}

static const struct ble_gatt_svc_def s_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(BLE_CFG_SVC_UUID),
        .characteristics = (struct ble_gatt_chr_def[]){
            {
                .uuid = BLE_UUID16_DECLARE(BLE_CFG_WRITE_UUID),
                .access_cb = access_cb,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = BLE_UUID16_DECLARE(BLE_CFG_READ_UUID),
                .access_cb = access_cb,
                .flags = BLE_GATT_CHR_F_READ,
            },
            { 0 },
        },
    },
    { 0 },
};

static void ble_config_on_sync(void)
{
    read_val_refresh();
    ble_svc_gatt_init();
    ble_gatts_count_cfg(s_svcs);
    int rc = ble_gatts_add_svcs(s_svcs);
    if (rc != 0) {
        ESP_LOGW(TAG, "注册 GATT 服务失败: rc=%d", rc);
        return;
    }
    ESP_LOGI(TAG, "BLE 配置通道已注册: 服务 0x%04X（写 0x%04X / 读 0x%04X）",
             BLE_CFG_SVC_UUID, BLE_CFG_WRITE_UUID, BLE_CFG_READ_UUID);

    /* 服务是在 host 同步后才注册的，必须显式启动 GATT server，
     * 否则属性表未生效（客户端连上后看不到任何服务）。 */
    int srt = ble_gatts_start();
    if (srt != 0) {
        ESP_LOGE(TAG, "ble_gatts_start 失败: %d", srt);
    } else {
        ESP_LOGI(TAG, "GATT server 已启动（0xFF00 对外可见）");
    }
}

void ble_config_on_gap_event(struct ble_gap_event *event)
{
    if (!s_enabled || !event) {
        return;
    }
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
            s_authed = false;   /* 每次连接都要重新 PIN 鉴权 */
            s_pin_fail = 0;
            s_pin_lock_until_us = 0;
            ESP_LOGI(TAG, "手机已连接（conn=%d），等待 PIN 鉴权", s_conn_handle);
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "手机已断开（reason=%d）", event->disconnect.reason);
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_authed = false;
        break;
    default:
        break;
    }
}

esp_err_t ble_config_init(void)
{
    s_enabled = true;
    ack("OK");
    ble_broadcaster_set_sync_hook(ble_config_on_sync);
    ble_broadcaster_set_gap_hook(ble_config_on_gap_event);
    ESP_LOGI(TAG, "BLE 配置通道初始化（等待广播同步后注册服务）");
    return ESP_OK;
}
