/**
 * wifi_manager.h - Wi-Fi STA 连接管理（骨架）
 *
 * 台架阶段：直接使用 board_config.h 里的 SSID/密码连接；掉线按固定次数重连。
 * 生产阶段：改为配网（SmartConfig / SoftAP / BLE）+ NVS 加密保存，不要编进固件。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/* 启动 STA 连接（非阻塞）。凭据还是占位符时返回 ESP_ERR_INVALID_STATE，不影响其他功能 */
esp_err_t wifi_manager_start(void);


/* 是否已连接且拿到 IP */
bool wifi_manager_is_connected(void);

/* 当前 AP 的 RSSI（dBm）；未连接返回 -127 */
int wifi_manager_get_rssi(void);

/* 阻塞等待连接成功（毫秒）；返回 true=已连接 */
bool wifi_manager_wait_connected(uint32_t timeout_ms);

/* ---- 按需 Wi-Fi（MQTT 上报方案） ----
 * set_on(true)  ：驱动只初始化一次，之后每次只是 esp_wifi_start()
 * set_on(false) ：断开 + esp_wifi_stop()，射频下电；再次 on 不会重复 init
 * 注意：off 之后 is_connected() 立即为假，事件位已清 */
esp_err_t wifi_manager_set_on(bool on);
bool wifi_manager_is_on(void);

/* ---- 网络租约（多使用者共享按需 Wi-Fi，BUG-22） ----
 * MQTT 上报窗口、OTA 升级各自要用网：谁用谁 acquire，用完 release。
 * 引用计数归零才真正 esp_wifi_stop()，所以两家的窗口不会互相把网掐断。
 * acquire 成功只代表射频已开，还要自己等 IP（wifi_manager_wait_connected）。
 * 成对使用，失败路径也要 release，否则射频一直开着耗电。 */
esp_err_t wifi_manager_acquire(void);
/* 仅续持已连上的窗口，不启动射频。成功后调用者也须归还租约。 */
bool      wifi_manager_retain_connected(void);

/* 在离座或报警后最多保留 20 秒已建立的连接，供刷卡复用。 */
void      wifi_manager_set_card_grace(bool enabled);
void      wifi_manager_release(void);
int       wifi_manager_lease_count(void);

/* 网络是否正被某个 TLS 使用者占用（租约计数 > 0）。
 * C3 的堆开不下两条 mbedTLS 会话（会 -0x7F00 ALLOC_FAILED），
 * 所以"发 HTTP"这类附属动作必须先看这个，别在别人的窗口里插队（BUG-23）。 */
bool      wifi_manager_net_busy(void);

/* 扫一遍 2.4 GHz（阻塞 1.5~4 s）。radio 原本关着就扫完自己关掉。
 * 返回找到的条数（>=0），-1 表示扫描失败。 */
typedef struct {
    char    ssid[33];
    int8_t  rssi;
    uint8_t authmode;    /* WIFI_AUTH_OPEN = 开放 */
} wifi_ap_t;

int wifi_manager_scan(wifi_ap_t *out, int max);

/* 周期性检查：掉线后无限重连（每 5 秒一次），由主循环调用 */
void wifi_manager_poll(void);

/* 停止 Wi-Fi（低功耗阶段用） */
void wifi_manager_stop(void);

