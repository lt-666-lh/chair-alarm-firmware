/**
 * seat_state_machine.c - 坐起/离座/久坐状态机
 */
#include "seat_state_machine.h"

#include <stddef.h>
#include "esp_timer.h"

static int64_t now_us(void)
{
    return esp_timer_get_time();
}

const char *seat_state_name(seat_state_t s)
{
    switch (s) {
    case SEAT_STATE_IDLE:          return "空座";
    case SEAT_STATE_OCCUPIED:      return "有人";
    case SEAT_STATE_LEAVE_PENDING: return "刚离座";
    case SEAT_STATE_ALARM:         return "报警";
    case SEAT_STATE_FAULT:         return "故障";
    default:                       return "未知";
    }
}

void seat_fsm_init(seat_fsm_t *f)
{
    if (!f) {
        return;
    }
    f->state = SEAT_STATE_IDLE;
    f->alarm_level = 0;
    f->alarm_type = 0;
    f->state_since_us = now_us();
    f->occupied_since_us = 0;
    f->leave_since_us = 0;
    f->escalate_since_us = 0;
    f->sit_candidate_us = 0;
    f->leave_candidate_us = 0;
    f->occupied_total_s = 0;
    f->leave_total_s = 0;
    f->fault = false;
    f->confirmed_alarm = false;
}

static void enter_state(seat_fsm_t *f, seat_state_t s)
{
    f->state = s;
    f->state_since_us = now_us();
}

seat_event_t seat_fsm_update(seat_fsm_t *f, bool loaded, uint32_t sit_stable_ms, uint32_t leave_stable_ms,
                             uint32_t leave_alarm_s, uint32_t sedentary_min, uint32_t escalate_s,
                             uint32_t rearm_after_confirm_s)
{
    if (!f) {
        return SEAT_EV_NONE;
    }
    int64_t t = now_us();

    /* BUG-01：故障是标志位，不是独立状态。
     * 故障期间冻结压力驱动的事件判定（数据不可信），但已有报警按时间继续升级，
     * 这样一次 ADC 抖动既不会吞掉报警，也不会把设备永久卡在 FAULT。 */
    if (f->fault) {
        if (f->state == SEAT_STATE_ALARM && escalate_s > 0 &&
            (uint32_t)((t - f->escalate_since_us) / 1000000) >= escalate_s && f->alarm_level < 3) {
            f->alarm_level++;
            f->escalate_since_us = t;
            return SEAT_EV_ESCALATE;
        }
        return SEAT_EV_NONE;
    }

    /* ---- 坐着：维持/进入 OCCUPIED（含报警中回座解除） ---- */
    if (loaded) {
        f->leave_candidate_us = 0;
        /* 久坐报警期间人仍坐着：保持 ALARM 走升级逻辑，不能被"重新坐下"清掉 */
        if (f->state == SEAT_STATE_ALARM && f->alarm_type == 2) {
            if (f->occupied_since_us != 0) {
                f->occupied_total_s = (uint32_t)((t - f->occupied_since_us) / 1000000);
            }
            if (escalate_s > 0 &&
                (uint32_t)((t - f->escalate_since_us) / 1000000) >= escalate_s &&
                f->alarm_level < 3) {
                f->alarm_level++;
                f->escalate_since_us = t;
                return SEAT_EV_ESCALATE;
            }
            return SEAT_EV_NONE;
        }
        if (f->state == SEAT_STATE_OCCUPIED) {
            f->occupied_total_s = (uint32_t)((t - f->occupied_since_us) / 1000000);
            if (sedentary_min > 0 && f->alarm_type != 2 &&
                f->occupied_total_s >= sedentary_min * 60U) {
                f->alarm_type = 2;
                f->alarm_level = 1;
                f->escalate_since_us = t;
                enter_state(f, SEAT_STATE_ALARM);
                return SEAT_EV_ALARM_SEDENTARY;
            }
            return SEAT_EV_NONE;
        }
        /* 空座/刚离座/报警 -> 需要稳定判定后才算坐下 */
        if (f->sit_candidate_us == 0) {
            f->sit_candidate_us = t;
            return SEAT_EV_NONE;
        }
        if ((uint32_t)((t - f->sit_candidate_us) / 1000) < sit_stable_ms) {
            return SEAT_EV_NONE;
        }
        f->sit_candidate_us = 0;
        bool was_alarm = (f->state == SEAT_STATE_ALARM);
        f->occupied_since_us = t;
        f->occupied_total_s = 0;
        f->leave_since_us = 0;
        f->leave_total_s = 0;
        f->alarm_level = 0;
        f->alarm_type = 0;
        f->escalate_since_us = 0;
        f->confirmed_alarm = false;
        enter_state(f, SEAT_STATE_OCCUPIED);
        return was_alarm ? SEAT_EV_RETURN : SEAT_EV_SIT;
    }

    /* ---- 没人 ---- */
    f->sit_candidate_us = 0;

    /* 久坐报警：人离开座位 = 报警解除（回座/离开都算解除，不能只靠刷卡） */
    if (f->state == SEAT_STATE_ALARM && f->alarm_type == 2) {
        if (f->occupied_since_us != 0) {
            f->occupied_total_s = (uint32_t)((t - f->occupied_since_us) / 1000000);
        }
        f->leave_since_us = t;
        f->leave_total_s = 0;
        f->alarm_level = 0;
        f->alarm_type = 0;
        f->escalate_since_us = 0;
        f->confirmed_alarm = false;
        enter_state(f, SEAT_STATE_LEAVE_PENDING);
        /* BUG-02：人已经离开，必须发出"报警解除（人走了）"事件，
         * 不能再复用 SEAT_EV_RETURN（那会让上层上报 occupied）。 */
        return SEAT_EV_ALARM_CLEARED;
    }

    if (f->state == SEAT_STATE_OCCUPIED) {
        if (f->leave_candidate_us == 0) {
            f->leave_candidate_us = t;
            return SEAT_EV_NONE;
        }
        if ((uint32_t)((t - f->leave_candidate_us) / 1000) < leave_stable_ms) {
            return SEAT_EV_NONE;
        }
        f->leave_candidate_us = 0;
        /* 先把这次坐了多久结算掉，否则上层拿到的 occupied_total_s 还是 0 */
        if (f->occupied_since_us != 0) {
            f->occupied_total_s = (uint32_t)((t - f->occupied_since_us) / 1000000);
        }
        f->leave_since_us = t;
        f->leave_total_s = 0;
        enter_state(f, SEAT_STATE_LEAVE_PENDING);
        return SEAT_EV_LEAVE;
    }

    if (f->state == SEAT_STATE_LEAVE_PENDING) {
        f->leave_total_s = (uint32_t)((t - f->leave_since_us) / 1000000);
        /* BUG-03：护工刷卡确认后不是"永久放弃"，而是在 rearm_after_confirm_s 后二次报警 */
        uint32_t need_s = f->confirmed_alarm ? rearm_after_confirm_s : leave_alarm_s;
        if (need_s > 0 && f->leave_total_s >= need_s) {
            f->alarm_type = 1;
            f->alarm_level = 1;
            f->escalate_since_us = t;
            f->confirmed_alarm = false;
            enter_state(f, SEAT_STATE_ALARM);
            return SEAT_EV_ALARM_LEAVE;
        }
        return SEAT_EV_NONE;
    }

    if (f->state == SEAT_STATE_ALARM) {
        f->leave_total_s = f->leave_since_us ? (uint32_t)((t - f->leave_since_us) / 1000000) : 0;
        if (escalate_s > 0 && (uint32_t)((t - f->escalate_since_us) / 1000000) >= escalate_s &&
            f->alarm_level < 3) {
            f->alarm_level++;
            f->escalate_since_us = t;
            return SEAT_EV_ESCALATE;
        }
        return SEAT_EV_NONE;
    }

    return SEAT_EV_NONE;
}

seat_event_t seat_fsm_confirm(seat_fsm_t *f)
{
    if (!f || f->state != SEAT_STATE_ALARM) {
        return SEAT_EV_NONE;
    }
    f->alarm_level = 0;
    f->alarm_type = 0;
    f->escalate_since_us = 0;
    /* BUG-03/BUG-11：确认后进入"待回座"，并清掉旧的离座计时，避免脏值；
     * 人一直不回来时由 LEAVE_PENDING 的超时二次报警。 */
    f->confirmed_alarm = true;
    f->leave_since_us = now_us();
    f->leave_total_s = 0;
    f->sit_candidate_us = 0;
    f->leave_candidate_us = 0;
    enter_state(f, SEAT_STATE_LEAVE_PENDING);
    return SEAT_EV_CONFIRM;
}

void seat_fsm_set_fault(seat_fsm_t *f, bool fault)
{
    if (!f) {
        return;
    }
    /* BUG-01：只置标志，不覆盖 state、不清报警 */
    f->fault = fault;
}

bool seat_fsm_is_fault(const seat_fsm_t *f)
{
    return f && f->fault;
}
