# 起坐报警器固件

当前阶段：**NFC / Si522A + ACD 低功耗寻卡**（其余压力、状态机、MQTT、BLE、OTA、电池深睡后续阶段接入）。

## 1. 硬件与连接

| 功能 | 引脚 / 参数 |
| --- | --- |
| 主控 | ESP32-C3（ESP-IDF v5.5.6，4MB Flash，160MHz） |
| NFC 芯片 | Si522A（SPI 模式：Mode 0，8bit，MSB，250kHz） |
| NFC SCK | GPIO2 |
| NFC MOSI | GPIO3 |
| NFC MISO | GPIO10 |
| NFC CSN | GPIO6 |
| NFC IRQ | GPIO1（低电平有效；2026-11-09 由 GPIO7 改线，RTC GPIO 可作深睡唤醒源） |
| NFC RST | GPIO11（试验底板；量产 P101 无复位脚时改 -1，代码自动退化为软复位） |
| 压力 ADC | GPIO4 / ADC1_CH4（FSR 薄膜，5 Hz 采样） |
| 压力阈值中断 | GPIO8（非 RTC，深睡不能用它唤醒） |
| 蜂鸣器 | **GPIO5**（3 脚有源模块，低电平触发；VCC=3V3，外加 10k 上拉到 3V3）。原定 GPIO7 实测与 Si522A IRQ 复用，会乱响，已换脚 |
| 按键 | 无（GPIO9=BOOT 不得占用；GPIO2/8 是 strapping） |
| 串口 | UART0：GPIO21=TX / GPIO20=RX，115200 → USB 转串口 CH343（COM7） |

所有引脚只在 `main/board/board_config.h` 里定义，改引脚先改这里。

## 2. 目录结构

```
firmware/
├── CMakeLists.txt
├── sdkconfig.defaults
├── partitions.csv          # nvs / otadata / phy_init / ota_0 / ota_1 / event_store
├── version.txt             # 0.1.0
├── main/
│   ├── CMakeLists.txt
│   ├── app_main.c          # 初始化 → 版本自检 0x92 → ACD 校准 → 进入 ACD → 中断读卡 → 重新进入 ACD
│   ├── board/
│   │   ├── board_config.h  # 板级唯一引脚/参数来源
│   │   └── board_config.c  # 开机打印板级配置
│   └── drivers/nfc_si522a/
│       ├── si522a.h/.c     # Si522A SPI 驱动（寄存器/CRC/REQA/防冲撞/选卡/MIFARE 读写）
│       ├── si522a_acd.h/.c # ACD 隐藏寄存器、自动校准、进入/退出 ACD、中断解析
```

## 3. 构建与烧录

> **路径要求：必须放在纯 ASCII 路径下构建。**
> ESP-IDF 的 ldgen 会调用 `riscv32-esp-elf-objdump-xespv2p2.exe`，该包装器在中文路径下
> 会把路径转成乱码（如 `D:/Ŀ/...`）导致 `sections.ld` 生成失败。所以工程真实目录是
> `D:\chair-alarm\firmware`；`D:\起做报警项目\firmware` 是一个目录联接（junction），
> 指向同一份文件，两个路径打开看到的内容一致。

```powershell
cd D:\chair-alarm\firmware

.\build.ps1            # 仅编译
.\build.ps1 -Flash     # 编译并烧录（COM7）
.\build.ps1 -Monitor   # 编译、烧录并打开串口监视器（Ctrl+] 退出）
```

等价的手动命令：

```powershell
$env:IDF_PATH='D:\ESP-IDF\v5.5.6\esp-idf'
$env:IDF_TOOLS_PATH='D:\ESP-IDF\Espressif'
$env:IDF_TARGET='esp32c3'
$env:PYTHONUTF8='1'
. 'D:\ESP-IDF\v5.5.6\esp-idf\export.ps1'
cd D:\chair-alarm\firmware
idf.py --no-ccache build
idf.py -p COM7 flash monitor
```

## 4. 预期串口输出

```
I (301) chair_nfc: ==== 起坐报警器固件 - NFC/ACD 部分（ESP32-C3 + Si522A）====
I (451) chair_nfc: Si522A 版本寄存器 0x37 = 0x92（SPI 通信正常）
I (521) si522a_acd: 校准命中: GSN=1 K=0x2F G=0x7B (TR 组 1)
I (674) si522a_acd: ACD 校准完成: GSN=1 K=0x2F 参考场强 C=0x6B（采样 6A 6A 6C 6C 6C 6D）
I (730) si522a_acd: 已进入 ACD: GSN=1 K=0x2F C=0x6B，轮询间隔 200ms，等待卡片靠近...
I (10750) chair_nfc: ACD 等待中: IRQ(GPIO7)=1, 累计触发 0 次, 把卡靠近天线即可
...
I (xxxxx) chair_nfc: ACD 中断 #1（kind=1）-> 退出 ACD，进入读卡
I (xxxxx) chair_nfc: 读卡成功: UID=6A 2B 89 A5 SAK=0x08 类型=MIFARE 1KB
```

## 5. ACD 实现要点（移植自 ST STM32F030 demo + 《ACD初始化代码解析 V0.01》）

- 隐藏寄存器：写 `0x20 = (idx<<2)|0x40` 选中 0F_A…0F_P，再读写 `0x0F`；用完写 `0x20=0x00`
  复位，否则读 `0x37` 会得到 `0xB2` 而不是 `0x92`。
- 自动校准：GSN 1~14 × TR 三档 × K 8 档，找 0F_G 落在 `[0x50,0x7F)` 且连续 5 次稳定的组合；
  再以命中参数采 6 次，去掉最大最小取中间 4 个平均作为参考场强 C。
- 进入 ACD：清 DivIrq 0x60 → 0F_J=0x55 → A=0x02(200ms) / B=0x88 / C=C / D=0x10 / H=0xFF /
  I=0x00 / K=K / M=0x01 / O=0x0A → ComIEn=0x80、DivIEn=0xE0 → 0F_J=0x44 → CommandReg=0xB0。
- 中断：DivIrq bit6(0x40)=ACD 检测到卡；bit5(0x20)=ACD 看门狗超时；读后写回对应位清除。
- 退出 ACD：CommandReg=0x00；然后**必须重新配置完整 Reader 时序寄存器**
  （T_MODE=0x80、T_PRESCALER=0xA9、T_RELOAD=0x03E8、MOD_WIDTH=0x26 等，见
  `si522a_reader_config_a()`），否则收发定时器重装值为 0，有卡也会立刻超时读不到 UID。
- 干扰抑制：连续 2 次"ACD 触发但读不到 UID"时，用当前实际场强重新设置 C 基准。

## 6. 已知限制 / 后续阶段

- 目前主循环每 20ms 轮询一次 IRQ 引脚与 DivIrq 寄存器；**电池阶段**要改成 GPIO 中断 +
  `esp_sleep_enable_gpio_wakeup()` + 深睡，ACD 中断作为唤醒源（深睡电流目标 ≤25uA）。
- ACD 校准在每次开机时执行，环境（金属/人体/外壳）变化较大时可增加手动触发重校准。
- 本阶段只读卡号；M1 块读写、人员绑定（NFC/BLE）后续接入 `binding_flow.c`。
- 量产 P101 无 RST 脚时把 `BOARD_NFC_RST_GPIO` 改 `-1`，驱动自动退化为软复位。

## 7. 联网骨架（Wi-Fi / NTP / MQTT，2026-11-17）

本阶段目标：把"Wi-Fi 连上 -> NTP 对时 -> MQTT 连 broker -> 按契约上报 status/event"
的通道打通；TLS、cmd/cfg 业务处理、NVS 离线队列留到平台信息到位后补。

### 7.1 目录与职责

| 文件 | 职责 |
|---|---|
| `main/connectivity/wifi_manager.c` | STA 连接、掉线重连、RSSI 查询；凭据还是占位符时直接跳过 |
| `main/connectivity/time_sync.c` | SNTP 对时；未同步时用"基准时间 + uptime"兜底，保证 ts 单调 |
| `main/connectivity/chair_mqtt.c` | esp-mqtt 客户端：URI/client_id/LWT、订阅 `v1/sc01/{dev}/cmd` 与 `/cfg`、publish 接口 |
| `main/services/chair_report.c` | 按契约组 status/event/alarm JSON；联网直接发，离线入队（32 条），`report_flush()` 补发 |

主题（契约 v1.0）：`v1/sc01/{dev}/status`（retain）、`/event`、`/alarm` 上行；
`/cmd`、`/cfg` 下行；{dev} = `SC01-` + Wi-Fi STA MAC（实机 `SC01-9CCC01612C48`）。

### 7.2 需要填的配置（`main/board/board_config.h`）

```c
#define BOARD_WIFI_SSID             "YOUR_WIFI_SSID"      /* TODO: 台架 Wi-Fi（2.4GHz） */
#define BOARD_WIFI_PASSWORD         "YOUR_WIFI_PASSWORD"  /* TODO */
#define BOARD_MQTT_BROKER_URI       "mqtt://broker.emqx.io:1883"  /* 或 mqtt://PC_IP:1883 */
```

- ESP32-C3 只支持 **2.4GHz** Wi-Fi，5GHz SSID 连不上
- 公测 broker：`mqtt://broker.emqx.io:1883`（本机 Test-NetConnection 已通）
- 本地 mosquitto：`mqtt://<PC 局域网 IP>:1883`，需先装 mosquitto 并允许 1883 入站
- 平台 TLS：`mqtts://<host>:8883` + CA 证书 + 一机一密（`BOARD_MQTT_USERNAME/PASSWORD`），后续补

### 7.3 预期串口日志（联网成功）

```
I (xxx) wifi: 获取 IP: 192.168.x.x
I (xxx) time: SNTP 已启动: ntp.aliyun.com（等待同步...）
I (xxx) mqtt: MQTT 启动: uri=mqtt://broker.emqx.io:1883 dev=SC01-9CCC01612C48
I (xxx) mqtt: MQTT 已连接（client_id=chair-alarm-SC01-9CCC01612C48）
I (xxx) mqtt: 已订阅 v1/sc01/SC01-9CCC01612C48/cmd 与 /cfg（QoS1）
I (xxx) report: [MQTT-TX] v1/sc01/SC01-9CCC01612C48/status {"ts":...,"state":"vacant",...}
I (xxx) chair_nfc: 【坐下】SIT_DOWN（...）
I (xxx) report: [MQTT-TX] v1/sc01/SC01-9CCC01612C48/status {... "state":"occupied" ...}
```

### 7.4 已知限制

- 未接 TLS / 未做一机一密：只够台架连通性验证
- 下行 `/cmd`、`/cfg` 目前只打印，不做参数应用与 cmd_ack
- 离线队列是 32 条内存队列（生产要求 ≥1000 条 NVS 环形队列，报警优先）
- 心跳 `BOARD_MQTT_HEARTBEAT_S=300`，台架上想快点看到可临时改 30

## 6. 蜂鸣器（需求文档 v2.1 / 3.7 节）

| 项 | 值 / 行为 |
| --- | --- |
| 引脚 | `BOARD_BUZZER_GPIO` = **GPIO5**，`BOARD_BUZZER_ACTIVE_LOW` = 1 |
| 模块 | 默认有源（`BOARD_BUZZER_PASSIVE 0`）；无源改 1，走 LEDC 2.7 kHz |
| 上电 | init 先把脚写成静音电平再设成输出 → 复位不响 |
| L1 / L2 / L3 | 3 s 一短鸣 / 1.5 s 双短鸣 / 500 ms 响停连续 |
| 久坐提醒 | 有人且无报警时，每满 10 min 三短鸣（`occupied_total_s` 驱动，掉电重算） |
| 降频 | 连响 5 min 后改为每 30 s 一短鸣，直到确认/回座 |
| 刷卡 | `seat_fsm_confirm` → `buzzer_stop()`，≤200 ms 静音（不等 50 ms 节拍） |
| 试鸣 | BLE `B` 或 `B<毫秒>` → `OK:BUZ`；50..3000 ms |
| 状态位 | `Q` 状态串第 11 段 `buz`：1=正在鸣叫/试鸣，0=静音 |

实现：`main/services/buzzer.c` 用**独立的 50 ms esp_timer** 推进节奏，不挂在 200 ms 主循环上——
开 Wi-Fi、OTA、读卡都不会把报警音卡断或拉长。节奏表 `{响 ms, 停 ms, 重复次数}`，
临界区里只改 `want_on`，GPIO/LEDC 写操作放在临界区外。

## 8. MQTT 事件上报 + 按需 Wi-Fi（通信协议 1 页版 v1.1，2026-11-20）

> 第 7 节是更早的骨架记录（`chair_mqtt.c` 那版没落地），现在以本节为准。

**为什么改**：原来 `chair_http.c` 常连 Wi-Fi 每 60 s 打一次 HTTP，射频 24 h 待机约
**60 mAh/天**；改成"有东西要发才开网"后约 **4 mAh/天**（心跳 10 min）。HTTP 只留 OTA。

| 项 | 值 |
| --- | --- |
| 通道 | MQTT 3.1.1 over **TLS 8883**（`mqtts://`，写 `mqtt://` 直接不开窗口） |
| Topic | `chair/{org}/{dev}/` 下 `evt`(QoS1) / `hb`(QoS0) / `state`(QoS1 retained + LWT) / `cmd` / `ack` |
| 身份 | `username=clientId=设备编号`；`password=Base64(HMAC-SHA256(BOARD_DEVICE_SECRET, 设备编号))` |
| 事件 | payload 里的 `event` / `detail` 都是**中文人话**（"坐下" / "人起身离开，本次坐了 1 分 12 秒"…）；`seq` 仅供去重，`level` 形如 `L2` |
| 断网 | 事件进 `event_store` 分区（896 KB）的环形队列，**200 条**，满则丢最旧；补发保留原 `ts`，`seq` 掉电保存去重 |
| 开窗策略 | 报警类立刻开（≤3 s）；普通事件攒 45 s 合并；心跳 600 s；失败 3→6→12→24→48→60 s 退避 |
| 现场验证 | BLE 命令 `M` → 立刻开一次窗口，回 `OK:MQ`（没配 broker 回 `ERR:OFF`） |
| 配网扫描 | BLE 命令 `L` → 设备扫一遍 2.4 GHz，回 `OK:LS,<条数>`；再发 `L<序号>` 逐条取 `OK:AP,<序号>,<RSSI>,<是否加密>,<SSID>`（最多 20 条，SSID 按 UTF-8 截断到 40 字节） |
| `Q` 状态串 | 结构不变（11 段）；`wifi` 段语义改为"**最近一次联网成功**"，因为平时射频是关的 |

**四类消息长相**（2026-11-20 起全部改成人话）：

```json
// chair/yz2026/5662542512/state   (retained)
{"设备":"5662542512","时间":"2026-11-20 12:31:07","事件":"状态快照",
 "说明":"正在报警：离座未归，级别 L2，还没人处理","状态":"报警","级别":"L2",
 "报警":"离座未归","待上传":0,"在线":true,"固件":"0.2.8"}

// chair/yz2026/5662542512/evt
{"设备":"5662542512","时间":"2026-11-20 12:34:19","事件":"报警解除",
 "说明":"护工已到现场刷卡解除报警（这次共 5 分 12 秒）","时长":"5 分 12 秒",
 "状态":"空闲","级别":"L0","序号":9,"时间准":true,"固件":"0.2.8"}

// chair/yz2026/5662542512/hb
{"设备":"5662542512","时间":"2026-11-20 12:40:00","事件":"心跳",
 "说明":"设备在线，Wi-Fi 信号 -34 dBm，还有 0 条没上传，已连续运行 40 分钟","固件":"0.2.8"}

// chair/yz2026/5662542512/ack
{"设备":"5662542512","时间":"2026-11-20 12:41:10","事件":"指令回执",
 "指令ID":"abc123","成功":true,"说明":"已执行，状态已重新上报"}
```

`time` 是**东八区、已校时**的本地时间；没校到时写「时间未校准」（绝不拿 2026-11-03 的兜底时间去糊弄人）。

**要填的配置**（`main/board/board_config.h`）：

```c
#define BOARD_MQTT_URI   "mqtts://broker.example.com:8883"   /* 机构自己的 broker */
#define BOARD_MQTT_ORG   "ORG001"                            /* 机构标识，进 topic 前缀 */
```

URI 还是占位符（含 `BROKER_HOST`）时，固件**不会开网**，只把事件攒在本地队列里，
串口会打一行 `BOARD_MQTT_URI 还是占位符…`——这样台架上不会每 45 s 白开一次网、
也不会因为 DNS 失败一直抖 BLE。

**实现**：`main/services/mqtt_report.c`（队列/窗口/客户端）+ `wifi_manager.c`
（驱动只 init 一次，之后纯 `esp_wifi_start/stop`）。
窗口流程：拿网络租约 → 等 IP → 必要时 NTP 校时 → 连 broker → `state` 快照 →
补发积压 → 心跳 → 断连 → 归还租约 → 冷却 3 s。

**网络租约（BUG-22，0.2.8）**：按需 Wi-Fi 有**两个使用者**——MQTT 上报窗口和 OTA
升级任务。以前 OTA 只判断 `wifi_manager_is_connected()`，正好撞进 MQTT 窗口里通过，
窗口一关射频下电，HTTPS 的 `getaddrinfo()` 立刻返回 `202`（lwIP `EAI_FAIL`，等于没有
网卡），版本查询永远失败、远程升级形同废掉。现在改成引用计数：
`wifi_manager_acquire()` / `wifi_manager_release()`，持有数归零才真正
`esp_wifi_stop()`。OTA 自己拿租约 → 等 IP（8 s）→ 没校时就校时（≤15 s）→ 查版本 →
下载（全程保持联网）→ 归还；报警窗口与 OTA 互不打断。串口可看到
`网络租约：取得/释放（持有 N）`、`OTA 取得网络（租约，持有 1）`。

**已知代价（已写进验收）**：①后台"在线"= 最近一次心跳成功，判离线要放到 3×心跳；
②下行指令只在上线窗口送达，要立刻生效的操作走 BLE；③开网瞬间 BLE 广播会抖一下（C3 单射频）。
### 8.1 同一时刻只允许一条 TLS（BUG-23）

C3 只有约 320 KB 堆，一条 mbedTLS 会话在旧配置下要 16 KB(IN)+4 KB(OUT)+握手上下文 ≈ 20 KB。
按需 Wi-Fi 上线后 MQTT 窗口和 HTTP 后台任务会同时连，两条会话一起 `mbedtls_ssl_setup()` 就会
`-0x7F00`（`MBEDTLS_ERR_SSL_ALLOC_FAILED`），结果是上报和 OTA 全部连不上、日志刷屏。

现在有三道闸：

1. HTTP 后台任务（worker / poll / flush）在 `chair_http_suspend()` 或被占用
   （`wifi_manager_net_busy()`，即 MQTT 窗口、OTA 升级期间）时一律不动；
   状态由窗口尾部 `chair_http_report_now()` 同步发一条，发完顺手把队列里同状态的历史项清掉；
2. `cfg.network.disable_auto_reconnect = true`：窗口是我们自己开关的，不许 esp-mqtt 在窗口外偷偷重连；
3. 租约互斥：OTA 见 `wifi_manager_lease_count() > 0` 先等 60 s；MQTT 见别人持租约本窗口不开。

`sdkconfig` 里 `CONFIG_MBEDTLS_DYNAMIC_BUFFER=y`（TLS 收发缓冲按需分配、用完释放），
Wi-Fi 静态 RX 10→6、动态 RX 32→16、BA 窗口 6→4，腾出十几 KB。
注意 `MBEDTLS_DYNAMIC_BUFFER` 与 `MBEDTLS_SSL_VARIABLE_BUFFER_LENGTH` 互斥，只能开一个。

窗口日志现在带堆水位，方便以后定位：
`开网窗口：待发 3 条，心跳未到（空闲堆 41234，最大块 28672）`
