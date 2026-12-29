/**
 * ble_broadcaster.h - BLE 传统广播（Manufacturer Data，需求文档附录 B）
 *
 * 广播包: Flags(0x01=0x06) + Manufacturer Data(0xFF, 长度 0x11, 厂商ID 0xFFFF 小端 + 15 字节)
 *          + 服务 UUID 0xFF00（GATT 配置通道，可连接）
 * 扫描响应: Complete Local Name = "SC01-<设备编号>"
 */
#ifndef BLE_BROADCASTER_H
#define BLE_BROADCASTER_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

struct ble_gap_event;

typedef struct {
    uint8_t state;        /* 0 空闲 / 1 有人 / 2 报警 / 3 故障 / 4 绑定模式 / 5 低电 */
    uint8_t alarm_type;   /* 0 无 / 1 离座未归 / 2 久坐 / 3 报警已确认 */
    uint8_t alarm_level;  /* 0 无 / 1 L1 / 2 L2 / 3 L3 */
    uint8_t battery;      /* 0..100，0xFF=未知 */
    uint8_t bound;        /* 0 未绑定 / 1 已绑定 */
    uint8_t fw_ver;       /* 高 4 位主版本、低 4 位次版本 */
    uint8_t equip_bcd[5]; /* 设备编号 10 位 BCD 大端 */
    uint16_t seq;         /* 状态序号，状态变化 +1 */
} ble_adv_state_t;

esp_err_t ble_broadcaster_init(void);

/* 更新广播内容（内部做变化检测，seq 自动 +1 由调用方维护） */
void ble_broadcaster_update(const ble_adv_state_t *st);

bool ble_broadcaster_ready(void);
bool ble_broadcaster_close_idle(void);

/* 供 ble_config 使用：NimBLE 同步完成时回调（注册 GATT 服务），以及 GAP 事件转发 */
void ble_broadcaster_set_sync_hook(void (*fn)(void));
void ble_broadcaster_set_gap_hook(void (*fn)(struct ble_gap_event *event));

#endif /* BLE_BROADCASTER_H */
