/**
 * seat_state_machine.h - 坐起/离座/久坐状态机（需求 v0.5 第 4 章）
 *
 * 状态: IDLE -> OCCUPIED -> LEAVE_PENDING -> ALARM / FAULT
 * 规则: 坐下稳定 1.5 s（台架；验收基线 800 ms）进入 OCCUPIED；
 *       离开稳定 1.0 s（台架；基线 500 ms）进入 LEAVE_PENDING；
 *       离座超时 180 s -> ALARM(L1, leave)；
 *       OCCUPIED 持续 120 min -> ALARM(L1, sedentary)；
 *       ALARM 无确认每 180 s 升级一级 L1->L2->L3；
 *       回座/护工刷卡确认 -> 解除报警（回 OCCUPIED/IDLE）。
 */
#ifndef SEAT_STATE_MACHINE_H
#define SEAT_STATE_MACHINE_H

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    SEAT_STATE_IDLE = 0,
    SEAT_STATE_OCCUPIED,
    SEAT_STATE_LEAVE_PENDING,
    SEAT_STATE_ALARM,
    SEAT_STATE_FAULT,
} seat_state_t;

typedef enum {
    SEAT_EV_NONE = 0,
    SEAT_EV_SIT,              /* 坐下（稳定判定通过） */
    SEAT_EV_LEAVE,            /* 离开（稳定判定通过） */
    SEAT_EV_ALARM_LEAVE,      /* 离座未归报警 */
    SEAT_EV_ALARM_SEDENTARY,  /* 久坐报警 */
    SEAT_EV_ESCALATE,         /* 报警升级（level 变化） */
    SEAT_EV_RETURN,           /* 报警中回座，报警解除 */
    SEAT_EV_ALARM_CLEARED,    /* 报警中离座，报警解除（人已不在座位） */
    SEAT_EV_CONFIRM,          /* 护工刷卡确认报警 */
    SEAT_EV_FAULT,
} seat_event_t;

typedef struct {
    seat_state_t state;
    uint8_t alarm_level;     /* 0=无，1=L1，2=L2，3=L3 */
    uint8_t alarm_type;      /* 0=无，1=离座未归，2=久坐 */
    int64_t state_since_us;
    int64_t occupied_since_us;
    int64_t leave_since_us;
    int64_t escalate_since_us;
    int64_t sit_candidate_us;
    int64_t leave_candidate_us;
    uint32_t occupied_total_s;  /* 本次就座累计秒数（含报警后） */
    uint32_t leave_total_s;     /* 本次离座累计秒数 */
    bool fault;             /* 传感器链路故障标志：不占用 state、不覆盖报警（BUG-01） */
    bool confirmed_alarm;   /* 报警已被护工确认，等待回座；超时会二次报警（BUG-03） */
} seat_fsm_t;

void seat_fsm_init(seat_fsm_t *f);

/* 采样更新：loaded=压力判定"有人"；返回本次产生的事件（可能为 NONE） */
seat_event_t seat_fsm_update(seat_fsm_t *f, bool loaded, uint32_t sit_stable_ms, uint32_t leave_stable_ms,
                             uint32_t leave_alarm_s, uint32_t sedentary_min, uint32_t escalate_s,
                             uint32_t rearm_after_confirm_s);

/* 护工刷卡确认报警 */
seat_event_t seat_fsm_confirm(seat_fsm_t *f);

/* 故障/恢复：只置标志位，不改变 state、不吞掉进行中的报警（BUG-01） */
void seat_fsm_set_fault(seat_fsm_t *f, bool fault);
bool seat_fsm_is_fault(const seat_fsm_t *f);

const char *seat_state_name(seat_state_t s);

#endif /* SEAT_STATE_MACHINE_H */
