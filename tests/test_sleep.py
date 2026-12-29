"""Run with python tests/test_sleep.py /path/to/clang from firmware."""
from pathlib import Path
import subprocess
import sys

def body(path, name):
    code = Path('main', path).read_text(encoding='utf-8')
    return code.split('static uint32_t ' + name + '(void)\n{', 1)[1].split('\n}', 1)[0]

config = Path('main/board/board_config.h').read_text(encoding='utf-8')
source = '\n'.join(line for line in config.splitlines() if line.startswith(
    ('#define BOARD_ENABLE_DEEP_SLEEP ', '#define BOARD_IDLE_HEARTBEAT_S ', '#define BOARD_NET_HEARTBEAT_S '))) + """
#include "domain/seat_state_machine.h"
constexpr bool s_key_busy=false, s_sleep_blocked=false, s_nfc_present=false, s_pressure_fault=false,
    s_press_fail_cnt=false, s_leave_card_pending=false;
constexpr bool watch_udp_is_active(){return false;}
constexpr bool wifi_manager_is_on(){return false;}
constexpr bool wifi_manager_lease_count(){return false;}
constexpr bool chair_http_idle(){return true;}
constexpr int app_cfg_leave_alarm_s(){return 180;}
constexpr int mqtt_report_sleep_budget_s(){return 100;}
constexpr int ota_sleep_budget_s(){return 80;}
constexpr uint32_t budget(seat_fsm_t s_seat, bool s_config_closed=true) {
""" + body('app_main.c','sleep_budget') + """
}
constexpr uint32_t heartbeat(int s_last_state) {
""" + body('services/mqtt_report.c','heartbeat_s') + """
}
constexpr bool checks() {
    seat_fsm_t seat{};
    if (budget(seat)!=80 || budget(seat,false)) return false;
    seat.sit_candidate_us=1;
    if (budget(seat)) return false;
    seat.sit_candidate_us=0;
    seat.state=SEAT_STATE_OCCUPIED;
    if (budget(seat)) return false;
    seat.state=SEAT_STATE_ALARM;
    if (budget(seat)) return false;
    seat.state=SEAT_STATE_LEAVE_PENDING;
    if (budget(seat)) return false;
    seat.confirmed_alarm=true;
    return budget(seat)==80;
}
static_assert(checks());
static_assert(heartbeat(0)==1800 && heartbeat(1)==600 && heartbeat(2)==600);
"""
key = Path('main/app_main.c').read_text(encoding='utf-8')
source += "enum { KEY_CALL=4, KEY_CONFIG=8 };\nconstexpr uint32_t key_action" + key.split(
    'static uint32_t key_action', 1)[1].split('static void key_task', 1)[0]
source += """
static_assert(!key_action(29000,false,false));
static_assert(!key_action(200000,true,false));
static_assert(key_action(4999999,false,false)==KEY_CALL);
static_assert(key_action(5000000,true,false)==KEY_CONFIG);
static_assert(key_action(5000000,false,false)==KEY_CONFIG);
static_assert(!key_action(6000000,false,true));
"""
subprocess.run([sys.argv[1], '-ffreestanding','-std=c++17','-x','c++','-fsyntax-only',
                '-Imain','-'], input=source.encode(), check=True)

