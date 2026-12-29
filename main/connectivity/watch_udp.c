/**
 * watch_udp.c - 报警时向同一 Wi-Fi 下的手表广播 UDP 包
 *
 * 报文（单行文本，端口 32100）：
 *   CA1,<设备编号>,<事件>,<报警类型>,<级别>,<事件序号>,<离座阈值秒>,<久坐阈值分>\n
 * 事件：1 = 报警状态，2 = 升级，3 = 解除
 * 刷卡确认沿用事件 3，末尾附加 CARD，旧手表仍能解除报警。
 *
 * Wi-Fi 是按需开关的（wifi_manager_acquire/release 引用计数），
 * 新报警、升级和解除可以开网。一次快速补发之后，重复包复用已连上的窗口。
 */
#include "watch_udp.h"

#include <errno.h>
#include <stdio.h>
#include <stdatomic.h>
#include <string.h>

#include "app_config.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/etharp.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "wifi_manager.h"

static const char *TAG = "watch_udp";

#define WATCH_UDP_PORT          32100
#define WATCH_UDP_MAGIC         "CA1"
#define WATCH_UDP_QUEUE_LEN     8
#define WATCH_UDP_BURST         3      /* 全局广播发几包 */
#define WATCH_UDP_BURST_DIRECT  2      /* 定向广播补几包 */
#define WATCH_UDP_BURST_GAP_MS  60
#define WATCH_UDP_WIFI_WAIT_MS  6000
#define WATCH_UDP_RESEND_S      5      /* 报警未解除时的重发间隔 */
#define WATCH_UDP_TASK_STACK    4096
#define WATCH_UDP_TASK_PRIO     3
#define WATCH_PEER_NVS_NS       "appcfg"
#define WATCH_PEER_NVS_KEY      "watch_peer"
/* 上电复位后 NVS 里还没有学到的地址时，先用这个默认手表地址单播兜底。 */
#ifndef WATCH_DEFAULT_PEER
#define WATCH_DEFAULT_PEER      0xC0A800DDu   /* 192.168.0.221 */
#endif
/* 已知手表的 Wi-Fi MAC（与 USB 序列号一致，可在 PC 的 arp -a 里核对）。
   跨 AP 时广播 ARP 请求经常到不了手表，导致单播 sendto 等 ARP 超时失败；
   给默认手表地址装静态 ARP，摆脱对广播 ARP 的依赖。 */
#ifndef WATCH_STATIC_MAC
#define WATCH_STATIC_MAC         { 0xb8, 0x1f, 0x3f, 0xd8, 0x2e, 0x24 }
#endif

#define WATCH_EVT_ALARM  1
#define WATCH_EVT_UPGRADE 2
#define WATCH_EVT_CLEAR  3
#define WATCH_EVT_CARD   4

typedef struct {
    uint8_t event;
    uint8_t type;
    uint8_t level;
    uint32_t seq;
} watch_evt_t;

static QueueHandle_t s_q;
static TaskHandle_t s_task;
/* The seat task owns the event sequence. The sender works from queued snapshots. */
static watch_evt_t s_latest;
static atomic_bool s_active;

static bool is_alarm_event(uint8_t event)
{
    return event == WATCH_EVT_ALARM || event == WATCH_EVT_UPGRADE;
}

static void udp_burst(int fd, const char *payload, int len)
{
    if (fd < 0) {
        ESP_LOGW(TAG, "socket 失败");
        return;
    }
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(WATCH_UDP_PORT);
    dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);

    for (int i = 0; i < WATCH_UDP_BURST; ++i) {
        sendto(fd, payload, len, 0, (struct sockaddr *)&dst, sizeof(dst));
        vTaskDelay(pdMS_TO_TICKS(WATCH_UDP_BURST_GAP_MS));
    }

    /* 有些路由器不转发 255.255.255.255，再按本网段定向广播补两包 */
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip;
    if (netif != NULL && esp_netif_get_ip_info(netif, &ip) == ESP_OK && ip.ip.addr != 0) {
        dst.sin_addr.s_addr = ip.ip.addr | ~ip.netmask.addr;
        for (int i = 0; i < WATCH_UDP_BURST_DIRECT; ++i) {
            sendto(fd, payload, len, 0, (struct sockaddr *)&dst, sizeof(dst));
            vTaskDelay(pdMS_TO_TICKS(WATCH_UDP_BURST_GAP_MS));
        }
        /* DHCP 有时给 /24 掩码，而手表按 /23 收包会丢掉 x.x.0.255；再补 /23 定向广播。 */
        if (ip.netmask.addr != htonl(0xFFFFFE00u)) {
            dst.sin_addr.s_addr = (ip.ip.addr & htonl(0xFFFFFE00u)) | htonl(0x000001FFu);
            for (int i = 0; i < WATCH_UDP_BURST_DIRECT; ++i) {
                sendto(fd, payload, len, 0, (struct sockaddr *)&dst, sizeof(dst));
                vTaskDelay(pdMS_TO_TICKS(WATCH_UDP_BURST_GAP_MS));
            }
        }
    }
}

/* 主动呼叫独立于座椅报警。只接受匹配本次编号和随机序号的回执。 */
static atomic_bool s_call_active;
static TaskHandle_t s_call_task;
/* 只由呼叫任务更新，深睡唤醒后仍可向上次确认的手表补发。 */
static RTC_DATA_ATTR uint32_t s_call_peer;

static bool local_peer(uint32_t peer, uint32_t addr, uint32_t mask)
{
    return addr && mask && peer != addr && (peer & mask) == (addr & mask) &&
           (peer & ~mask) != 0 && (peer & ~mask) != ~mask;
}

static uint32_t peer_load(void)
{
    nvs_handle_t h;
    uint32_t v = 0;
    if (nvs_open(WATCH_PEER_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u32(h, WATCH_PEER_NVS_KEY, &v) != ESP_OK) v = 0;
        nvs_close(h);
    }
    return v;
}

static void peer_save(uint32_t peer)
{
    nvs_handle_t h;
    if (nvs_open(WATCH_PEER_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u32(h, WATCH_PEER_NVS_KEY, peer);
        nvs_commit(h);
        nvs_close(h);
    }
}

static bool call_window(uint32_t seq)
{
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (fd < 0) return false;
    char msg[80], expected[64], reply[80];
    int len = snprintf(msg, sizeof(msg), "CA1,%s,1,3,1,%lu,0,0\n", app_cfg_equipment(), (unsigned long)seq);
    int want = snprintf(expected, sizeof(expected), "CA1,%s,ACK,3,%lu", app_cfg_equipment(), (unsigned long)seq);
    struct timeval tv = { .tv_sec = 1 };
    esp_netif_ip_info_t ip = {0};
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta && esp_netif_get_ip_info(sta, &ip) != ESP_OK) {
        ESP_LOGW(TAG, "无法读取本机网段，跳过单播");
    }
#ifdef SW1_TEST_PEER
    if (!s_call_peer) s_call_peer = htonl(SW1_TEST_PEER);
#endif
    if (!s_call_peer) s_call_peer = peer_load();
    if (!s_call_peer) s_call_peer = htonl(WATCH_DEFAULT_PEER);
    struct sockaddr_in dst = { .sin_family = AF_INET, .sin_port = htons(WATCH_UDP_PORT) };
    dst.sin_addr.s_addr = s_call_peer;
    const bool unicast = local_peer(s_call_peer, ip.ip.addr, ip.netmask.addr);
    esp_ip4_addr_t peer = { .addr = s_call_peer };
    ESP_LOGI(TAG, "SW1 seq=%lu peer=" IPSTR " unicast=%d", (unsigned long)seq, IP2STR(&peer), unicast);
    if (unicast && s_call_peer == htonl(WATCH_DEFAULT_PEER)) {
        ip4_addr_t fixed_ip = { .addr = s_call_peer };
        struct eth_addr fixed_mac = { .addr = WATCH_STATIC_MAC };
        err_t arp_err = etharp_add_static_entry(&fixed_ip, &fixed_mac);
        ESP_LOGI(TAG, "SW1 静态ARP " IPSTR " err=%d", IP2STR(&peer), (int)arp_err);
    }
    bool confirmed = false;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0) {
        /* 手表震动期间禁用触摸，给人工确认留出时间。 */
        const int64_t deadline = esp_timer_get_time() + 8000000;
        int64_t next_send = 0;
        for (;;) {
            int64_t now = esp_timer_get_time();
            if (now >= deadline) break;
            /* 同一序号跨多个 DTIM 补发，保留原套接字接收确认。 */
            if (now >= next_send) {
                if (unicast && sendto(fd, msg, len, 0, (struct sockaddr *)&dst, sizeof(dst)) != len) {
                    ESP_LOGW(TAG, "SW1 单播发送失败 errno=%d", errno);
                }
                udp_burst(fd, msg, len);
                next_send = now + 1000000;
            }
            struct sockaddr_in src = {0};
            socklen_t slen = sizeof(src);
            int n = recvfrom(fd, reply, sizeof(reply), 0, (struct sockaddr *)&src, &slen);
            if (n == want && !memcmp(reply, expected, want)) {
                if (src.sin_family == AF_INET && local_peer(src.sin_addr.s_addr, ip.ip.addr, ip.netmask.addr)) {
                    if (s_call_peer != src.sin_addr.s_addr) {
                        s_call_peer = src.sin_addr.s_addr;
                        peer_save(s_call_peer);
                    }
                    peer.addr = s_call_peer;
                    ESP_LOGI(TAG, "SW1 ACK seq=%lu from " IPSTR, (unsigned long)seq, IP2STR(&peer));
                }
                confirmed = true;
                len = snprintf(msg, sizeof(msg), "CA1,%s,3,3,1,%lu,0,0\n", app_cfg_equipment(), (unsigned long)seq);
                udp_burst(fd, msg, len);
                break;
            }
        }
    }
    close(fd);
    return confirmed;
}

static void call_task(void *arg)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        uint32_t seq;
        do { seq = esp_random(); } while (!seq);
        while (s_call_active) {
            bool confirmed = false;
            if (wifi_manager_acquire() == ESP_OK) {
                if (wifi_manager_wait_connected(12000)) confirmed = call_window(seq);
                wifi_manager_release();
            }
            if (confirmed) {
                s_call_active = false;
                ESP_LOGI(TAG, "手表已确认主动呼叫");
            } else {
                ESP_LOGW(TAG, "主动呼叫尚未确认，稍后重发");
                /* 再次短按可提前重发，仍使用本次呼叫的序号。 */
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000));
            }
        }
    }
}

void watch_udp_call(void)
{
    if (!s_call_task) {
        ESP_LOGE(TAG, "呼叫任务不可用");
        return;
    }
    s_call_active = true;
    xTaskNotifyGive(s_call_task);
}

static bool send_event(const watch_evt_t *ev, bool allow_wake)
{
    char payload[128];
    const bool card = ev->event == WATCH_EVT_CARD;
    int len = snprintf(payload, sizeof(payload), "%s,%s,%u,%u,%u,%lu,%lu,%lu%s\n",
                       WATCH_UDP_MAGIC, app_cfg_equipment(),
                       card ? WATCH_EVT_CLEAR : (unsigned)ev->event, (unsigned)ev->type, (unsigned)ev->level,
                       (unsigned long)ev->seq,
                       (unsigned long)app_cfg_leave_alarm_s(),
                       (unsigned long)app_cfg_sedentary_min(), card ? ",CARD" : "");
    if (len <= 0 || len >= (int)sizeof(payload)) {
        return false;
    }

    if (!wifi_manager_retain_connected()) {
        if (!allow_wake) {
            return false;
        }
        if (wifi_manager_acquire() != ESP_OK) {
            ESP_LOGW(TAG, "申请 Wi-Fi 窗口失败，本次不广播");
            return false;
        }
        if (!wifi_manager_wait_connected(WATCH_UDP_WIFI_WAIT_MS)) {
            ESP_LOGW(TAG, "Wi-Fi 未连上，本次不广播");
            wifi_manager_release();
            return false;
        }
    }

    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (fd < 0) {
        wifi_manager_release();
        return false;
    }
    udp_burst(fd, payload, len);
    close(fd);
    if (card) {
        wifi_manager_set_card_grace(false);
    }
    ESP_LOGI(TAG, "已广播：%s", payload);
    wifi_manager_release();
    return true;
}

static void watch_tx_task(void *arg)
{
    (void)arg;
    watch_evt_t active = {0};
    int64_t next_resend_us = 0;
    bool fast_retry = false;
    for (;;) {
        watch_evt_t ev;
        if (xQueueReceive(s_q, &ev, pdMS_TO_TICKS(1000)) == pdTRUE) {
            active = ev;
            atomic_store(&s_active, is_alarm_event(ev.event));
            send_event(&ev, true);
            fast_retry = ev.event != WATCH_EVT_CLEAR;
            next_resend_us = esp_timer_get_time() + (int64_t)WATCH_UDP_RESEND_S * 1000000;
            continue;
        }

        /* 刷卡和三级只补发一次，持续的低级报警可复用已有连接。 */
        if (!fast_retry && (!is_alarm_event(active.event) || active.level == 3)) {
            continue;
        }
        if (esp_timer_get_time() < next_resend_us) {
            continue;
        }
        watch_evt_t again = active;
        if (is_alarm_event(active.event)) {
            again.event = WATCH_EVT_ALARM;
        }
        if (send_event(&again, fast_retry) || fast_retry) {
            next_resend_us = esp_timer_get_time() + (int64_t)WATCH_UDP_RESEND_S * 1000000;
        }
        fast_retry = false;
    }
}

void watch_udp_init(void)
{
    if (s_q != NULL) {
        return;
    }
    s_q = xQueueCreate(WATCH_UDP_QUEUE_LEN, sizeof(watch_evt_t));
    if (s_q == NULL) {
        ESP_LOGW(TAG, "队列创建失败，手表提醒不可用");
        return;
    }
    BaseType_t ok = xTaskCreate(watch_tx_task, "watch_tx", WATCH_UDP_TASK_STACK, NULL,
                                WATCH_UDP_TASK_PRIO, &s_task);
    if (ok != pdPASS) {
        ESP_LOGW(TAG, "任务创建失败，手表提醒不可用");
        vQueueDelete(s_q);
        s_q = NULL;
        return;
    }
    if (xTaskCreate(call_task, "call_tx", WATCH_UDP_TASK_STACK, NULL, WATCH_UDP_TASK_PRIO, &s_call_task) != pdPASS) {
        ESP_LOGE(TAG, "呼叫任务创建失败");
    }
    ESP_LOGI(TAG, "手表提醒已启动（UDP %d）", WATCH_UDP_PORT);
}

static void publish(watch_evt_t ev)
{
    if (xQueueSend(s_q, &ev, 0) == pdTRUE) {
        s_latest = ev;
    } else {
        ESP_LOGW(TAG, "手表广播队列已满，事件%u未入队", (unsigned)ev.event);
    }
}

void watch_udp_alarm(uint8_t type, uint8_t level)
{
    if (s_q == NULL) {
        return;
    }
    watch_evt_t ev = {
        .event = WATCH_EVT_ALARM,
        .type = type,
        .level = level,
        .seq = s_latest.seq + 1,
    };
    publish(ev);
}

void watch_udp_upgrade(uint8_t level)
{
    if (s_q == NULL || !is_alarm_event(s_latest.event) ||
        level <= s_latest.level) {
        return;
    }
    watch_evt_t ev = s_latest;
    ev.event = WATCH_EVT_UPGRADE;
    ev.level = level;
    publish(ev);
}

void watch_udp_clear(void)
{
    if (s_q == NULL || !is_alarm_event(s_latest.event)) {
        return;   /* 这次不是报警后的解除，别白开一次 Wi-Fi 窗口 */
    }
    watch_evt_t ev = s_latest;
    ev.event = WATCH_EVT_CLEAR;
    publish(ev);
}

void watch_udp_card_confirm(void)
{
    if (s_q == NULL) {
        return;
    }
    watch_evt_t ev = s_latest;
    if (!is_alarm_event(ev.event)) {
        ev = (watch_evt_t){ .seq = s_latest.seq + 1 };
    }
    ev.event = WATCH_EVT_CARD;
    publish(ev);
}

bool watch_udp_is_active(void)
{
    return atomic_load(&s_active) || s_call_active;
}
