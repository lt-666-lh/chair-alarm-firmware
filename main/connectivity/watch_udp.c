/**
 * watch_udp.c - 报警时向同一 Wi-Fi 下的手表广播 UDP 包
 *
 * 报文（单行文本，端口 32100）：
 *   CA1,<设备编号>,<事件>,<报警类型>,<级别>,<事件序号>,<离座阈值秒>,<久坐阈值分>\n
 * 事件：1 = 报警状态，2 = 升级，3 = 解除
 *
 * Wi-Fi 是按需开关的（wifi_manager_acquire/release 引用计数），
 * 所以这里自己开窗口：acquire -> wait_connected -> 发包 -> release，
 * 任何失败路径都要 release，否则射频会一直开着。
 */
#include "watch_udp.h"

#include <stdio.h>
#include <stdatomic.h>
#include <string.h>

#include "app_config.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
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

#define WATCH_EVT_ALARM  1
#define WATCH_EVT_UPGRADE 2
#define WATCH_EVT_CLEAR  3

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

static void udp_burst(const char *payload, int len)
{
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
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
    }
    close(fd);
}

static void send_event(const watch_evt_t *ev)
{
    char payload[128];
    int len = snprintf(payload, sizeof(payload), "%s,%s,%u,%u,%u,%lu,%lu,%lu\n",
                       WATCH_UDP_MAGIC, app_cfg_equipment(),
                       (unsigned)ev->event, (unsigned)ev->type, (unsigned)ev->level,
                       (unsigned long)ev->seq,
                       (unsigned long)app_cfg_leave_alarm_s(),
                       (unsigned long)app_cfg_sedentary_min());
    if (len <= 0 || len >= (int)sizeof(payload)) {
        return;
    }

    if (wifi_manager_acquire() != ESP_OK) {
        ESP_LOGW(TAG, "申请 Wi-Fi 窗口失败，本次不广播");
        return;
    }
    if (!wifi_manager_wait_connected(WATCH_UDP_WIFI_WAIT_MS)) {
        ESP_LOGW(TAG, "Wi-Fi 未连上，本次不广播");
        wifi_manager_release();
        return;
    }

    udp_burst(payload, len);
    ESP_LOGI(TAG, "已广播：%s", payload);
    wifi_manager_release();
}

static void watch_tx_task(void *arg)
{
    (void)arg;
    watch_evt_t active = {0};
    int64_t next_resend_us = 0;
    for (;;) {
        watch_evt_t ev;
        if (xQueueReceive(s_q, &ev, pdMS_TO_TICKS(1000)) == pdTRUE) {
            active = ev;
            atomic_store(&s_active, ev.event != WATCH_EVT_CLEAR);
            send_event(&ev);
            next_resend_us = esp_timer_get_time() + (int64_t)WATCH_UDP_RESEND_S * 1000000;
            continue;
        }

        /* 队列空：报警还没解除就按间隔重发，保证手表迟到也能收到 */
        if (!atomic_load(&s_active)) {
            continue;
        }
        if (esp_timer_get_time() < next_resend_us) {
            continue;
        }
        watch_evt_t again = active;
        again.event = WATCH_EVT_ALARM;
        send_event(&again);
        next_resend_us = esp_timer_get_time() + (int64_t)WATCH_UDP_RESEND_S * 1000000;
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
    if (s_q == NULL || s_latest.event == 0 || s_latest.event == WATCH_EVT_CLEAR ||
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
    if (s_q == NULL || s_latest.event == 0 || s_latest.event == WATCH_EVT_CLEAR) {
        return;   /* 这次不是报警后的解除，别白开一次 Wi-Fi 窗口 */
    }
    watch_evt_t ev = s_latest;
    ev.event = WATCH_EVT_CLEAR;
    publish(ev);
}

bool watch_udp_is_active(void)
{
    return atomic_load(&s_active);
}
