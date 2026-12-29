"""From firmware: python tests/test_sw1.py path/to/ChairAlarm.cpp xtensa-esp32s3-elf-g++"""
from pathlib import Path
import re
import subprocess
import sys

watch = Path(sys.argv[1]).read_text(encoding='utf-8')
chair = Path('main/connectivity/watch_udp.c').read_text(encoding='utf-8')
app = Path('main/app_main.c').read_text(encoding='utf-8')
key_task = app.split('static void key_task(', 1)[1].split('static void key_init(', 1)[0]
assert app.count('watch_udp_call();') == 1
assert key_task.index('if (action == KEY_CALL) watch_udp_call();') < key_task.index('xTaskNotify(s_main_task')
call_task = chair.split('static void call_task(', 1)[1].split('void watch_udp_call(', 1)[0]
assert 'ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000))' in call_task
trigger = chair.split('void watch_udp_call(void)', 1)[1].split('static bool send_event', 1)[0]
queue = watch[watch.index('bool queue_find(const char *dev, size_t *idx, bool call)\n{'):watch.index('/* ---------------- worker')]
handle = watch[watch.index('void handle_packet('):watch.index('void udp_task(')]
dispatch = watch[watch.index('        bool do_hide ='):watch.index('        if (do_hide) {')]
window = chair.split('static bool call_window(', 1)[1].split('\n}', 1)[0]
retry = window[window.index('const int64_t deadline'):window.index('    close(fd);')]
peer_check = chair.split('static bool local_peer',1)[1].split('static bool call_window',1)[0]
source = r"""
#include <algorithm>
#include <cstdint>
#include <cstddef>
#define ESP_LOGI(...)
#define ESP_LOGE(...)
#define memcpy(...)
#define snprintf(...) 1
constexpr int kDevLen=16, kDeviceLimit=6, kCardEvent=4, kMaxQueue=2*kDeviceLimit;
using sockaddr_in = int;
struct Counter {
    int value{};
    constexpr void store(int n){ value=n; }
    constexpr int load(){ return value; }
    constexpr void fetch_add(int n){ value+=n; }
};
""" + watch[watch.index('struct AlarmItem {'):watch.index('/* ---------------- ',watch.index('struct DeviceState {'))] + r"""
struct Watch {
    DeviceState s_calls[6]{}, s_device_state[6]{};
    AlarmItem s_queue[kMaxQueue]{}, s_current{};
    size_t s_qcount{};
    bool s_current_valid{}, s_need_hide{}, s_showing{}, s_sleep_after_ack{}, s_last_valid{};
    Counter s_cancel_motor, s_motor_cycles, s_alarm_total;
    char s_pending_card_dev[kDevLen]{};
    int confirmations{};
    constexpr int64_t esp_timer_get_time(){return 100;}
    constexpr void confirm_call(const AlarmItem&){++confirmations;}
    constexpr bool same_dev(const char* a,const char* b){return *a==*b;}
    constexpr int find_device(const char* d){return *d-'A';}
    constexpr void bump_version(){}
    constexpr void lock_state(){}
    constexpr void unlock_state(){}
    constexpr void notify_worker(){}
""" + re.sub(r'^(bool|void) ',r'constexpr \1 ',queue + handle,flags=re.M) + r"""
    constexpr void dispatch(){
""" + dispatch.replace('char card_dev[kDevLen];','char card_dev[kDevLen]{};') + r"""
    }
};
constexpr bool check_calls(){
    Watch w{};
    AlarmItem old{"A",1,1,1,8}, call{"A",2,3,1,3}, other{"B",3,3,1,6};
    w.handle_packet(old,1);
    w.dispatch();
    w.s_current.presented=true;
    w.s_motor_cycles.store(1);
    w.handle_packet(call,1);
    call.sender=4;
    w.handle_packet(call,1);
    if (w.s_current_valid || !w.s_need_hide || !w.s_cancel_motor.load() ||
        w.s_qcount!=2 || w.s_queue[0].sender!=4 || !w.s_queue[1].presented) return false;
    w.dispatch();
    w.s_motor_cycles.store(0);
    w.dispatch();
    if (!w.s_showing || w.s_current.type!=3 || w.s_qcount!=1) return false;
    w.handle_packet(other,1);
    w.handle_packet(call,1);
    if (w.s_qcount!=3 || w.s_queue[0].seq!=6 || w.s_queue[1].seq!=3) return false;
    w.handle_packet(other,3);
    w.dispatch();
    w.dispatch();
    w.handle_packet(call,3);
    w.handle_packet(call,1);
    w.dispatch();
    w.dispatch();
    return w.confirmations==1 && w.s_current_valid && w.s_current.seq==8 &&
           w.s_current.presented && w.s_qcount==0 && w.s_alarm_total.load()==2;
}
static_assert(check_calls());
struct Button {
    int s_call_task=1, notifications=0;
    bool s_call_active=false;
    constexpr void xTaskNotifyGive(int){++notifications;}
    constexpr void press()
""" + trigger + r"""
};
constexpr bool repeat_press(){
    Button b;
    b.press();
    b.press();
    return b.s_call_active && b.notifications==2;
}
static_assert(repeat_press());
constexpr bool full_queue(){
    Watch w{};
    for(char d='A';d<='F';++d) w.handle_packet({{d},1,1,1,1},1);
    w.dispatch();
    for(char d='A';d<='F';++d) w.handle_packet({{d},1,3,1,2},1);
    w.handle_packet({"C",1,3,1,3},1);
    return w.s_qcount==12 && w.s_queue[0].seq==3 && w.s_queue[11].type==1;
}
static_assert(full_queue());
constexpr bool local_peer""" + peer_check + r"""
static_assert(local_peer(0xc0a800dd, 0xc0a800f0, 0xfffffe00));
static_assert(!local_peer(0xc0a802dd, 0xc0a800f0, 0xfffffe00));
static_assert(!local_peer(0xc0a801ff, 0xc0a800f0, 0xfffffe00));
static_assert(!local_peer(0xc0a800f0, 0xc0a800f0, 0xfffffe00));
static_assert(!local_peer(0, 0, 0));
#define ESP_LOGW(...)
struct Sender {
    using socklen_t = unsigned;
    struct esp_ip4_addr_t {uint32_t addr;};
    struct sockaddr_in {int sin_family; struct {uint32_t s_addr;} sin_addr;};
    struct sockaddr {};
    struct {esp_ip4_addr_t ip,netmask;} ip{{0xc0a800f0},{0xfffffe00}};
    static constexpr int AF_INET=2;
    sockaddr_in dst{};
    uint32_t s_call_peer=0;
    bool unicast=true;
    int sent=0;
    int64_t now{};
    int bursts{}, ack_at;
    constexpr int64_t esp_timer_get_time(){return now;}
    constexpr void udp_burst(int,int,int){++bursts; now+=300000;}
    constexpr int sendto(int,int,int n,int,sockaddr_in*,int){++sent;return n;}
    constexpr int recvfrom(int,int,int,int,sockaddr_in* src,socklen_t*){
        now+=1000000;
        *src={AF_INET,{0xc0a800dd}};
        return bursts==ack_at ? 1 : -1;
    }
    constexpr int memcmp(int,int,int){return 0;}
    constexpr int run(){
        int fd=1,msg=1,len=1,reply=1,want=1,expected=1;
        bool confirmed=false;
        {
""" + retry.replace('(struct sockaddr *)','') + r"""
        return confirmed ? -bursts : bursts;
    }
};
constexpr bool verify(int ack, int expected){
    Sender s{};
    s.ack_at=ack;
    return s.run()==expected && s.sent==(ack ? ack : 7) &&
           s.s_call_peer==(ack ? 0xc0a800dd : 0);
}
static_assert(verify(0,7));
static_assert(verify(6,-7));
static_assert(verify(2,-3)); // Two attempts and one clear.
"""
subprocess.run([sys.argv[2], '-std=gnu++20', '-fsyntax-only', '-x', 'c++', '-'],
               input=source.encode(), check=True)
print('SW1 queue, duplicate, clear, capacity and retry checks passed')
