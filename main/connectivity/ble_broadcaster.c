/**
 * ble_broadcaster.c - NimBLE 传统广播（Manufacturer Data 0xFFFF + 15 字节自定义数据）
 */
#include "ble_broadcaster.h"

#include <string.h>

#include "board_config.h"
#include "esp_bt.h"
#include "esp_log.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "ble_config.h"
#include "app_config.h"

static const char *TAG = "ble";

static bool s_synced;
static uint8_t s_own_addr_type;
static ble_adv_state_t s_state;      /* 最新状态（同步前也可先缓存） */
static bool s_has_state;
static uint8_t s_adv_data[17];       /* 厂商 ID(2) + 15 字节 */
static bool s_adv_running;
static volatile bool s_connected;
static bool s_started;
static void (*s_sync_hook)(void);
static void (*s_gap_hook)(struct ble_gap_event *event);

static void build_payload(void)
{
    s_adv_data[0] = 0xFF;   /* 厂商 ID 0xFFFF（小端，SIG 测试保留值） */
    s_adv_data[1] = 0xFF;
    s_adv_data[2] = 0x01;   /* 协议版本 */
    s_adv_data[3] = 0x01;   /* 设备类型：智能起坐报警器 */
    s_adv_data[4] = s_state.state;
    s_adv_data[5] = s_state.alarm_type;
    s_adv_data[6] = s_state.alarm_level;
    s_adv_data[7] = s_state.battery;
    s_adv_data[8] = s_state.bound;
    s_adv_data[9] = s_state.fw_ver;
    memcpy(&s_adv_data[10], s_state.equip_bcd, 5);
    s_adv_data[15] = (uint8_t)(s_state.seq & 0xFF);
    s_adv_data[16] = (uint8_t)(s_state.seq >> 8);
}

static void start_adv(void);

static int gap_event_cb(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    /* BUG-06：连接期间广播必然停（MAX_CONNECTIONS=1），断开后必须自动恢复，
     * 否则设备要等下一次坐起事件才重新出现在手机扫描列表里。 */
    if (event != NULL) {
        if (event->type == BLE_GAP_EVENT_CONNECT && event->connect.status == 0) {
            s_connected = true;
            s_adv_running = false;
        } else if (event->type == BLE_GAP_EVENT_DISCONNECT) {
            s_connected = false;
            if (s_synced && !s_adv_running) {
                start_adv();
            }
        }
    }
    if (s_gap_hook) {
        s_gap_hook(event);
    }
    return 0;
}

static void start_adv(void)
{
    if (!s_synced) {
        return;
    }
    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.mfg_data = s_adv_data;
    fields.mfg_data_len = sizeof(s_adv_data);

    /* 带上 GATT 配置服务 UUID，手机扫描时能直接看到设备支持配置通道 */
    static const ble_uuid16_t cfg_svc_uuid = BLE_UUID16_INIT(0xFF00);
    fields.uuids16 = &cfg_svc_uuid;
    fields.num_uuids16 = 1;
    fields.uuids16_is_complete = 1;

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGW(TAG, "设置广播数据失败: rc=%d，重试一次", rc);
        vTaskDelay(pdMS_TO_TICKS(20));
        rc = ble_gap_adv_set_fields(&fields);
        if (rc != 0) {
            ESP_LOGE(TAG, "广播数据设置仍失败: rc=%d（广播可能不完整）", rc);
            return;
        }
    }

    /* 扫描响应里放设备名 */
    char name[sizeof(BOARD_BLE_NAME_PREFIX) + 15];
    snprintf(name, sizeof(name), "%s%s", BOARD_BLE_NAME_PREFIX, app_cfg_equipment());
    struct ble_hs_adv_fields rsp;
    memset(&rsp, 0, sizeof(rsp));
    rsp.name = (const uint8_t *)name;
    rsp.name_len = strlen(name);
    rsp.name_is_complete = 1;
    ble_gap_adv_rsp_set_fields(&rsp);

    struct ble_gap_adv_params params;
    memset(&params, 0, sizeof(params));
    params.conn_mode = BLE_GAP_CONN_MODE_UND;   /* 可连接：手机通过 GATT 配置 */
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    params.itvl_min = BLE_GAP_ADV_ITVL_MS(BOARD_BLE_ADV_INTERVAL_MS);
    params.itvl_max = BLE_GAP_ADV_ITVL_MS(BOARD_BLE_ADV_INTERVAL_MS);

    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &params, gap_event_cb, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "启动广播失败: rc=%d", rc);
        return;
    }
    s_adv_running = true;
    ESP_LOGI(TAG, "BLE 广播已启动: %s 间隔=%dms 状态=%u 电量=%u",
             name, BOARD_BLE_ADV_INTERVAL_MS, s_state.state, s_state.battery);
}

static void on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGW(TAG, "获取 BLE 地址失败: rc=%d", rc);
        return;
    }
    rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGW(TAG, "推断 BLE 地址类型失败: rc=%d", rc);
        return;
    }
    s_synced = true;
    if (s_sync_hook) {
        s_sync_hook();   /* 注册 GATT 服务 */
    }
    if (s_has_state) {
        start_adv();
    }
}

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "NimBLE 复位: reason=%d", reason);
    s_synced = false;
    s_adv_running = false;
}

static void host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t ble_broadcaster_init(void)
{
    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NimBLE 初始化失败: %s", esp_err_to_name(err));
        return err;
    }
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;

    /* 发射功率 -12 dBm */
    esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_ADV, ESP_PWR_LVL_N12);

    s_started = true;
    nimble_port_freertos_init(host_task);
    ESP_LOGI(TAG, "BLE 初始化完成（广播模式，厂商 ID 0xFFFF）");
    return ESP_OK;
}

void ble_broadcaster_update(const ble_adv_state_t *st)
{
    if (!st) {
        return;
    }
    s_state = *st;
    s_has_state = true;
    build_payload();
    if (!s_synced) {
        return;
    }
    /* BUG-06：连接状态变化时不能先停再开（连接态下发广播会失败并留下"无广播"状态），
     * 只更新缓存，断开事件里再恢复广播。 */
    if (s_connected) {
        return;
    }
    if (s_adv_running) {
        ble_gap_adv_stop();
        s_adv_running = false;
    }
    start_adv();
}

bool ble_broadcaster_close_idle(void)
{
    if (!s_started) return true;
    if (s_connected || ble_config_scan_busy() || !s_synced) return false;
    if (ble_gap_adv_active() && ble_gap_adv_stop() != 0) return false;
    if (s_connected) return false;
    if (nimble_port_stop() != 0) return false;
    s_synced = false;
    s_adv_running = false;
    s_started = false;
    ESP_ERROR_CHECK(nimble_port_deinit());
    ESP_LOGI(TAG, "配网窗口结束，蓝牙已关闭");
    return true;
}

bool ble_broadcaster_ready(void)
{
    return s_synced && s_adv_running;
}

void ble_broadcaster_set_sync_hook(void (*fn)(void))
{
    s_sync_hook = fn;
}

void ble_broadcaster_set_gap_hook(void (*fn)(struct ble_gap_event *event))
{
    s_gap_hook = fn;
}
