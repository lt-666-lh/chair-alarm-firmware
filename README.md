# 起坐报警器固件

给 2026-12-21 那版起坐报警板写的板端固件。主控是 ESP32-C3，ESP-IDF v5.5.6。板子上挂了一片 FSR 薄膜压力传感器、一颗 Si522A 读卡芯片、一个有源蜂鸣器，外加几个按键。

平时椅子上有人就压着，人走了之后压力掉下去；如果离座超过 180 秒还没回来，或者一直坐着超过 120 分钟没动弹，就报警。报警没人处理的话每 180 秒升一级（一级 → 二级 → 三级）。护工刷一下卡就能消音，离线的时候按一下 SW1 可以直接呼配套的手表（ESP32-S3-Touch-AMOLED-2.06 那款，另一个仓）。

代码和文档是边做边改的，参数以 `main/` 里的代码为准。有些早期的方案（比如 chair_mqtt.c 那版联网骨架）后来没落地就删掉了，git 历史里还翻得到。

## 引脚和接线

| 功能 | 引脚 | 说明 |
|---|---|---|
| 主控 | ESP32-C3 | 4MB Flash，160MHz，ESP-IDF v5.5.6 |
| 读卡芯片 | Si522A | SPI Mode 0，8bit MSB，250kHz |
| NFC SCK / MOSI / MISO | GPIO7 / GPIO19 / GPIO10 | |
| NFC CSN / IRQ / RST | GPIO6 / GPIO1 / GPIO8 | 下载复位时 GPIO8（RST）需要为高 |
| 压力传感器 ADC | GPIO4（ADC1_CH4） | 5Hz 采样，每次切换后等 30ms |
| 压力传感器供电 | GPIO18 | 低电平有效 |
| 压力传感器 PRS_IRQ | GPIO5 | 预留，没用到 |
| 电池电压分压 | GPIO0（ADC1_CH0） | R6、R14 两个 100kΩ |
| 有源蜂鸣器 | GPIO2 | 低电平驱动 Q4 |
| 按键 SW1 / SW2 / SW3 | GPIO3 / EN / GPIO9 | SW1 为输入 |
| 串口 | UART0，115200 | |
| USB1 | D+ GPIO20（RX）、D- GPIO21（TX） | 接 3.3V USB 转串口 |

所有引脚定义都在 `main/board/board_config.h`，丝印和表里是对得上的。

几个容易搞混的地方：

- **USB1 只做串口下载用**。电池供电的时候，按住 SW3，按下并释放 SW2，再松开 SW3，板子才进下载模式；只插 USB1 不会给电池那侧供电。
- **上电后先看串口**。Si522A 初始化成功会打印版本和 N9030 相关日志，比如 `0x37=0x92`、`GSN=1 K=0x2F G=0x7B`、`C=0x6B` 这种；ACD 起来之后是每 200ms 一轮轮询。
- 校准前先量一下实际电池电压，再分别记下人坐着和离开时的压力读数。压力换算按 3.3V 供电估的，里面含了 R5 47kΩ 和 Q3 基极那一路，不放心就自己拿表对一下。
- 待机功耗要把下载器拔了在电池那侧量，分几个阶段看。

## 编译、烧录

构建路径必须是纯 ASCII。原因挺蠢的：esp-idf 里链接阶段要调 `riscv32-esp-elf-objdump-xespv2p2.exe` 处理 ldgen 的输出，路径里带中文它会乱码然后构建失败。真实目录是 `D:\chair-alarm\firmware`，`D:\起做报警项目\firmware` 只是一个 junction。

仓库自带的 `build.ps1`：

```powershell
.\build.ps1                # 只编译
.\build.ps1 -Flash         # 编译并烧录，默认 COM7
.\build.ps1 -Monitor       # 编译并打开串口监视器
```

不想用脚本就手动：

```powershell
$env:IDF_PATH = 'D:\ESP-IDF\v5.5.6\esp-idf'
$env:IDF_TOOLS_PATH = 'D:\ESP-IDF\Espressif'
$env:IDF_TARGET = 'esp32c3'
$env:PYTHONUTF8 = '1'
. 'D:\ESP-IDF\v5.5.6\esp-idf\export.ps1'
cd D:\chair-alarm\firmware
idf.py --no-ccache build
idf.py -p COM7 flash monitor
```

`-Monitor` 会顺带烧录然后开监视器，`Ctrl+]` 退出。

## 目录

```
firmware/
├── CMakeLists.txt
├── sdkconfig.defaults
├── partitions.csv          # nvs / otadata / phy_init / identity / ota_0 / ota_1 / event_store
├── version.txt
├── build.ps1  release.cmd  release.ps1
├── production/             # ChairStation：产线配置工具（站点端、面板、测试）
├── production_dist/        # 打好的 zip 和 SW1 联调说明
├── tests/                  # test_sw1.py、test_sleep.py
└── main/
    ├── app_main.c
    ├── board/              # board_config.h 是引脚唯一来源
    ├── connectivity/       # ble_broadcaster / ble_config / wifi_manager / ota_updater / time_sync / watch_udp
    ├── domain/             # seat_state_machine.c
    ├── drivers/
    │   ├── nfc_si522a/     # si522a.c（SPI + ISO14443A）、si522a_acd.c
    │   ├── pressure/       # pressure_fsr.c
    │   └── battery/        # battery_adc.c
    ├── power/              # wake_manager.c
    └── services/           # buzzer / chair_http / chair_report / mqtt_report / nfc_identity / app_config
```

## 串口能看到什么

正常开机大概是这个样：

```
I (301) chair_nfc: ==== 起坐报警器固件 - NFC/ACD 部分（ESP32-C3 + Si522A）====
I (451) chair_nfc: Si522A 版本寄存器 0x37 = 0x92（SPI 通信正常）
I (521) si522a_acd: 校准命中: GSN=1 K=0x2F G=0x7B (TR 组 1)
I (674) si522a_acd: ACD 校准完成: GSN=1 K=0x2F 参考场强 C=0x6B（采样 6A 6A 6C 6C 6C 6D）
I (730) si522a_acd: 已进入 ACD: GSN=1 K=0x2F C=0x6B，轮询间隔 200ms，等待卡片靠近...
I (10750) chair_nfc: ACD 等待中: IRQ(GPIO1)=1, 累计触发 0 次, 把卡靠近天线即可
...
I (xxxxx) chair_nfc: ACD 中断 #1（kind=1）-> 退出 ACD，进入读卡
I (xxxxx) chair_nfc: 读卡成功: UID=6A 2B 89 A5 SAK=0x08 类型=MIFARE 1KB
```

`0x37=0x92` 是 Si522A 的版本寄存器，读到 0xB2 一般是隐藏寄存器的复位没做对。校准值跟板子和周围环境有关，换个外壳数字可能就不一样，正常。

## NFC：Si522A 的 ACD 低功耗寻卡

读卡用的是 Si522A 的 ACD（Auto Card Detection，自动寻卡）模式，不是一直轮询，这样待机电流能下来。几个关键点：

- 隐藏寄存器里配 ACD 的触发阈值和参考值，上电要做一次自动校准（AutoCalibration）。
- 进入 ACD 前先清中断、拉高 IRQ，芯片检测到场就通过 IRQ 拉低中断脚叫醒 C3，C3 再去正常寻卡读 UID。
- 退出 ACD 有专门的命令序列，读卡完再切回去。
- 环境有干扰时（比如别的读卡器、金属椅子）可以调阈值，或者直接从 ACD 退出来用普通轮询。

细节都在 `main/drivers/nfc_si522a/si522a_acd.c`，寄存器那串魔数是从手册和 Si522 的参考代码里抠出来的。

## 蜂鸣器

驱动在 `main/services/buzzer.c`。默认按有源蜂鸣器做（GPIO2 拉低响）；换无源的话把 `BOARD_BUZZER_PASSIVE` 改成 1，走 LEDC，2.7kHz。

| 场景 | 节奏 |
|---|---|
| 一级报警 | 响 3 秒，短鸣 |
| 二级报警 | 每 1.5 秒两声短鸣 |
| 三级报警 | 每 500ms 响一下停一下 |
| 久坐（未到报警） | 每 10 分钟三声短鸣 |
| 报警一直没人处理 | 连响 5 分钟后改成每 30 秒一声短鸣 |
| 刷卡 | 200ms 内静音 |
| BLE 命令 `B` 或 `B<毫秒>` | 试鸣 50~3000ms，回 `OK:BUZ` |

`Q` 状态串第 11 段 `buz` 表示当前是否在响（1 响着，0 静音）。节奏是单独的 50ms esp_timer 推进的，不挂在 200ms 主循环上，免得开 Wi-Fi、OTA、读卡的时候把报警音卡断；临界区里只改 `want_on`，GPIO/LEDC 的写操作放在外面。

## 联网和上报

### 现在是怎么发的

网络不是常连的。以前试过一直挂着 Wi-Fi + HTTP 轮询，一天下来 60mAh，电池扛不住；改成按需开窗之后一天 4mAh 左右（心跳 10 分钟一次）。流程是 `main/services/wifi_manager.c` 管租约和开窗，`main/services/mqtt_report.c` 负责 MQTT，`chair_http.c` 是老的 HTTP 上报。

- MQTT 3.1.1，走 TLS 8883。
- Topic 前缀 `chair/{org}/{dev}/`：
  - `evt`：报警事件，QoS1
  - `hb`：心跳，QoS0
  - `state`：在线上报，QoS1 + retained + LWT（遗嘱是一条在线的 state）
  - `cmd` / `ack`：下行指令和应答
- 用户名和 clientId 都是设备编号。密码是 `Base64(HMAC-SHA256(BOARD_DEVICE_SECRET, 设备编号))`，也就是拿设备自己的 ID 去做一次 HMAC。
- 事件 payload 是人话加一段 JSON，人话给后台直接展示用。JSON 大概长这样：

```json
{"type":"leave_alarm","level":1,"seq":42,"leave_s":180,"time":"2026-12-09T14:32:01+08:00","battery":87,"rssi":-63}
```

心跳就是 `{"battery":87,"rssi":-63,"uptime":123456}` 这种。时间统一东八区。

- 断网的时候不能丢事件：`main/services/mqtt_report.c` 里有个 896KB 的环形事件库（NVS 的 `event_store` 分区，跟主 nvs 分开，免得把配网参数挤掉），能存 200 条，联网窗口打开时按顺序补发。`chair_report.c` 现在只剩设备编号这类静态信息，不上报。
- 开窗策略：报警立即开（3 秒内发出去）；普通事件攒 45 秒一起发；心跳 600 秒一次；连不上按 3 → 6 → 12 → 24 → 48 → 60 秒退避。
- 给配网和调试留了 BLE 命令：
  - `M`：立刻开一次联网窗口，回 `OK:MQ`；失败 `ERR:OFF`
  - `L`：扫一遍周围 Wi-Fi，回 `OK:LS,<条数>`，最多 20 条；之后 `L<序号>` 逐条取，回 `OK:AP,<序号>,<RSSI>,<加密>,<SSID>`（SSID 截 40 字节）
  - `Q`：状态串，第 11 段是蜂鸣器状态，wifi 段显示最近一次联网成功的结果

要让 MQTT 真正工作，得在 `board_config.h` 里填 `BOARD_MQTT_URI` 和 `BOARD_MQTT_ORG`。URI 还是占位符（里面带 `BROKER_HOST` 字样）的时候整个联网逻辑不启动，本地调试正合适。

### 同一时刻只留一条 TLS（BUG-23）

C3 的堆总共 320KB 左右，一次 TLS 会话 mbedtls 要吃掉约 20KB。OTA 和 MQTT 同时去 setup TLS 会直接返回 `-0x7F00`（MBEDTLS_ERR_SSL_ALLOC_FAILED）。

现在有三道闸：`chair_http_suspend()`、`wifi_manager_net_busy()`、`disable_auto_reconnect = true`，再加租约互斥——OTA 看到 `lease_count > 0` 就等 60 秒。编译配置里 `CONFIG_MBEDTLS_DYNAMIC_BUFFER=y` 和 `SSL_VARIABLE_BUFFER_LENGTH` 是互斥的，只能开前者。Wi-Fi 静态 RX 缓冲从 10 降到 6，动态 RX 32 → 16，BA 窗口 6 → 4。

### 网络租约（BUG-22）

早先多个模块各自 `esp_wifi_start()`，谁先关谁后关完全乱套。现在统一走 `wifi_manager_acquire()` / `wifi_manager_release()` 引用计数，窗口内其它模块要联网就拿租约，发完还回去，计数归零才真正断链、冷却 3 秒。OTA 等 IP 8 秒、校时等 15 秒，都算在租约里。

代价说清楚：

1. 后台看到“离线”其实是最近一次心跳没成功，判离线靠 3 倍心跳间隔。
2. 下行指令只在上线窗口里送达，所以远程指令主要还是走 BLE。
3. 开网那一瞬间 BLE 广播会抖一下。

## 身份和生产配置

从 v0.3.5 开始板卡多了个小分区 `identity`（`partitions.csv` 里偏移 `0x12000`、大小 `0x1000`、只读）。它其实是个 NVS 分区，namespace 叫 `device`，里面两个 key：`number`（设备编号，纯数字）和 `secret`（上报签名用的密钥）。这两个是生产工具成对写进去的，固件只读，不会从旧配置或者默认值回退；BLE 那边想改身份会直接回 `ERR:IDENTITY`。

配套的生产配置工具在 `production/` 下（`station.py` / `panel.py` / `test_station.py`），打包好的 zip 放在 `production_dist/`，最新是 0.3.5。SW1 两个手势记一下：

- 短按松手：主动呼叫手表（`watch_udp.c` 走 UDP 发 `CA1` 的 type 3，手表点确认后回 ACK）
- 长按 5 秒：打开配网/配置窗口

`tests/` 下是 SW1 和低功耗相关的测试脚本。版本号看 `version.txt`。

## 一些注意

- `board_config.h` 里有个台架用的 Wi-Fi 热点密码（`BOARD_WIFI_BENCH` 打开时才编译进去），默认是 0，但密码那行还留在源码里。仓库是公开的，介意的话建议换个密码或者干脆删掉。
- `identity` 分区里 `secret` 是明文存的（NVS 本身没加密），所以烧录工位和二进制要管好，别往外发整片镜像。
- 改过 `partitions.csv` 之后老固件读不到 identity，产线和固件版本得对得上。
- NFC 目前只拿 UID，M1 扇区内容没读写；护工卡白名单存在主 NVS 的 `nfcid` 里，存的是哈希不是明文卡号，绑定流程 `binding_flow.c` 还没接。
- ACD 校准每次开机做一次，换外壳或者椅子附近金属多的话读数会漂，必要时手动重校准。
