/**
 * watch_udp.h - 把手表的报警提醒发到同一 Wi-Fi 下的手表
 *
 * 最简方案：设备报警时开一次 Wi-Fi 窗口，往 UDP 32100 广播几包，
 * 发完立刻释放射频；报警未解除期间每隔几秒重发一次，保证手表能收到。
 * 手表只收不回传，设备不需要知道手表是谁。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 报警类型（与 seat_state_machine 的 alarm_type 一致） */
#define WATCH_ALARM_CALL       3
void watch_udp_call(void);
#define WATCH_ALARM_LEAVE      1   /* 离座未归 */
#define WATCH_ALARM_SEDENTARY  2   /* 久坐 */

/* 创建发送任务和队列；开机调一次即可 */
void watch_udp_init(void);

/* 新报警：type 见上面宏，level 1..3。每次调用生成新的事件序号 */
void watch_udp_alarm(uint8_t type, uint8_t level);

/* 升级同一次报警，沿用原事件序号。 */
void watch_udp_upgrade(uint8_t level);

/* 报警解除（回座或离座）：通知手表收起界面。 */
void watch_udp_clear(void);

/* 通知手表显示刷卡成功，并解除本设备当前报警。 */
void watch_udp_card_confirm(void);

/* 当前是否处于报警中（用于日志/诊断） */
bool watch_udp_is_active(void);

#ifdef __cplusplus
}
#endif
