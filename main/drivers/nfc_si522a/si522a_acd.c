/**
 * si522a_acd.c - Si522A ACD（ALPPL）低功耗自动寻卡实现
 *
 * 移植自 ST STM32F030 demo 的 PCD_ACD_AutoCalc / PCD_ACD_Start / PCD_IRQ /
 * pcd_acd_application。寄存器顺序和取值与 demo 保持一致。
 */
#include "si522a_acd.h"

#include "board_config.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "si522a_acd";

/* 三组 TR（收发增益档位）对应的 K 值表，TI 固定为 01：
 * s_k_tr_7: TR=10 (bit6=1)  s_k_tr_3: TR=01 (bit5=1)  s_k_tr_1: TR=00 */
static const uint8_t s_k_tr_7[8] = {0x4f, 0x4e, 0x4d, 0x4c, 0x4b, 0x4a, 0x49, 0x48};
static const uint8_t s_k_tr_3[8] = {0x2f, 0x2e, 0x2d, 0x2c, 0x2b, 0x2a, 0x29, 0x28};
static const uint8_t s_k_tr_1[8] = {0x0f, 0x0e, 0x0d, 0x0c, 0x0b, 0x0a, 0x09, 0x08};

/* ADC 采样有效窗口（0F_G[6:0]） */
#define ACD_G_MIN  0x50
#define ACD_G_MAX  0x7F

/* ============================ 隐藏寄存器访问 ============================ */

static void acd_select(uint8_t idx)
{
    si522a_write_register(SI522A_REG_PAGE_SEL, (uint8_t)((idx << 2) | 0x40));
}

static void acd_page0(void)
{
    si522a_write_register(SI522A_REG_PAGE_SEL, 0x00);
}

/* 运行时灵敏度门限：默认取 board_config.h 的宏，抗干扰逻辑可动态上调 */
static uint8_t s_sensitivity = BOARD_ACD_SENSITIVITY;

static uint8_t acd_read(uint8_t idx)
{
    acd_select(idx);
    uint8_t value = si522a_read_register(SI522A_REG_ACD_CONFIG);
    acd_page0();
    return value;
}

static void acd_write(uint8_t idx, uint8_t value)
{
    acd_select(idx);
    si522a_write_register(SI522A_REG_ACD_CONFIG, value);
    acd_page0();
}

/* ADC 采样控制：CommandReg=0x06 启动采样（与 ST demo 一致），0x00 回 Idle。
 * 注意：CommandReg 的 ADC 位在 Si522A 里是"执行"语义，校准结束后我们统一做一次
 * 软复位把命令寄存器清回 Idle，避免状态残留。 */
static void acd_adc_on(void)
{
    si522a_write_register(SI522A_REG_COMMAND, 0x06);
    esp_rom_delay_us(130); /* demo: delay 130us */
}

static void acd_adc_off(void)
{
    si522a_write_register(SI522A_REG_COMMAND, SI522A_CMD_IDLE);
}

/* ============================ 自动校准 ============================ */

esp_err_t si522a_acd_auto_calibrate(si522a_acd_calib_t *calib)
{
    if (calib == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    ESP_LOGI(TAG, "ACD 自动校准开始（GSN 1~14 × TR 三档 × K 8 档）");

    si522a_reset();
    si522a_write_register(SI522A_REG_TX_CONTROL, 0x83); /* 打开天线场强 */
    acd_adc_on();

    const uint8_t *tables[3] = {s_k_tr_7, s_k_tr_3, s_k_tr_1};
    bool found = false;
    uint8_t found_k = 0;
    uint8_t found_gsn = 0;
    uint8_t found_g = 0;
    uint8_t last_g = 0;

    for (uint8_t gsn = 1; (gsn <= 14) && !found; gsn++) {
        si522a_write_register(SI522A_REG_GS_N, (uint8_t)(gsn << 4));
        for (int t = 0; (t < 3) && !found; t++) {
            for (int i = 0; i < 8; i++) {
                uint8_t k = tables[t][i];
                acd_write(SI522A_ACD_IDX_K, k);
                uint8_t g = acd_read(SI522A_ACD_IDX_G);
                last_g = g;
                if (g < ACD_G_MIN || g >= ACD_G_MAX) {
                    continue;
                }
                /* 再连续采样 5 次，都必须在窗口内，避免偶然值 */
                bool stable = true;
                for (int j = 0; j < 5; j++) {
                    g = acd_read(SI522A_ACD_IDX_G);
                    last_g = g;
                    if (g < ACD_G_MIN || g >= ACD_G_MAX) {
                        stable = false;
                        break;
                    }
                }
                if (stable) {
                    found = true;
                    found_k = k;
                    found_gsn = gsn;
                    found_g = g;
                    ESP_LOGI(TAG, "校准命中: GSN=%u K=0x%02X G=0x%02X (TR 组 %d)",
                             gsn, k, g, t);
                    break;
                }
            }
        }
    }
    acd_adc_off();
    si522a_reset();

    if (!found) {
        ESP_LOGE(TAG, "ACD 校准失败：没有找到落在 [0x%02X,0x%02X) 的采样组合"
                      "（最后读到 0F_G=0x%02X）。请检查天线是否接好、"
                      "SPI 通信是否正常、场强是否被屏蔽。",
                 ACD_G_MIN, ACD_G_MAX, last_g);
        return ESP_ERR_NOT_FOUND;
    }

    /* 用校准命中的 GSN/K 再采 6 次，去掉最大最小后取中间 4 个平均 => 0F_C */
    si522a_reset();
    si522a_write_register(SI522A_REG_TX_CONTROL, 0x83);
    si522a_write_register(SI522A_REG_GS_N, (uint8_t)(found_gsn << 4));
    acd_write(SI522A_ACD_IDX_K, found_k);
    acd_adc_on();

    uint8_t samples[6] = {0};
    for (int i = 0; i < 6; i++) {
        samples[i] = acd_read(SI522A_ACD_IDX_G);
    }
    acd_adc_off();

    for (int i = 0; i < 5; i++) {
        for (int j = 0; j < 5 - i; j++) {
            if (samples[j] > samples[j + 1]) {
                uint8_t tmp = samples[j];
                samples[j] = samples[j + 1];
                samples[j + 1] = tmp;
            }
        }
    }
    uint16_t sum = (uint16_t)(samples[1] + samples[2] + samples[3] + samples[4]);
    uint8_t ref_c = (uint8_t)(sum / 4);

    si522a_reset(); /* 清掉 ADC 命令，准备进入 ACD */

    calib->config_k = found_k;
    calib->config_c = ref_c;
    calib->gsn = found_gsn;

    ESP_LOGI(TAG, "ACD 校准完成: GSN=%u K=0x%02X 参考场强 C=0x%02X（采样 %02X %02X %02X %02X %02X %02X）",
             calib->gsn, calib->config_k, calib->config_c,
             samples[0], samples[1], samples[2], samples[3], samples[4], samples[5]);
    (void)found_g;
    return ESP_OK;
}

/* ============================ 进入 ACD ============================ */

/* 对应 ST demo 的 PcdReset + TxControlReg=0x83：
 * 硬复位后恢复 GsN、CWGsP、Control、RxThreshold、RFCfg 等 ACD 依赖的寄存器。 */
void si522a_acd_prepare(const si522a_acd_calib_t *calib)
{
    if (calib == NULL) {
        return;
    }

    si522a_hard_reset();

    /* demo PcdReset: GsNReg=(GSN<<4)|(GSN-1); CWGsPReg=10; ControlReg=0x10;
     * RxThresholdReg=(6<<4)|4; RFCfgReg=0x78
     *
     * 低 4 位 ModGsNOn 是"有调制时的驱动电导"，手册复位值 0x8（GsNOnReg 复位 0x88）。
     * demo 代码用 (GSN-1) 顶替它有两个坑：GSN=1 时低 4 位写成 0，调制驱动电导归零；
     * 进入 Reader 阶段后调制深度还会跟着 GSN 漂移。这里固定成手册默认 0x08——
     * 高 4 位继续用校准得到的 GSN（ACD 场强基准），低 4 位回到手册默认值。 */
    si522a_write_register(SI522A_REG_GS_N,
                          (uint8_t)((calib->gsn << 4) | 0x08));
    si522a_write_register(SI522A_REG_CW_GSP, 10);
    si522a_write_register(SI522A_REG_CONTROL, 0x10);
    si522a_write_register(SI522A_REG_RX_THRESHOLD, (uint8_t)((6 << 4) | 4));
    si522a_write_register(SI522A_REG_RF_CFG, 0x78);

    /* 打开天线 */
    si522a_write_register(SI522A_REG_TX_CONTROL, 0x83);
    vTaskDelay(pdMS_TO_TICKS(1));
}

esp_err_t si522a_acd_start(const si522a_acd_calib_t *calib)
{
    if (calib == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    /* 1. 清 ACDIRq + ACDTimerIRq（不清会在进入 ACD 后立刻误中断） */
    si522a_write_register(SI522A_REG_DIV_IRQ, 0x60);

    /* 2. 写 ACD 隐藏寄存器前，先清 ACCEn / ACC_IRQ */
    acd_write(SI522A_ACD_IDX_J, 0x55);

    /* 3. ACD 配置 */
    acd_write(SI522A_ACD_IDX_A, (uint8_t)(BOARD_ACD_POLL_MS / 100)); /* 轮询间隔，单位 100ms */
    acd_write(SI522A_ACD_IDX_B, BOARD_ACD_MODE_REG);          /* 下降沿 + 多次平均（见 board_config.h） */
    acd_write(SI522A_ACD_IDX_C, calib->config_c);             /* 无卡场强参考值 */
    acd_write(SI522A_ACD_IDX_D, s_sensitivity);               /* 灵敏度门限 ValDelta（可自适应） */
    acd_write(SI522A_ACD_IDX_H, BOARD_ACD_WATCHDOG);          /* 0xFF: 看门狗 */
    acd_write(SI522A_ACD_IDX_I, 0x00);                        /* ARI 输出关闭 */
    acd_write(SI522A_ACD_IDX_K, calib->config_k);             /* ADC VCON/TR 配置 */
    /* 0F_M：bit7 使能位 + [6:0] 阈值。使能位为 0 时阈值不生效（默认关闭）。 */
    acd_write(SI522A_ACD_IDX_M,
              (uint8_t)((BOARD_ACD_RFLOW_ENABLE ? 0x80 : 0x00) | (BOARD_ACD_RFLOW_THRESHOLD & 0x7F)));
    acd_write(SI522A_ACD_IDX_O, BOARD_ACD_IRQ_ENABLE);        /* 0x0A: OSCMon+RFLowDetect 中断 */

    /* 4. 中断引脚配置：IRqInv=1（低有效）+ 推挽输出 + ACD/Wdt 中断使能 */
    si522a_write_register(SI522A_REG_COM_IEN, 0x80);
    /* 只使能 ACD 中断(bit6) + 推挽输出(bit7)，关掉看门狗中断(bit5)：
     * demo 头文件宏就是 0xC0，开着看门狗会在深睡期间周期性产生 IRQ 把 MCU 唤醒。 */
    si522a_write_register(SI522A_REG_DIV_IEN, 0xC0);

    /* 5. 开启 ACC 校验监测（DivIEn/TxControl/0F_B..E/0F_I,J,K 被意外改写会中断） */
    acd_write(SI522A_ACD_IDX_J, 0x44);

    /* 6. 进入 ACD（ALPPL） */
    si522a_write_register(SI522A_REG_COMMAND, 0xB0);

    ESP_LOGD(TAG, "已进入 ACD: GSN=%u K=0x%02X C=0x%02X delta=0x%02X，轮询间隔 %dms",
             calib->gsn, calib->config_k, calib->config_c, s_sensitivity, BOARD_ACD_POLL_MS);
    return ESP_OK;
}

/* ============================ 中断处理 ============================ */

void si522a_acd_end(void)
{
    si522a_write_register(SI522A_REG_DIV_IRQ, 0x60);          /* 清 ACD/Wdt 标志 */
    acd_write(SI522A_ACD_IDX_P, 0x0A);                         /* 清 OSCMon_IRQ/RFLowDetect_IRQ */
    acd_write(SI522A_ACD_IDX_J, 0x55);                         /* 清 ACCEn/ACC_IRQ */
}

void si522a_acd_exit(void)
{
    si522a_write_register(SI522A_REG_COMMAND, SI522A_CMD_IDLE);
}

uint8_t si522a_acd_read_irq(void)
{
    uint8_t irq = si522a_read_register(SI522A_REG_DIV_IRQ);
    if (irq & 0x40) { /* ACDIRq：场强变化 => 有卡 */
        si522a_write_register(SI522A_REG_DIV_IRQ, 0x40);
        return 1;
    }
    if (irq & 0x20) { /* ACDTimerIRq：看门狗触发（卡没被正确识别/移开） */
        si522a_write_register(SI522A_REG_DIV_IRQ, 0x20);
        return 2;
    }
    /* 其他杂散中断：一并清掉，避免 IRQ 引脚一直低 */
    si522a_write_register(SI522A_REG_DIV_IRQ, 0x60);
    acd_write(SI522A_ACD_IDX_P, 0x0A);
    acd_write(SI522A_ACD_IDX_J, 0x55);
    return 0;
}

bool si522a_acd_irq_pending(void)
{
    uint8_t irq = si522a_read_register(SI522A_REG_DIV_IRQ);
    return (irq & 0x60) != 0;
}

uint8_t si522a_acd_read_field(void)
{
    acd_adc_on();
    uint8_t g = acd_read(SI522A_ACD_IDX_G);
    acd_adc_off();
    return (uint8_t)(g & 0x7F);
}

void si522a_acd_set_sensitivity(uint8_t delta)
{
    s_sensitivity = delta;
}

uint8_t si522a_acd_get_sensitivity(void)
{
    return s_sensitivity;
}
