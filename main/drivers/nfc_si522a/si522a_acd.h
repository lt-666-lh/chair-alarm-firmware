/**
 * si522a_acd.h - Si522A ACD（ALPPL, Auto Low Power Polling Loop）低功耗自动寻卡
 *
 * 依据:
 *   - 《ACD 初始化代码解析 V0.01》D:\Downloads\ACD初始化代码解析_V0.01(1).pdf
 *   - ST 官方 STM32F030 demo: D:\Downloads\stm32f030_si522a_ACD_demo\Si522A_ACD_V1.7
 *     (appliactions/Src/SI522A_App.c 的 PCD_ACD_AutoCalc / PCD_ACD_Start / PCD_IRQ)
 *
 * 工作方式: 芯片自己按 200ms 周期发载波并检测 13.56MHz 场强变化，
 * 有卡靠近时拉低 IRQ(GPIO1) 并自动退出 ACD 进入 Reader 模式；
 * MCU 被唤醒后直接读卡，读完再重新进入 ACD。
 */
#ifndef SI522A_ACD_H
#define SI522A_ACD_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "si522a.h"

/* ACD 隐藏寄存器访问: 先写 PageSelReg(0x20) = (idx << 2) | 0x40，
 * 再读/写 ACDConfigReg(0x0F)。用完必须恢复 PageSelReg = 0x00，
 * 否则再读 0x37 VersionReg 会得到 0xB2 而不是 0x92。 */
#define SI522A_REG_PAGE_SEL     0x20
#define SI522A_REG_ACD_CONFIG   0x0F

#define SI522A_ACD_IDX_A        0x00    /* 轮询间隔: [5:0]，单位 100ms（0x02=200ms） */
#define SI522A_ACD_IDX_B        0x01    /* ACD 模式: [7:6]边沿, [4:3]ACDREFn 平均次数, [2:1]MaskAcd */
#define SI522A_ACD_IDX_C        0x02    /* 无卡时场强参考值（校准得到） */
#define SI522A_ACD_IDX_D        0x03    /* 灵敏度 ValDelta */
#define SI522A_ACD_IDX_E        0x04
#define SI522A_ACD_IDX_F        0x05    /* RCConfig1 */
#define SI522A_ACD_IDX_G        0x06    /* 只读: 当前 ADC 采样值 [6:0] */
#define SI522A_ACD_IDX_H        0x07    /* 看门狗轮询周期 */
#define SI522A_ACD_IDX_I        0x08    /* ARI 输出控制 */
#define SI522A_ACD_IDX_J        0x09    /* ACC 校验控制（0x55 清 / 0x44 开） */
#define SI522A_ACD_IDX_K        0x0A    /* ADC VCON / TR / TI 配置（校准得到） */
#define SI522A_ACD_IDX_L        0x0B
#define SI522A_ACD_IDX_M        0x0C    /* 低场强检测（bit7 使能，[6:0] 阈值） */
#define SI522A_ACD_IDX_N        0x0D
#define SI522A_ACD_IDX_O        0x0E    /* 中断使能（映射到 ACDConfigP） */
#define SI522A_ACD_IDX_P        0x0F    /* 中断标志 */

/* 校准结果：进入 ACD 时必须写回 0F_K / 0F_C，并在复位后恢复 GsN */
typedef struct {
    uint8_t config_k;   /* 0F_K: ADC VCON/TR/TI 组合 */
    uint8_t config_c;   /* 0F_C: 无卡场强参考值 */
    uint8_t gsn;        /* GSN_EXP（写 GsNReg 时 <<4） */
} si522a_acd_calib_t;

/**
 * ACD 自动校准：遍历 GSN(1..14) × 三组 TR 的 K 值，寻找让 0F_G 落在
 * [0x50, 0x7F) 窗口的组合，再用 6 次采样去掉最大最小后平均得到 0F_C。
 * 成功返回 ESP_OK 并填 calib；失败返回 ESP_ERR_NOT_FOUND（天线/通信异常）。
 */
esp_err_t si522a_acd_auto_calibrate(si522a_acd_calib_t *calib);

/**
 * 进入 ACD 前的 Reader 状态准备：硬复位、恢复 GsN/CWGsP/Control/RxThreshold，开天线。
 * （对应 ST 例程 PcdReset + TxControlReg=0x83）
 */
void si522a_acd_prepare(const si522a_acd_calib_t *calib);

/** 写入 ACD 配置并启动 ACD（CommandReg=0xB0），通道中断使能 IRQ 低有效。 */
esp_err_t si522a_acd_start(const si522a_acd_calib_t *calib);

/** 清 ACD / 看门狗中断标志 + ACC/OSCMon/RFLowDetect 标志（对应 pcd_acd_end）。 */
void si522a_acd_end(void);

/** 写 CommandReg=0x00 退出 ACD（对应 ST 例程 CommandReg=0x00）。 */
void si522a_acd_exit(void);

/**
 * 读取并清除 ACD 中断：
 *  1 = ACD 检测到卡；2 = 看门狗/定时中断；0 = 无（同时清掉杂散标志）。
 */
uint8_t si522a_acd_read_irq(void);

/** 查询是否有待处理的 ACD/看门狗中断（不清标志）。 */
bool si522a_acd_irq_pending(void);

/** 读一次 ADC 场强采样值（调试用，返回 0F_G[6:0]）。 */
uint8_t si522a_acd_read_field(void);

/**
 * 运行时调整 ACD 灵敏度门限（ACDConfigD / ValDelta）。
 * 值越大越不灵敏：0x28 默认（已实测）、金属/干扰环境可临时升到 0x30~0x48。
 */
void si522a_acd_set_sensitivity(uint8_t delta);
uint8_t si522a_acd_get_sensitivity(void);

#endif /* SI522A_ACD_H */
