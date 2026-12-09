/**
 * si522a.h - Si522A (MFRC522 兼容) 读写芯片驱动 + ISO14443A / MIFARE Classic 协议
 * 纯 C 实现，基于 ESP-IDF（SPI Master + GPIO），不依赖 Arduino。
 *
 * 移植自 miguelbalboa/rfid (MFRC522) 库的协议逻辑，
 * 引脚和寄存器行为与 PlatformIO 版本 (D:\ESP32code\NFC) 完全一致。
 */
#ifndef SI522A_H
#define SI522A_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================ 硬件连接 ============================ */
/* 引脚统一由 board_config.h 提供（依据参考板原理图 SC-CHAIR-HW-001）：
 * SCK=GPIO2  MOSI=GPIO3  MISO=GPIO10  CS=GPIO6  IRQ=GPIO1  RST=GPIO11
 * 具体引脚以 board_config.h 的 BOARD_NFC_*_GPIO 为准，本文件只做转接，不要在这里写死。
 */
#include "board_config.h"

#define SI522A_PIN_SCK          BOARD_NFC_SCK_GPIO
#define SI522A_PIN_MOSI         BOARD_NFC_MOSI_GPIO
#define SI522A_PIN_MISO         BOARD_NFC_MISO_GPIO
#define SI522A_PIN_CS           BOARD_NFC_CS_GPIO
#define SI522A_PIN_RST          BOARD_NFC_RST_GPIO   /* -1 表示板子没有复位脚 */
#define SI522A_PIN_IRQ          BOARD_NFC_IRQ_GPIO

/* SPI 主机由 si522a.c 内部选择（SI522A_HOST = SPI2_HOST） */
/* 25 kHz~10 MHz 都行；这里先保守用 250kHz */
#define SI522A_SPI_CLOCK_HZ     BOARD_NFC_SPI_CLOCK_HZ

/* ============================ 寄存器（6 位地址） ============================ */
/* SPI 传输时的地址字节 = (reg << 1) & 0x7E（写）或 | 0x80（读） */
#define SI522A_REG_COMMAND      0x01    /* 命令寄存器 */
#define SI522A_REG_COM_IEN      0x02    /* 中断使能 */
#define SI522A_REG_DIV_IEN      0x03
#define SI522A_REG_COM_IRQ      0x04    /* 中断标志 */
#define SI522A_REG_DIV_IRQ      0x05
#define SI522A_REG_ERROR        0x06    /* 错误标志 */
#define SI522A_REG_STATUS1      0x07
#define SI522A_REG_STATUS2      0x08
#define SI522A_REG_FIFO_DATA    0x09
#define SI522A_REG_FIFO_LEVEL   0x0A
#define SI522A_REG_WATER_LEVEL  0x0B
#define SI522A_REG_CONTROL      0x0C
#define SI522A_REG_BIT_FRAMING  0x0D
#define SI522A_REG_COLL         0x0E
#define SI522A_REG_MODE         0x11
#define SI522A_REG_TX_MODE      0x12
#define SI522A_REG_RX_MODE      0x13
#define SI522A_REG_TX_CONTROL   0x14
#define SI522A_REG_TX_ASK       0x15
#define SI522A_REG_TX_SEL       0x16
#define SI522A_REG_RX_SEL       0x17
#define SI522A_REG_RX_THRESHOLD 0x18
#define SI522A_REG_DEMOD        0x19
#define SI522A_REG_MF_TX        0x1C
#define SI522A_REG_MF_RX        0x1D
#define SI522A_REG_SERIAL_SPEED 0x1F
#define SI522A_REG_CRC_RESULT_H 0x21
#define SI522A_REG_CRC_RESULT_L 0x22
#define SI522A_REG_MOD_WIDTH    0x24
#define SI522A_REG_RF_CFG       0x26
#define SI522A_REG_GS_N         0x27
#define SI522A_REG_CW_GSP       0x28
#define SI522A_REG_MOD_GSP      0x29
#define SI522A_REG_T_MODE       0x2A
#define SI522A_REG_T_PRESCALER  0x2B
#define SI522A_REG_T_RELOAD_H   0x2C
#define SI522A_REG_T_RELOAD_L   0x2D
#define SI522A_REG_T_COUNTER_H  0x2E
#define SI522A_REG_T_COUNTER_L  0x2F
#define SI522A_REG_VERSION      0x37    /* 版本寄存器，Si522A 固定 0x92 */

/* ============================ PCD 命令 ============================ */
#define SI522A_CMD_IDLE         0x00
#define SI522A_CMD_CALC_CRC     0x03
#define SI522A_CMD_TRANSCEIVE   0x0C
#define SI522A_CMD_MF_AUTHENT   0x0E
#define SI522A_CMD_SOFT_RESET   0x0F

/* ============================ PICC 命令 ============================ */
#define PICC_CMD_REQA           0x26
#define PICC_CMD_WUPA           0x52
#define PICC_CMD_CT             0x88
#define PICC_CMD_SEL_CL1        0x93
#define PICC_CMD_SEL_CL2        0x95
#define PICC_CMD_SEL_CL3        0x97
#define PICC_CMD_HLTA           0x50
#define PICC_CMD_MF_AUTH_KEY_A  0x60
#define PICC_CMD_MF_AUTH_KEY_B  0x61
#define PICC_CMD_MF_READ        0x30
#define PICC_CMD_MF_WRITE       0xA0
#define PICC_CMD_MF_DECREMENT   0xC0
#define PICC_CMD_MF_INCREMENT   0xC1
#define PICC_CMD_MF_RESTORE     0xC2
#define PICC_CMD_MF_TRANSFER    0xB0

#define MF_ACK                  0x0A
#define MF_KEY_SIZE             6

/* 接收增益 RxGain[2:0]，见 RF_CFG 寄存器（0x26） */
#define SI522A_RX_GAIN_18DB     (0x00 << 4)
#define SI522A_RX_GAIN_23DB     (0x01 << 4)
#define SI522A_RX_GAIN_33DB     (0x04 << 4)
#define SI522A_RX_GAIN_38DB     (0x05 << 4)
#define SI522A_RX_GAIN_43DB     (0x06 << 4)
#define SI522A_RX_GAIN_48DB     (0x07 << 4)

/* ============================ 状态码 ============================ */
typedef enum {
    SI522A_OK = 0,              /* 成功 */
    SI522A_ERR,                 /* 通信错误 */
    SI522A_COLLISION,           /* 检测到冲突 */
    SI522A_TIMEOUT,             /* 超时 */
    SI522A_NO_ROOM,             /* 缓冲区太小 */
    SI522A_INTERNAL_ERR,        /* 内部错误（不应出现） */
    SI522A_INVALID,             /* 参数非法 */
    SI522A_CRC_WRONG,           /* CRC_A 校验失败 */
    SI522A_MIFARE_NACK = 0xFF,  /* 卡片返回 NAK */
} si522a_status_t;

/* 卡类型（对应 SAK） */
typedef enum {
    SI522A_PICC_TYPE_UNKNOWN = 0,
    SI522A_PICC_TYPE_ISO_14443_4,
    SI522A_PICC_TYPE_ISO_18092,
    SI522A_PICC_TYPE_MIFARE_MINI,
    SI522A_PICC_TYPE_MIFARE_1K,
    SI522A_PICC_TYPE_MIFARE_4K,
    SI522A_PICC_TYPE_MIFARE_UL,
    SI522A_PICC_TYPE_MIFARE_PLUS,
    SI522A_PICC_TYPE_MIFARE_DESFIRE,
    SI522A_PICC_TYPE_TNP3XXX,
    SI522A_PICC_TYPE_NOT_COMPLETE = 0xFF,
} si522a_picc_type_t;

typedef struct {
    uint8_t size;           /* UID 长度：4 / 7 / 10 */
    uint8_t uid_byte[10];
    uint8_t sak;
} si522a_uid_t;

typedef struct {
    uint8_t key_byte[MF_KEY_SIZE];
} si522a_key_t;

/* ============================ 初始化与寄存器访问 ============================ */
/* 初始化 SPI + GPIO + 芯片（硬复位、软复位、天线打开）。可重复调用。 */
esp_err_t si522a_init(void);

/* 硬复位：CS 高，RST 拉低 2ms 再拉高 50ms。
 * BOARD_NFC_RST_GPIO < 0（板子无复位脚）时退化为软复位。 */
void si522a_hard_reset(void);

/* Reader 模式初始化（对应 ST 官方例程 M500PcdConfigISOTypeA）。
 * ACD 唤醒、退出 ACD 后读卡之前调用。 */
void si522a_reader_config_a(void);

uint8_t si522a_read_register(uint8_t reg);
void si522a_write_register(uint8_t reg, uint8_t value);
void si522a_set_register_bit_mask(uint8_t reg, uint8_t mask);
void si522a_clear_register_bit_mask(uint8_t reg, uint8_t mask);

/* ============================ 芯片控制 ============================ */
void si522a_reset(void);
void si522a_antenna_on(void);
void si522a_antenna_off(void);
uint8_t si522a_get_antenna_gain(void);
void si522a_set_antenna_gain(uint8_t mask);

/* CRC_A（片内 CRC 协处理器），result[0]=低字节，result[1]=高字节 */
si522a_status_t si522a_calculate_crc(const uint8_t *data, uint8_t length, uint8_t *result);

/* ============================ 寻卡 / 选卡 ============================ */
si522a_status_t si522a_picc_request_a(uint8_t *buffer_atqa, uint8_t *buffer_size);
si522a_status_t si522a_picc_wakeup_a(uint8_t *buffer_atqa, uint8_t *buffer_size);
si522a_status_t si522a_picc_select(si522a_uid_t *uid, uint8_t valid_bits);
si522a_status_t si522a_picc_halt_a(void);
bool si522a_picc_is_new_card_present(void);
bool si522a_picc_read_card_serial(si522a_uid_t *uid);

/* ============================ MIFARE Classic ============================ */
si522a_status_t si522a_pcd_authenticate(uint8_t command, uint8_t block_addr,
                                        const si522a_key_t *key, const si522a_uid_t *uid);
void si522a_pcd_stop_crypto1(void);
si522a_status_t si522a_mifare_read(uint8_t block_addr, uint8_t *buffer, uint8_t *buffer_size);
si522a_status_t si522a_mifare_write(uint8_t block_addr, const uint8_t *buffer, uint8_t buffer_size);

/* ============================ 辅助 ============================ */
uint8_t si522a_picc_get_type(uint8_t sak);
const char *si522a_picc_get_type_name(uint8_t type);
const char *si522a_status_name(si522a_status_t status);

#ifdef __cplusplus
}
#endif

#endif /* SI522A_H */
