/**
 * board_config.h - 起坐报警器参考板板级配置（唯一引脚事实来源）
 *
 * 依据: 《起坐报警器原理图说明（引脚校正版）》SC-CHAIR-HW-001 V1.0
 *       《起坐报警器软件依赖与工程路径说明》SC-CHAIR-SW-001 V1.0 第 4 章
 *
 * 注意:
 *  - 量产板不得把 GPIO9(BOOT) 作为压力输入（本方案不使用任何按键）。
 *  - 参考板 P101 为 4x2 排针，只有 VCC/GND/SPI/IRQ，没有独立复位脚。
 *    当前试验底板用的 Si522A 模块 RST 接到 GPIO0（模块自带的 8 针接口），
 *    量产板如把 P101.7 改为模块复位，请把 BOARD_NFC_RST_GPIO 改成对应 GPIO。
 *  - 参考板没有电池电压采样通路，battery_source 必须为 UNSUPPORTED（TC-22）。
 */
#ifndef BOARD_CONFIG_H
#define BOARD_CONFIG_H

#include <stdbool.h>
#include <stdint.h>

#include "hal/adc_types.h"   /* ADC_UNIT_1 / ADC_CHANNEL_4 等类型定义 */

/* ======================== 板级标识 ======================== */
#define BOARD_NAME                  "chair-alarm-ref-v1.0"
#define BOARD_TARGET_CHIP           "ESP32-C3"

/* ======================== 设备标识 / 上报（SC-01 契约 v1.0） ============== */
#define BOARD_DEVICE_ID_PREFIX      "SC01"      /* 设备 ID 前缀，后面拼 Wi-Fi STA MAC */
#define BOARD_FW_VERSION            "0.3.2"
#define BOARD_SEAT_ZONE             "A-3F-305" /* 台架座位标识 */
#define BOARD_SEAT_BED              "1"

/* ======================== P0 业务参数（需求 v0.5） ======================== */
/* 台架测试设备：编号/密钥来自 Postman 测试用例；量产由平台分配、出厂写 NVS，不编进源码 */
#define BOARD_EQUIPMENT_NUMBER      "5662542512"
#define BOARD_DEVICE_SECRET         "5YwxZiGnBZ0WsefzqEy_JMoA2eZECHfkT8n3LFYRQQY" /* 平台分配（2026-11-20 更新） */
/* 机构系统开放接口（base 含网关前缀；签名用业务路径 BOARD_HTTP_SIGN_PATH）
 * 两条通道分工（2026-11-20 修正）：
 *   - MQTT  = 事件流/报警推送（chair/{org}/{dev}/…）
 *   - HTTP  = **平台后台查数据唯一来源**（压力检测设备列表的 设备状态/在线状态/电量）
 *             + 版本查询 + 下包
 * 按需 Wi-Fi：平时射频下电，MQTT 上报窗口 acquire/release 网络租约开窗，HTTP 在窗口内发。 */
#define BOARD_ENABLE_HTTP_REPORT    1
#define BOARD_HTTP_BASE_URL         "https://org-mange-new.njapld.com/api/admin"
#define BOARD_HTTP_SIGN_PATH        "/fbEquipmentPressure/status"
#define BOARD_HTTP_TIMEOUT_MS       10000
#define BOARD_HTTP_HEARTBEAT_S      60      /* 在线心跳（presenceStatus + connectStatus） */
#define BOARD_HTTP_MIN_INTERVAL_S   60      /* 两次上报最小间隔：状态变化合并，防止后台压力过大 */

/* ======================== OTA 远程升级（P1） ======================== */
/* 版本查询接口：GET {BOARD_HTTP_BASE_URL}{BOARD_OTA_URL_PATH}?equipmentNumber={设备编号}
 * 2026-11-26 平台调整：必须带 equipmentNumber 查询参数，凭它定位这台设备的最新版本。
 * 签名路径不含 /api/admin、也不含 query（与上报接口同一套规则，canonical 只拼业务路径）。
 * 若返回 40102（签名错）而其它接口正常，说明平台把 query 也纳入了签名，
 * 再把 "?equipmentNumber=..." 拼进 ota_updater.c 的 canonical。
 * 响应取 data.version / data.downloadUrl。 */
#define BOARD_ENABLE_OTA            1
#define BOARD_OTA_URL_PATH          "/fbEquipmentPressureVersion/current"
#define BOARD_OTA_SIGN_PATH         "/fbEquipmentPressureVersion/current"
#define BOARD_OTA_TIMEOUT_MS        15000
#define BOARD_OTA_FIRST_DELAY_S     60          /* 上电后等 60 秒（等联网+对时）再查 */
#define BOARD_OTA_CHECK_INTERVAL_S  (6 * 3600)  /* 之后每 6 小时查一次 */
/* 报警 / 久坐 / 绑定参数（v0.5 评审结论） */
#define BOARD_LEAVE_ALARM_S         180     /* 离座未归超时 3 min（可配 10~600） */
#define BOARD_SEDENTARY_MIN         60     /* 久坐 60 min（可配 30~240） */
#define BOARD_ALARM_ESCALATE_S      180     /* 无确认每 3 min 升级一级 L1->L3 */
#define BOARD_ALARM_REARM_AFTER_CONFIRM_S 600  /* 刷卡确认后仍无人回座：10 min 后二次报警（BUG-03） */
#define BOARD_BINDING_TIMEOUT_S     300     /* 绑定模式 300 s 超时 */
/* BLE 广播（需求文档附录 B） */
#define BOARD_ENABLE_BLE            1
#define BOARD_BLE_ADV_INTERVAL_MS   1000
#define BOARD_BLE_NAME_PREFIX       "智能终端"
#define BOARD_FW_VERSION_NIBBLE     0x02    /* 0.2 -> 高4位主、低4位次 = 0x02 */

/* ======================== 联网（Wi-Fi / NTP，台架占位） ==================
 * 台架先用公测 broker 验证连通；正式联调换平台地址 + TLS(8883) + 一机一密/证书。
 * 生产固件不要把 Wi-Fi 密码编进镜像，改配网 + NVS 加密保存。
 */
#define BOARD_ENABLE_NETWORK        1
/* 台架/公测开关：
 *   1 = 编入台架 Wi-Fi（APLID），烧完就能直接联网调试；
 *   0 = 不写死任何 Wi-Fi，出厂停在「未配置」，必须用 App 配网写入（公测/量产用这个）。
 * 注意：这两个宏只是「NVS 里没有值时」的出厂默认值。板子一旦配过网，
 *       NVS 里的 SSID/密码优先，改这里的值不会影响它，要清就发 C 命令或擦 NVS。 */
#define BOARD_WIFI_BENCH            0

#if BOARD_WIFI_BENCH
#define BOARD_WIFI_SSID             "APLID"              /* 台架 Wi-Fi（2.4GHz） */
#define BOARD_WIFI_PASSWORD         "Aplid@2025"          /* 台架 Wi-Fi 密码（不要带进量产固件） */
#else
#define BOARD_WIFI_SSID             ""                    /* 公测：现场配网，不写死 */
#define BOARD_WIFI_PASSWORD         ""
#endif
#define BOARD_WIFI_MAX_RETRY        5
#define BOARD_NTP_SERVER            "ntp.aliyun.com"
#define BOARD_TIMEZONE              "CST-8"

/* ============ MQTT 上报 + 按需 Wi-Fi（需求：通信协议 1 页版 v1.1） ============
 * 原则：Wi-Fi 平时关着（esp_wifi_stop，射频不供电），有东西要发才开一个窗口：
 *   1) 报警类事件       -> 立刻开，不等合并窗口（目标 ≤3 s 到后台）
 *   2) 普通事件(坐/起)  -> 攒 NET_BATCH_S 秒合并成一次连接
 *   3) 心跳             -> 每 NET_HEARTBEAT_S 秒醒一次，一发即关
 * 一次窗口里把「状态快照 + 积压事件 + 心跳」全发完，再 disconnect + 关射频。
 *
 * BOARD_MQTT_URI 里的 BROKER_HOST 要换成机构自己的 broker（8883 + TLS）。
 * 用户名 = 设备编号，密码 = Base64(HMAC-SHA256(BOARD_DEVICE_SECRET, 设备编号))，
 * 复用上报签名那把密钥，一机一密、不落明文。
 * 明文 1883 不要用：默认这版只接受 mqtts://，uri 写 mqtt:// 会直接不开窗口。 */
#define BOARD_ENABLE_MQTT_USER_REPORT 1
#ifndef BOARD_MQTT_URI
#define BOARD_MQTT_URI              "mqtts://broker.emqx.io:8883"   /* 公测 broker，验证用；正式换机构自己的 */
#endif
#ifndef BOARD_MQTT_ORG
#define BOARD_MQTT_ORG              "yz2026"      /* 公测 broker 上别人也能订阅，用一个别人猜不到的前缀 */
#endif
#define BOARD_MQTT_KEEPALIVE_S      30
#define BOARD_MQTT_CONNECT_TIMEOUT  8000          /* 单个窗口里等 TLS+CONNACK 的上限 */
#define BOARD_MQTT_ACK_TIMEOUT_MS   3000          /* 等 PUBACK 的上限，超时就下次补发 */
#define BOARD_NET_BATCH_S           45            /* 普通事件合并窗口 */
#define BOARD_NET_HEARTBEAT_S       600           /* 心跳周期（也是最大离线判定基数） */
#define BOARD_NET_COOLDOWN_MS       3000          /* 窗口发完后的冷却，避免抖动反复开局 */
/* 开网后等 DHCP 的上限。手机热点 4~15 s 才给地址，8 s 太短；20 s 又太贵——
 * 一次等满 = 20 s 射频全开 ≈ 0.56 mAh，比一个成功窗口（10 s）还费电。
 * 折中 12 s：手机热点正常 4~8 s 给地址，仍留一次重连的余量。 */
#define BOARD_NET_WIFI_WAIT_MS      12000
/* 报警前置预热（A 方案）：离座快到报警点时先把网连上，报警一发生就能立刻发出去 */
#define BOARD_PREWARM_LEAD_S   60   /* 距离报警还剩这么多秒开始预热 */
#define BOARD_PREWARM_HOLD_S  240   /* 预热最多保持这么久；人回来了就提前关 */

#define BOARD_EVT_QUEUE_LEN         200           /* 离线事件环形队列（NVS event_store 分区） */

/* ======================== 压力采集 ======================== */
/* P102.2 -> R_ADC -> GPIO4 / ADC1_CH4，R103=10k 上拉到 ADC_VCC */
#define BOARD_PRESSURE_ADC_UNIT     ADC_UNIT_1
#define BOARD_PRESSURE_ADC_CHANNEL  ADC_CHANNEL_4   /* GPIO4 */
#define BOARD_PRESSURE_ADC_GPIO     4
/* UP_ALARM_IRQ 数字阈值中断（TL431/Q101 整形）-> GPIO8
 * 注：GPIO8 同时是 strapping 脚，复位窗口内不得被外力拉低。 */
#define BOARD_PRESSURE_IRQ_GPIO     8
/* ADC_PWR_CON -> GPIO19，控制模拟采样支路供电（高电平使能） */
#define BOARD_PRESSURE_POWER_GPIO   19
/* 参考板是单路 2 线 FSR；量产 6 点方案需外部多通道 ADC */
#define BOARD_PRESSURE_CHANNEL_COUNT 1

/* 压力采集模拟前端参数（2026-11-11 实测：ADC_VCC≈1700mV；Q100 为 N-MOS 高边
 * 源极跟随 + TL431 需 >=1mA 阴极电流，比标称 2.5V 偏低。换硬件请重新实测并改这里） */
#define BOARD_PRESSURE_VREF_MV       1700    /* 空载时 ADC 读数 = ADC_VCC */
#define BOARD_PRESSURE_R_PULLUP_OHM  10000   /* R103 */
#define BOARD_PRESSURE_OVERSAMPLE    32
#define BOARD_PRESSURE_SETTLE_MS     10
/* 坐起判定阈值：用电导 G=1/Rs（官方应用手册推荐 F-C 力-电导线性关系）。
 * 未受压 G≈0；手掌轻压 ~10µS；人坐下（几公斤级）G 约 300~500µS。 */
#define BOARD_PRESSURE_PRESS_G_US    150.0f  /* G>=150µS 视为"坐下/有负载"（约 mv<=680mV） */
#define BOARD_PRESSURE_LEAVE_G_US    30.0f   /* G<=30µS 视为"离开"（约 mv>=1300mV） */
#define BOARD_PRESSURE_FORCE_MAX_G   30000.0f /* 力值外推上限（仅显示用） */

/* 台架实测调参：人会动、压力数值跳变快，判定去抖时间在需求基线(800/500ms)上放宽。
 * 需求文档 TC-01/TC-02 的验收基线是 800ms/500ms，正式验收时改回 CHAIR_DEFAULT_* 即可 */
#define BOARD_PRESSURE_SIT_STABLE_MS   800    /* 坐下：连续 800ms 有负载判坐下（需求 TC-01 验收基线） */
#define BOARD_PRESSURE_LEAVE_STABLE_MS 500    /* 离开：连续 500ms 无负载判离开（需求 TC-02 验收基线） */

/* 台架调试打印：1 = 数值明显变化(>=10mV)时打印、空闲每 2 秒打一行；0 = 只在事件时打印 */
#define BOARD_PRESSURE_DEBUG_PRINT   0

/* 台架调试：VOFA+ 波形输出（FireWater 文本协议，10Hz 打印 "mV,G,力" 三通道）
 * 1=开；用 VOFA+ 串口 115200、数据格式 FireWater、3 通道即可画压力曲线 */
/* ================= 软件低功耗（v1，不改硬件） ================= */
/* Light Sleep（自动）+ DFS + tickless idle；不进入 Deep Sleep。 */
#define BOARD_ENABLE_LIGHT_SLEEP     1
#define BOARD_PM_MAX_FREQ_MHZ        160
#define BOARD_PM_MIN_FREQ_MHZ        40
#define BOARD_DEBUG_VOFA             0

/* 临时诊断：纯 Reader 模式轮询（绕过 ACD、每 300 ms WUPA 一次）。
 * 只用于排查“ACD 不触发 / 射频是否正常”，正常固件必须为 0，
 * 否则芯片长期停在 Reader 模式，ACD 永远不触发。 */
#define BOARD_DEBUG_NFC_READER_DIAG  0

/* 台架调试：VOFA 纯数据模式（1=只输出 FireWater 三通道数据帧，关闭所有日志）
 * 用途：VOFA+ 的 FireWater 解析要求每行都是纯数值，日志行会干扰波形 */
#define BOARD_VOFA_PURE              0

/* ======================== NFC / Si522A ======================== */
#define BOARD_NFC_SCK_GPIO          2
#define BOARD_NFC_MOSI_GPIO         3
#define BOARD_NFC_MISO_GPIO         10
#define BOARD_NFC_CS_GPIO           6
/* IRQ 必须接 ESP32-C3 的 RTC GPIO（GPIO0~GPIO5）才能作为深睡唤醒源；
 * GPIO6 以上只是普通 GPIO，配 esp_deep_sleep_enable_gpio_wakeup() 会直接返回错误。
 *
 * 现状：IRQ 接 GPIO7（非 RTC 域），因此 BOARD_ENABLE_DEEP_SLEEP 必须保持 0。
 *   历史：2026-11-09 曾计划迁到 GPIO1，板子未改又改回 7。 */
#define BOARD_NFC_IRQ_GPIO          7       /* P101.8 IRQ，低电平有效（非 RTC，不能做深睡唤醒） */
/* 试验底板模块 RST 接 GPIO11（2026-11-17 从 GPIO0 改线到此）；量产 P101 无复位脚时改成 -1，驱动会跳过硬复位 */
#define BOARD_NFC_RST_GPIO          11
#define BOARD_NFC_SPI_HOST          SPI2_HOST
#define BOARD_NFC_SPI_CLOCK_HZ      250000  /* Si522A 支持到 10MHz，先保守用 250kHz */
#define BOARD_NFC_VERSION_EXPECTED  0x92

/* ======================== 状态提示（无 LED；蜂鸣器接 GPIO5） ================ */
#define BOARD_HAS_STATUS_LED        0

/* 蜂鸣器：3 脚模块（VCC / I/O / GND），丝印"低电平触发"。
 * 接线：VCC->3V3、GND->GND、I/O->GPIO5，外加 10k 上拉到 3V3。
 * 2026-11-21 由 GPIO7 改来：GPIO7 实测被外部电路周期性拉低（探头版串口告警线串扰）。
 * 不要用 GPIO12~17（片内固定接 SPI flash）与 GPIO2/8/9（strapping）。 */
#define BOARD_HAS_BUZZER            1
#define BOARD_BUZZER_GPIO           5       /* 2026-11-21 由 GPIO7 改来（GPIO7 被外部周期性拉低） */
#define BOARD_BUZZER_ACTIVE_LOW     1       /* 丝印"低电平触发"：拉低=响 */
#define BOARD_BUZZER_PASSIVE        0       /* 0=有源（给电平就响）；1=无源（需 2.7kHz 方波） */
#define BOARD_BUZZER_PASSIVE_FREQ_HZ 2700

/* 节奏（需求文档 3.7）：L1 每 3s 一短鸣；L2 每 1.5s 双短鸣；L3 连续 500/500；
 * 久坐提醒每 10min 三短鸣；连响 5min 后降为每 30s 一短鸣；试鸣 300ms。 */
#define BOARD_BUZZER_BEEP_MS            150
#define BOARD_BUZZER_L1_PERIOD_MS       3000
#define BOARD_BUZZER_L2_PERIOD_MS       1500
#define BOARD_BUZZER_L3_ON_MS           500
#define BOARD_BUZZER_L3_OFF_MS          500
#define BOARD_BUZZER_SEDENTARY_NAG_S    600
#define BOARD_BUZZER_DOWNGRADE_S        300
#define BOARD_BUZZER_DOWNGRADE_PERIOD_MS 30000
#define BOARD_BUZZER_TEST_MS            300
#define BOARD_BUZZER_TICK_MS            50      /* 节奏引擎定时器周期 */
#define BOARD_BUZZER_ARM_MS             800     /* 报警级别连续保持多久才起响（抗抖） */

/* ======================== 电池 ======================== */
/* 2026-11-24 接入 523450 1S 锂电（1000mAh / 3.7V）后启用。
 * 采样网络（板上需自行焊好，参考板原来没有 R202 分压）：
 *
 *   电池+ -- 1MΩ --+-- GPIO0 / ADC1_CH0
 *                  |
 *                1MΩ
 *                  |
 *                 GND
 *
 * 分压比 2:1：4.2V 满电 -> 2.1V，落在 12dB 档（约 0~3.1V）量程内。
 * 静态电流 4.2V / 2MΩ = 2.1µA，对 1000mAh 可忽略，所以不用加电源开关。
 *
 * ⚠ GPIO0 在 ESP32-C3 上不是 strapping 脚（C3 的 strapping 是 GPIO2/8/9），
 *   但它与 GPIO1 复用 XTAL_32K_P/N；本工程 RTC 时钟用内部 RC（RTC_CLK_SRC_INT_RC），
 *   不做 32k 晶振输入，所以 GPIO0 可以安全当 ADC 用。上电时被分压拉到 2.1V 也不影响启动。
 * ⚠ 1MΩ+1MΩ 的源阻抗是 500kΩ，远高于 ADC 建议的 <10kΩ，读数会偏低且跳动。
 *   板上并 100nF 到地（电荷缓冲）最有效；只靠软件不能根治，
 *   实测后用 BOARD_BATTERY_MV_SCALE 做线性校正，或把下臂换成 100kΩ 档。 */
/* 当前参考板（P101）原理图上没有电池电压采样通路：POWER 页只有 TP4056/AO3401A/
 * HT7333-1，BAT+ 后面没有分压支路；base 页也没有 BAT 网络。GPIO0 悬空。
 * 需要另行飞线：BAT+ —100kΩ—┬— GPIO0(ADC1_CH0)，节点 —100kΩ— GND，节点 —100nF— GND。
 * 焊好后再把本宏改回 1，驱动、上报、BLE 状态行都不用动。
 * 当前先开着：读数低于 ABSENT_MV 时按"未接电池"处理，广播 0xFF、HTTP -1、
 * 不发低电事件，只在开机打一条提示，不影响其它功能。 */
#define BOARD_HAS_BATTERY_ADC       1
#define BOARD_BATTERY_ADC_UNIT      ADC_UNIT_1
#define BOARD_BATTERY_ADC_CHANNEL   ADC_CHANNEL_0   /* GPIO0 */
#define BOARD_BATTERY_ADC_GPIO      0
#define BOARD_BATTERY_DIVIDER_RATIO 2.0f   /* (R_high + R_low) / R_low */
#define BOARD_BATTERY_MV_SCALE      0.9774f  /* 实测校正：1k/1k 分压、表 4080mV / 固件 4042mV（0.9683 是 1M/1M 时的旧值） */
#define BOARD_BATTERY_OVERSAMPLE    16
#define BOARD_BATTERY_PERIOD_S      30     /* 每 30 s 采一次，锂电电压变化很慢 */
#define BOARD_BATTERY_ABSENT_MV     1500   /* <1500mV 判"没接电池 / 分压没焊" */
#define BOARD_BATTERY_FLOAT_SPREAD  600    /* 16 次采样 raw 极差 > 600(=约450mV) 判引脚悬空。
                                            * 悬空脚没有低阻源给它定电荷，读数在量程中段乱跳，
                                            * 均值可能落在 1.5~2.5V 之间，被骗成 3~4V / 几十个百分点。
                                            * 真分压(100k/100k + 100nF)极差通常 < 50。 */
#define BOARD_BATTERY_CHG_DETECT_MV 4150   /* >4150mV 判"USB 在充电"，此时读数不代表电量 */
#define BOARD_BATTERY_LOW_PERCENT   20      /* <=20% 报一次 LOW_BATTERY 事件 */
#define BOARD_BATTERY_REPORT_HYST   2      /* 上报滞回：新读数与上次上报值差 < 2% 就沿用旧值。
                                            * ESP32 ADC 自身 ±10mV 量级的漂移，在 3.8V 附近
                                            * 就对应 ±2%，不滞回的话后台会看到 70→69→68
                                            * 这种"假掉电"。真掉电是持续单向的，照样跨过门限。 */
#define BOARD_BATTERY_CRIT_PERCENT  10      /* <=10% 只做日志告警，不置 sensorFault */
#define BOARD_BATTERY_REPLACE_MV    3200    /* <=3200mV 视为立即更换（也触发 LOW_BATTERY） */

/* ======================== 业务时序参数（默认值，可被 config 覆盖） ========== */
#define CHAIR_DEFAULT_SEATED_STABLE_MS   800
#define CHAIR_DEFAULT_LEAVE_DEBOUNCE_MS  500
#define CHAIR_DEFAULT_SEDENTARY_MINUTES  120
#define CHAIR_DEFAULT_HEARTBEAT_SECONDS  300
#define CHAIR_DEFAULT_BINDING_TIMEOUT_S  300
#define CHAIR_SAMPLE_PERIOD_MS           200     /* 压力采样 5Hz（要求 >=4Hz） */

/* ======================== ACD（低功耗寻卡）参数 ======================== */
#define BOARD_ACD_POLL_MS           200     /* 0F_A: 200ms -> 0x02（恢复，保证贴卡响应速度） */
/* 登记/绑定时卡片需要保持在天线上的时间（毫秒） */
#define BOARD_NFC_BIND_HOLD_MS   3000
#define BOARD_ACD_SENSITIVITY       0x28    /* 0F_D ValDelta：0x28 折中（0x20 太灵敏/0x30 太钝，实测接受值） */
#define BOARD_ACD_MODE_REG          0x88    /* 0F_B: 下降沿 + 4 次平均（恢复，保证灵敏度） */
#define BOARD_ACD_WATCHDOG          0xFF    /* 0F_H 看门狗轮询周期数 */
/* 0F_M：bit7 = 低场强监测使能位，[6:0] = 检卡阈值 X。
 * bit7=0 时功能是【关】的，[6:0] 写什么都不生效——原来写 0x01 就属于这种情况。
 * 阈值不要取 1：贴卡时 ADC 可能读到 0，会把"有卡"误判成"低场强"。建议 X >= 0x08。
 * 这块板的天线比 demo 板小很多，开启前请在产品板上实测误触发率再定值。 */
#define BOARD_ACD_RFLOW_ENABLE      0       /* 1=开启低场强监测（0F_M bit7） */
#define BOARD_ACD_RFLOW_THRESHOLD   0x08    /* 0F_M[6:0] 检卡阈值 X（开启后才生效） */
#define BOARD_ACD_IRQ_ENABLE        0x0A    /* 0F_O: OSCMon + RFLowDetect 中断 */

/* ======================== 低功耗（其余开关见文件开头"软件低功耗"段） ======================== */
#define BOARD_IDLE_SLEEP_MS         1000
/* 1=读卡后进入深睡，由 NFC IRQ 低电平唤醒；0=常驻轮询（台架调试/抓日志用）。
 * 阶段②（压力坐起判定）需要持续采样压力，暂设 0；阶段③低功耗再改唤醒架构
 * （ESP32-C3 深睡只能被 RTC GPIO0~5 唤醒，压力阈值 IRQ 在 GPIO8，深睡无法直接唤醒）。 */
#define BOARD_ENABLE_DEEP_SLEEP     0

/* 编译期拦截：NFC_IRQ 必须落在 RTC GPIO0~GPIO5 上 */
#if (BOARD_ENABLE_DEEP_SLEEP != 0) && ((BOARD_NFC_IRQ_GPIO < 0) || (BOARD_NFC_IRQ_GPIO > 5))
#error "BOARD_ENABLE_DEEP_SLEEP=1 但 BOARD_NFC_IRQ_GPIO 不是 ESP32-C3 的 RTC GPIO(0~5)。"
#endif
/* 同一张卡的冷却时间：卡一直放在天线上时，ACD 会反复触发，冷却期内只记 debug 日志 */
#define BOARD_NFC_SAME_CARD_COOLDOWN_MS 3000
/* 调试用：>0 时额外开一个 N 秒定时唤醒，用来验证"唤醒后 SPI/读卡是否正常"（无需真卡）。
 * 正式固件保持 0。 */
#define BOARD_DEBUG_TIMER_WAKE_S    0

/* 打印板级信息（启动时调用一次） */
void board_config_print(void);

#endif    /* BOARD_CONFIG_H */
