/**
 * si522a.c - Si522A (MFRC522 兼容) 读写芯片驱动 + ISO14443A / MIFARE Classic 协议
 * 纯 C 实现，基于 ESP-IDF（SPI Master + GPIO），不依赖 Arduino。
 */
#include "si522a.h"

#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* Si522A 挂在哪条 SPI 总线上：ESP32-C3 用 SPI2_HOST（FSPI） */
#define SI522A_HOST SPI2_HOST
#define SI522A_FIFO_SIZE 64

static spi_device_handle_t s_spi = NULL;
static bool s_initialized = false;

/* ============================ 底层 SPI ============================ */

static void cs_low(void) { gpio_set_level(SI522A_PIN_CS, 0); }
static void cs_high(void) { gpio_set_level(SI522A_PIN_CS, 1); }

/* 一次 SPI 传输（len 字节，全双工） */
static void spi_transfer_buf(const uint8_t *tx, uint8_t *rx, size_t len)
{
    spi_transaction_t t = {0};
    t.length = len * 8;
    t.tx_buffer = tx;
    t.rx_buffer = rx;
    spi_device_polling_transmit(s_spi, &t);
}

/* 收发 1 字节 */
static uint8_t spi_transfer_byte(uint8_t tx)
{
    uint8_t rx = 0;
    spi_transfer_buf(&tx, &rx, 1);
    return rx;
}

/* ============================ 寄存器读写 ============================ */
/* SPI 地址字节：bit7=1 读 / 0 写，bit6..1 = 寄存器地址，bit0=0 */

void si522a_write_register(uint8_t reg, uint8_t value)
{
    uint8_t tx[2];
    tx[0] = (uint8_t)((reg << 1) & 0x7E);
    tx[1] = value;
    cs_low();
    spi_transfer_buf(tx, NULL, 2);
    cs_high();
}

uint8_t si522a_read_register(uint8_t reg)
{
    uint8_t tx[2];
    uint8_t rx[2] = {0x00, 0x00};
    tx[0] = (uint8_t)(((reg << 1) & 0x7E) | 0x80);
    tx[1] = 0x00; /* 哑元：把数据时钟出来 */
    cs_low();
    spi_transfer_buf(tx, rx, 2);
    cs_high();
    return rx[1];
}

/* 连续写同一个寄存器（burst） */
static void write_register_burst(uint8_t reg, uint8_t count, const uint8_t *values)
{
    uint8_t tx[SI522A_FIFO_SIZE + 2];
    tx[0] = (uint8_t)((reg << 1) & 0x7E);
    for (uint8_t i = 0; i < count; i++) {
        tx[1 + i] = values[i];
    }
    cs_low();
    spi_transfer_buf(tx, NULL, (size_t)count + 1);
    cs_high();
}

/*
 * 连续读同一个寄存器（burst）。
 * rx_align != 0 时，values[0] 里已有的低位会保留，只覆盖 rx_align..7 位（与 MFRC522 库一致）。
 */
static void read_register_burst_ex(uint8_t reg, uint8_t count, uint8_t *values, uint8_t rx_align)
{
    if (count == 0) {
        return;
    }
    uint8_t address = (uint8_t)(((reg << 1) & 0x7E) | 0x80);
    uint8_t index = 0;
    count--;

    if (rx_align == 0) {
        /* 与 MFRC522 库一致：先发 1 次地址（哑元），再发 count 次地址把数据时钟出来，最后发 0x00 结束 */
        uint8_t tx[SI522A_FIFO_SIZE + 2];
        uint8_t rx[SI522A_FIFO_SIZE + 2];
        for (uint8_t i = 0; i <= count; i++) { /* count = n-1，共 n 次地址 */
            tx[i] = address;
        }
        tx[count + 1] = 0x00;
        cs_low();
        spi_transfer_buf(tx, rx, (size_t)count + 2);
        cs_high();
        for (uint8_t i = 0; i <= count; i++) {
            values[i] = rx[i + 1];
        }
        return;
    }

    /* rx_align != 0：逐字节方式（只用于选卡时对齐位） */
    cs_low();
    (void)spi_transfer_byte(address); /* 哑元 */
    {
        uint8_t mask = (uint8_t)((0xFF << rx_align) & 0xFF);
        uint8_t value = spi_transfer_byte(address);
        values[0] = (uint8_t)((values[0] & ~mask) | (value & mask));
        index++;
    }
    while (index < count) {
        values[index] = spi_transfer_byte(address);
        index++;
    }
    values[index] = spi_transfer_byte(0x00);
    cs_high();
}

void si522a_set_register_bit_mask(uint8_t reg, uint8_t mask)
{
    uint8_t tmp = si522a_read_register(reg);
    si522a_write_register(reg, (uint8_t)(tmp | mask));
}

void si522a_clear_register_bit_mask(uint8_t reg, uint8_t mask)
{
    uint8_t tmp = si522a_read_register(reg);
    si522a_write_register(reg, (uint8_t)(tmp & ~mask));
}

/* ============================ CRC ============================ */

si522a_status_t si522a_calculate_crc(const uint8_t *data, uint8_t length, uint8_t *result)
{
    si522a_write_register(SI522A_REG_COMMAND, SI522A_CMD_IDLE);
    si522a_write_register(SI522A_REG_DIV_IRQ, 0x04);          /* 清 CRCIRq 标志 */
    si522a_write_register(SI522A_REG_FIFO_LEVEL, 0x80);       /* 清 FIFO */
    write_register_burst(SI522A_REG_FIFO_DATA, length, data);
    si522a_write_register(SI522A_REG_COMMAND, SI522A_CMD_CALC_CRC);

    int64_t deadline = esp_timer_get_time() + 89000; /* 最多等 89ms */
    while (esp_timer_get_time() < deadline) {
        uint8_t n = si522a_read_register(SI522A_REG_DIV_IRQ);
        if (n & 0x04) { /* CRCIRq = 计算完成 */
            si522a_write_register(SI522A_REG_COMMAND, SI522A_CMD_IDLE);
            result[0] = si522a_read_register(SI522A_REG_CRC_RESULT_L);
            result[1] = si522a_read_register(SI522A_REG_CRC_RESULT_H);
            return SI522A_OK;
        }
    }
    return SI522A_TIMEOUT;
}

/* ============================ 芯片控制 ============================ */

void si522a_reset(void)
{
    si522a_write_register(SI522A_REG_COMMAND, SI522A_CMD_SOFT_RESET);
    for (uint8_t count = 0; count < 3; count++) {
        vTaskDelay(pdMS_TO_TICKS(50));
        if (!(si522a_read_register(SI522A_REG_COMMAND) & (1 << 4))) { /* PowerDown 已清 */
            break;
        }
    }
}

void si522a_antenna_on(void)
{
    uint8_t value = si522a_read_register(SI522A_REG_TX_CONTROL);
    if ((value & 0x03) != 0x03) {
        si522a_write_register(SI522A_REG_TX_CONTROL, (uint8_t)(value | 0x03));
    }
}

void si522a_antenna_off(void)
{
    si522a_clear_register_bit_mask(SI522A_REG_TX_CONTROL, 0x03);
}

uint8_t si522a_get_antenna_gain(void)
{
    return (uint8_t)(si522a_read_register(SI522A_REG_RF_CFG) & (0x07 << 4));
}

void si522a_set_antenna_gain(uint8_t mask)
{
    if (si522a_get_antenna_gain() != mask) {
        si522a_clear_register_bit_mask(SI522A_REG_RF_CFG, (0x07 << 4));
        si522a_set_register_bit_mask(SI522A_REG_RF_CFG, (uint8_t)(mask & (0x07 << 4)));
    }
}

/* 硬复位：CS 保持高，RST 低 2ms -> 高 50ms。
 * 参考板 P101 没有复位脚时（BOARD_NFC_RST_GPIO=-1）退化为软复位。 */
void si522a_hard_reset(void)
{
#if (SI522A_PIN_RST >= 0)
    gpio_set_level(SI522A_PIN_CS, 1);
    gpio_set_level(SI522A_PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(2));
    gpio_set_level(SI522A_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(50));
#else
    si522a_reset();
#endif
}

/* Reader 模式初始化（对应 ST 官方例程 M500PcdConfigISOTypeA）：
 * ACD 唤醒后、退出 ACD 后读卡之前调用。 */
void si522a_reader_config_a(void)
{
    /* BUG-07：退出 ACD 后必须清 ACD/看门狗中断使能，否则 Reader 读卡期间
     * 还会被 ACD 中断打断（多跑一轮读卡、串口刷"没读到 UID"）。 */
    si522a_write_register(SI522A_REG_DIV_IRQ, 0x60);
    si522a_write_register(SI522A_REG_DIV_IEN, 0x00);

    si522a_clear_register_bit_mask(SI522A_REG_STATUS2, 0x08);  /* Crypto1Off */
    si522a_set_register_bit_mask(SI522A_REG_COM_IEN, 0x80);    /* IRqInv：中断低有效 */

    /* ACD 前做过硬复位，下面这些"发卡收发时序"寄存器必须重新配置，
     * 否则收发定时器重装值为 0，REQA/选卡会立刻超时（表现为有卡也读不到 UID）。 */
    si522a_write_register(SI522A_REG_TX_MODE, 0x00);           /* 106 kBd */
    si522a_write_register(SI522A_REG_RX_MODE, 0x00);
    si522a_write_register(SI522A_REG_MOD_WIDTH, 0x26);         /* ModWidth 复位值 */
    si522a_write_register(SI522A_REG_T_MODE, 0x80);            /* TAuto=1 */
    si522a_write_register(SI522A_REG_T_PRESCALER, 0xA9);       /* 40kHz 定时器 */
    si522a_write_register(SI522A_REG_T_RELOAD_H, 0x03);        /* 1000 => 25ms 超时 */
    si522a_write_register(SI522A_REG_T_RELOAD_L, 0xE8);

    si522a_write_register(SI522A_REG_MODE, 0x3D);              /* CRC 预置 0x6363 */
    si522a_write_register(SI522A_REG_RX_SEL, 0x86);
    si522a_write_register(SI522A_REG_RF_CFG, 0x58);
    si522a_write_register(SI522A_REG_TX_ASK, 0x40);            /* 100% ASK */
    si522a_write_register(SI522A_REG_TX_MODE, 0x00);           /* 106 kBd */
    si522a_write_register(SI522A_REG_RX_MODE, 0x00);
    si522a_write_register(SI522A_REG_CONTROL, 0x10);           /* TStartNow=0 */

    si522a_antenna_on();
    vTaskDelay(pdMS_TO_TICKS(1));                              /* 例程 delay 400us */
}

/* 芯片寄存器初始化（软复位之后调用，参照 MFRC522 库 PCD_Init） */
static void chip_init(void)
{
    si522a_reset();

    si522a_write_register(SI522A_REG_TX_MODE, 0x00);        /* 106 kBd */
    si522a_write_register(SI522A_REG_RX_MODE, 0x00);
    si522a_write_register(SI522A_REG_MOD_WIDTH, 0x26);      /* ModWidth 复位值 */

    si522a_write_register(SI522A_REG_T_MODE, 0x80);         /* TAuto=1：发送结束后定时器自动启动 */
    si522a_write_register(SI522A_REG_T_PRESCALER, 0xA9);    /* 预分频 0xA9 => 定时器 40kHz（25us） */
    si522a_write_register(SI522A_REG_T_RELOAD_H, 0x03);     /* 重装值 0x3E8 = 1000 => 超时 25ms */
    si522a_write_register(SI522A_REG_T_RELOAD_L, 0xE8);

    si522a_write_register(SI522A_REG_TX_ASK, 0x40);         /* 100% ASK 调制 */
    si522a_write_register(SI522A_REG_MODE, 0x3D);           /* CRC 预置值 0x6363 */

    si522a_antenna_on();
}

esp_err_t si522a_init(void)
{
    esp_err_t err;

    if (!s_initialized) {
        uint64_t out_mask = (1ULL << SI522A_PIN_CS);
#if (SI522A_PIN_RST >= 0)
        out_mask |= (1ULL << SI522A_PIN_RST);
#endif
        gpio_config_t io = {0};
        io.pin_bit_mask = out_mask;
        io.mode = GPIO_MODE_OUTPUT;
        io.pull_up_en = GPIO_PULLUP_DISABLE;
        io.pull_down_en = GPIO_PULLDOWN_DISABLE;
        io.intr_type = GPIO_INTR_DISABLE;
        err = gpio_config(&io);
        if (err != ESP_OK) {
            return err;
        }

        /* H2.8 IRQ -> GPIO1：输入 + 上拉，ACD 中断低电平有效 */
        gpio_config_t irq_io = {0};
        irq_io.pin_bit_mask = (1ULL << SI522A_PIN_IRQ);
        irq_io.mode = GPIO_MODE_INPUT;
        irq_io.pull_up_en = GPIO_PULLUP_ENABLE;
        irq_io.pull_down_en = GPIO_PULLDOWN_DISABLE;
        irq_io.intr_type = GPIO_INTR_DISABLE;
        err = gpio_config(&irq_io);
        if (err != ESP_OK) {
            return err;
        }

        /* 片选默认高，然后硬复位（NRSTPD 必须保持高电平） */
        gpio_set_level(SI522A_PIN_CS, 1);
        si522a_hard_reset();

        spi_bus_config_t buscfg = {0};
        buscfg.mosi_io_num = SI522A_PIN_MOSI;
        buscfg.miso_io_num = SI522A_PIN_MISO;
        buscfg.sclk_io_num = SI522A_PIN_SCK;
        buscfg.quadwp_io_num = -1;
        buscfg.quadhd_io_num = -1;
        buscfg.max_transfer_sz = 128;

        err = spi_bus_initialize(SI522A_HOST, &buscfg, SPI_DMA_CH_AUTO);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            return err;
        }

        /* H2 未插模块时避免 MISO 浮空。 */
        err = gpio_pullup_en(SI522A_PIN_MISO);
        if (err != ESP_OK) {
            return err;
        }
        spi_device_interface_config_t devcfg = {0};
        devcfg.clock_speed_hz = SI522A_SPI_CLOCK_HZ;
        devcfg.mode = 0;            /* CPOL=0, CPHA=0 */
        devcfg.spics_io_num = -1;   /* 片选用 GPIO 软件控制 */
        devcfg.queue_size = 4;
        err = spi_bus_add_device(SI522A_HOST, &devcfg, &s_spi);
        if (err != ESP_OK) {
            return err;
        }
        s_initialized = true;
    } else {
        /* 重复调用：再硬复位一次 */
        gpio_set_level(SI522A_PIN_CS, 1);
        si522a_hard_reset();
    }

    chip_init();
    return ESP_OK;
}

/* ============================ 与 PICC 通信 ============================ */

/*
 * 执行一条命令：把 send_data 写入 FIFO，启动 command，等待 wait_irq 指定的中断位，
 * 然后（可选）把 FIFO 里的应答取回。移植自 MFRC522 库 PCD_CommunicateWithPICC。
 */
static si522a_status_t communicate_with_picc(uint8_t command, uint8_t wait_irq,
                                             const uint8_t *send_data, uint8_t send_len,
                                             uint8_t *back_data, uint8_t *back_len,
                                             uint8_t *valid_bits, uint8_t rx_align, bool check_crc)
{
    uint8_t tx_last_bits = valid_bits ? *valid_bits : 0;
    uint8_t bit_framing = (uint8_t)((rx_align << 4) + tx_last_bits);

    si522a_write_register(SI522A_REG_COMMAND, SI522A_CMD_IDLE);
    si522a_write_register(SI522A_REG_COM_IRQ, 0x7F);   /* 清 7 个中断标志 */
    si522a_write_register(SI522A_REG_FIFO_LEVEL, 0x80);/* 清 FIFO */
    if (send_len > 0) {
        write_register_burst(SI522A_REG_FIFO_DATA, send_len, send_data);
    }
    si522a_write_register(SI522A_REG_BIT_FRAMING, bit_framing);
    si522a_write_register(SI522A_REG_COMMAND, command);
    if (command == SI522A_CMD_TRANSCEIVE) {
        si522a_set_register_bit_mask(SI522A_REG_BIT_FRAMING, 0x80); /* StartSend=1 */
    }

    bool completed = false;
    int64_t deadline = esp_timer_get_time() + 36000; /* 最多 36ms */
    while (esp_timer_get_time() < deadline) {
        uint8_t n = si522a_read_register(SI522A_REG_COM_IRQ);
        if (n & wait_irq) {
            completed = true;
            break;
        }
        if (n & 0x01) { /* TimerIRq：25ms 内没收到应答 */
            return SI522A_TIMEOUT;
        }
    }
    if (!completed) {
        return SI522A_TIMEOUT;
    }

    uint8_t error = si522a_read_register(SI522A_REG_ERROR);
    if (error & 0x13) { /* BufferOvfl / ParityErr / ProtocolErr */
        return SI522A_ERR;
    }

    uint8_t last_bits = 0;
    if (back_data != NULL && back_len != NULL) {
        uint8_t n = si522a_read_register(SI522A_REG_FIFO_LEVEL);
        if (n > *back_len) {
            return SI522A_NO_ROOM;
        }
        *back_len = n;
        read_register_burst_ex(SI522A_REG_FIFO_DATA, n, back_data, rx_align);
        last_bits = (uint8_t)(si522a_read_register(SI522A_REG_CONTROL) & 0x07);
        if (valid_bits != NULL) {
            *valid_bits = last_bits;
        }
    }

    if (error & 0x08) { /* CollErr */
        return SI522A_COLLISION;
    }

    if (back_data != NULL && back_len != NULL && check_crc) {
        if (*back_len == 1 && last_bits == 4) { /* MIFARE NAK */
            return SI522A_MIFARE_NACK;
        }
        if (*back_len < 2 || last_bits != 0) {
            return SI522A_CRC_WRONG;
        }
        uint8_t control[2];
        si522a_status_t status = si522a_calculate_crc(back_data, (uint8_t)(*back_len - 2), control);
        if (status != SI522A_OK) {
            return status;
        }
        if (back_data[*back_len - 2] != control[0] || back_data[*back_len - 1] != control[1]) {
            return SI522A_CRC_WRONG;
        }
    }

    return SI522A_OK;
}

/* 收发数据（PCD_Transceive） */
static si522a_status_t transceive_data(const uint8_t *send_data, uint8_t send_len,
                                       uint8_t *back_data, uint8_t *back_len,
                                       uint8_t *valid_bits, uint8_t rx_align, bool check_crc)
{
    return communicate_with_picc(SI522A_CMD_TRANSCEIVE, 0x30, /* RxIRq + IdleIRq */
                                 send_data, send_len, back_data, back_len,
                                 valid_bits, rx_align, check_crc);
}

/* ============================ 寻卡 / 选卡 ============================ */

static si522a_status_t picc_reqa_or_wupa(uint8_t command, uint8_t *buffer_atqa, uint8_t *buffer_size)
{
    if (buffer_atqa == NULL || *buffer_size < 2) {
        return SI522A_NO_ROOM;
    }
    /* ValuesAfterColl=1：冲突后的位清零 */
    si522a_clear_register_bit_mask(SI522A_REG_COLL, 0x80);

    uint8_t valid_bits = 7; /* REQA/WUPA = 7 bit 短帧 */
    si522a_status_t status = transceive_data(&command, 1, buffer_atqa, buffer_size,
                                             &valid_bits, 0, false);
    if (status != SI522A_OK) {
        return status;
    }
    if (*buffer_size != 2 || valid_bits != 0) {
        return SI522A_ERR;
    }
    return SI522A_OK;
}

si522a_status_t si522a_picc_request_a(uint8_t *buffer_atqa, uint8_t *buffer_size)
{
    return picc_reqa_or_wupa(PICC_CMD_REQA, buffer_atqa, buffer_size);
}

si522a_status_t si522a_picc_wakeup_a(uint8_t *buffer_atqa, uint8_t *buffer_size)
{
    return picc_reqa_or_wupa(PICC_CMD_WUPA, buffer_atqa, buffer_size);
}

/* 选卡（防冲撞 + SELECT），移植自 MFRC522 库 PICC_Select */
si522a_status_t si522a_picc_select(si522a_uid_t *uid, uint8_t valid_bits)
{
    if (uid == NULL || valid_bits > 80) {
        return SI522A_INVALID;
    }

    bool uid_complete = false;
    bool select_done;
    bool use_cascade_tag;
    uint8_t cascade_level = 1;
    si522a_status_t result;
    uint8_t count;
    uint8_t check_bit;
    uint8_t index;
    uint8_t uid_index;
    int8_t current_level_known_bits;
    uint8_t buffer[9];
    uint8_t buffer_used;
    uint8_t rx_align;
    uint8_t tx_last_bits;
    uint8_t *response_buffer;
    uint8_t response_length;

    si522a_clear_register_bit_mask(SI522A_REG_COLL, 0x80);

    while (!uid_complete) {
        switch (cascade_level) {
        case 1:
            buffer[0] = PICC_CMD_SEL_CL1;
            uid_index = 0;
            use_cascade_tag = (valid_bits != 0) && (uid->size > 4);
            break;
        case 2:
            buffer[0] = PICC_CMD_SEL_CL2;
            uid_index = 3;
            use_cascade_tag = (valid_bits != 0) && (uid->size > 7);
            break;
        case 3:
            buffer[0] = PICC_CMD_SEL_CL3;
            uid_index = 6;
            use_cascade_tag = false;
            break;
        default:
            return SI522A_INTERNAL_ERR;
        }

        current_level_known_bits = (int8_t)(valid_bits - 8 * uid_index);
        if (current_level_known_bits < 0) {
            current_level_known_bits = 0;
        }

        index = 2;
        if (use_cascade_tag) {
            buffer[index++] = PICC_CMD_CT;
        }
        {
            uint8_t bytes_to_copy =
                (uint8_t)(current_level_known_bits / 8 + ((current_level_known_bits % 8) ? 1 : 0));
            if (bytes_to_copy) {
                uint8_t max_bytes = use_cascade_tag ? 3 : 4;
                if (bytes_to_copy > max_bytes) {
                    bytes_to_copy = max_bytes;
                }
                for (count = 0; count < bytes_to_copy; count++) {
                    buffer[index++] = uid->uid_byte[uid_index + count];
                }
            }
        }
        if (use_cascade_tag) {
            current_level_known_bits += 8; /* CT 也算 8 bit */
        }

        select_done = false;
        while (!select_done) {
            if (current_level_known_bits >= 32) {
                /* SELECT：7 个整字节 + BCC + CRC_A */
                buffer[1] = 0x70;
                buffer[6] = (uint8_t)(buffer[2] ^ buffer[3] ^ buffer[4] ^ buffer[5]);
                result = si522a_calculate_crc(buffer, 7, &buffer[7]);
                if (result != SI522A_OK) {
                    return result;
                }
                tx_last_bits = 0;
                buffer_used = 9;
                response_buffer = &buffer[6];
                response_length = 3;
            } else {
                /* ANTICOLLISION */
                tx_last_bits = (uint8_t)(current_level_known_bits % 8);
                count = (uint8_t)(current_level_known_bits / 8);
                index = (uint8_t)(2 + count);
                buffer[1] = (uint8_t)((index << 4) + tx_last_bits);
                buffer_used = (uint8_t)(index + (tx_last_bits ? 1 : 0));
                response_buffer = &buffer[index];
                response_length = (uint8_t)(sizeof(buffer) - index);
            }

            rx_align = tx_last_bits;
            si522a_write_register(SI522A_REG_BIT_FRAMING,
                                  (uint8_t)((rx_align << 4) + tx_last_bits));

            result = transceive_data(buffer, buffer_used, response_buffer, &response_length,
                                     &tx_last_bits, rx_align, false);

            if (result == SI522A_COLLISION) {
                uint8_t coll = si522a_read_register(SI522A_REG_COLL);
                if (coll & 0x20) { /* CollPosNotValid */
                    return SI522A_COLLISION;
                }
                uint8_t collision_pos = (uint8_t)(coll & 0x1F);
                if (collision_pos == 0) {
                    collision_pos = 32;
                }
                if (collision_pos <= (uint8_t)current_level_known_bits) {
                    return SI522A_INTERNAL_ERR;
                }
                current_level_known_bits = (int8_t)collision_pos;
                count = (uint8_t)(current_level_known_bits % 8);
                check_bit = (uint8_t)((current_level_known_bits - 1) % 8);
                index = (uint8_t)(1 + (current_level_known_bits / 8) + (count ? 1 : 0));
                buffer[index] |= (uint8_t)(1 << check_bit);
            } else if (result != SI522A_OK) {
                return result;
            } else {
                if (current_level_known_bits >= 32) {
                    select_done = true;
                } else {
                    current_level_known_bits = 32; /* 这一级的 32 bit 已收全，再发 SELECT */
                }
            }
        }

        /* 把这一级收到的 UID 拷贝到 uid */
        index = (buffer[2] == PICC_CMD_CT) ? 3 : 2;
        count = (buffer[2] == PICC_CMD_CT) ? 3 : 4;
        for (uint8_t i = 0; i < count; i++) {
            uid->uid_byte[uid_index + i] = buffer[index++];
        }

        if (response_length != 3 || tx_last_bits != 0) {
            return SI522A_ERR;
        }
        result = si522a_calculate_crc(response_buffer, 1, &buffer[2]);
        if (result != SI522A_OK) {
            return result;
        }
        if (buffer[2] != response_buffer[1] || buffer[3] != response_buffer[2]) {
            return SI522A_CRC_WRONG;
        }

        if (response_buffer[0] & 0x04) { /* Cascade bit：UID 还没完 */
            cascade_level++;
        } else {
            uid_complete = true;
            uid->sak = response_buffer[0];
        }
    }

    uid->size = (uint8_t)(3 * cascade_level + 1);
    return SI522A_OK;
}

si522a_status_t si522a_picc_halt_a(void)
{
    uint8_t buffer[4];
    buffer[0] = PICC_CMD_HLTA;
    buffer[1] = 0x00;
    si522a_status_t result = si522a_calculate_crc(buffer, 2, &buffer[2]);
    if (result != SI522A_OK) {
        return result;
    }
    /* HALT 正确时卡片不回应 => 只有 TIMEOUT 才算成功 */
    result = transceive_data(buffer, 4, NULL, NULL, NULL, 0, false);
    if (result == SI522A_TIMEOUT) {
        return SI522A_OK;
    }
    if (result == SI522A_OK) {
        return SI522A_ERR;
    }
    return result;
}

bool si522a_picc_is_new_card_present(void)
{
    uint8_t atqa[2];
    uint8_t size = sizeof(atqa);

    /* 复位波特率相关寄存器（与库一致） */
    si522a_write_register(SI522A_REG_TX_MODE, 0x00);
    si522a_write_register(SI522A_REG_RX_MODE, 0x00);
    si522a_write_register(SI522A_REG_MOD_WIDTH, 0x26);

    si522a_status_t result = si522a_picc_request_a(atqa, &size);
    return (result == SI522A_OK || result == SI522A_COLLISION);
}

bool si522a_picc_read_card_serial(si522a_uid_t *uid)
{
    return si522a_picc_select(uid, 0) == SI522A_OK;
}

/* ============================ MIFARE Classic ============================ */

si522a_status_t si522a_pcd_authenticate(uint8_t command, uint8_t block_addr,
                                        const si522a_key_t *key, const si522a_uid_t *uid)
{
    uint8_t send_data[12];
    if (key == NULL || uid == NULL || uid->size < 4) {
        return SI522A_INVALID;
    }
    send_data[0] = command;
    send_data[1] = block_addr;
    for (uint8_t i = 0; i < MF_KEY_SIZE; i++) {
        send_data[2 + i] = key->key_byte[i];
    }
    /* 用 UID 的最后 4 字节参与认证 */
    for (uint8_t i = 0; i < 4; i++) {
        send_data[8 + i] = uid->uid_byte[i + uid->size - 4];
    }
    return communicate_with_picc(SI522A_CMD_MF_AUTHENT, 0x10 /* IdleIRq */,
                                 send_data, sizeof(send_data), NULL, NULL, NULL, 0, false);
}

void si522a_pcd_stop_crypto1(void)
{
    si522a_clear_register_bit_mask(SI522A_REG_STATUS2, 0x08); /* 清 MFCrypto1On */
}

/* MIFARE 读写用的底层收发：自动加 CRC_A，并检查卡片回复的 4 bit ACK */
static si522a_status_t pcd_mifare_transceive(const uint8_t *send_data, uint8_t send_len,
                                             bool accept_timeout)
{
    uint8_t cmd_buffer[18];
    if (send_data == NULL || send_len > 16) {
        return SI522A_INVALID;
    }
    memcpy(cmd_buffer, send_data, send_len);
    si522a_status_t status = si522a_calculate_crc(cmd_buffer, send_len, &cmd_buffer[send_len]);
    if (status != SI522A_OK) {
        return status;
    }
    send_len = (uint8_t)(send_len + 2);

    uint8_t cmd_buffer_size = sizeof(cmd_buffer);
    uint8_t valid_bits = 0;
    status = communicate_with_picc(SI522A_CMD_TRANSCEIVE, 0x30, cmd_buffer, send_len,
                                   cmd_buffer, &cmd_buffer_size, &valid_bits, 0, false);
    if (accept_timeout && status == SI522A_TIMEOUT) {
        return SI522A_OK;
    }
    if (status != SI522A_OK) {
        return status;
    }
    if (cmd_buffer_size != 1 || valid_bits != 4) {
        return SI522A_ERR;
    }
    if (cmd_buffer[0] != MF_ACK) {
        return SI522A_MIFARE_NACK;
    }
    return SI522A_OK;
}

si522a_status_t si522a_mifare_read(uint8_t block_addr, uint8_t *buffer, uint8_t *buffer_size)
{
    if (buffer == NULL || buffer_size == NULL || *buffer_size < 18) {
        return SI522A_NO_ROOM;
    }
    buffer[0] = PICC_CMD_MF_READ;
    buffer[1] = block_addr;
    si522a_status_t status = si522a_calculate_crc(buffer, 2, &buffer[2]);
    if (status != SI522A_OK) {
        return status;
    }
    return communicate_with_picc(SI522A_CMD_TRANSCEIVE, 0x30, buffer, 4,
                                 buffer, buffer_size, NULL, 0, true);
}

si522a_status_t si522a_mifare_write(uint8_t block_addr, const uint8_t *buffer, uint8_t buffer_size)
{
    if (buffer == NULL || buffer_size < 16) {
        return SI522A_INVALID;
    }
    /* 第一步：告诉卡片要写哪个块 */
    uint8_t cmd[2];
    cmd[0] = PICC_CMD_MF_WRITE;
    cmd[1] = block_addr;
    si522a_status_t status = pcd_mifare_transceive(cmd, 2, false);
    if (status != SI522A_OK) {
        return status;
    }
    /* 第二步：发送 16 字节数据 */
    return pcd_mifare_transceive(buffer, 16, false);
}

/* ============================ 辅助 ============================ */

uint8_t si522a_picc_get_type(uint8_t sak)
{
    sak &= 0x7F;
    switch (sak) {
    case 0x04: return SI522A_PICC_TYPE_NOT_COMPLETE;
    case 0x09: return SI522A_PICC_TYPE_MIFARE_MINI;
    case 0x08: return SI522A_PICC_TYPE_MIFARE_1K;
    case 0x18: return SI522A_PICC_TYPE_MIFARE_4K;
    case 0x00: return SI522A_PICC_TYPE_MIFARE_UL;
    case 0x10:
    case 0x11: return SI522A_PICC_TYPE_MIFARE_PLUS;
    case 0x01: return SI522A_PICC_TYPE_TNP3XXX;
    case 0x20: return SI522A_PICC_TYPE_ISO_14443_4;
    case 0x40: return SI522A_PICC_TYPE_ISO_18092;
    default:   return SI522A_PICC_TYPE_UNKNOWN;
    }
}

const char *si522a_picc_get_type_name(uint8_t type)
{
    switch (type) {
    case SI522A_PICC_TYPE_ISO_14443_4:   return "PICC compliant with ISO/IEC 14443-4";
    case SI522A_PICC_TYPE_ISO_18092:     return "PICC compliant with ISO/IEC 18092 (NFC)";
    case SI522A_PICC_TYPE_MIFARE_MINI:   return "MIFARE Mini, 320 bytes";
    case SI522A_PICC_TYPE_MIFARE_1K:     return "MIFARE 1KB";
    case SI522A_PICC_TYPE_MIFARE_4K:     return "MIFARE 4KB";
    case SI522A_PICC_TYPE_MIFARE_UL:     return "MIFARE Ultralight or Ultralight C";
    case SI522A_PICC_TYPE_MIFARE_PLUS:   return "MIFARE Plus";
    case SI522A_PICC_TYPE_MIFARE_DESFIRE:return "MIFARE DESFire";
    case SI522A_PICC_TYPE_TNP3XXX:       return "MIFARE TNP3XXX";
    case SI522A_PICC_TYPE_NOT_COMPLETE:  return "SAK indicates UID is not complete.";
    case SI522A_PICC_TYPE_UNKNOWN:
    default:                             return "Unknown type";
    }
}

const char *si522a_status_name(si522a_status_t status)
{
    switch (status) {
    case SI522A_OK:            return "Success.";
    case SI522A_ERR:           return "Error in communication.";
    case SI522A_COLLISION:     return "Collision detected.";
    case SI522A_TIMEOUT:       return "Timeout in communication.";
    case SI522A_NO_ROOM:       return "A buffer is not big enough.";
    case SI522A_INTERNAL_ERR:  return "Internal error in the code. Should not happen.";
    case SI522A_INVALID:       return "Invalid argument.";
    case SI522A_CRC_WRONG:     return "The CRC_A does not match.";
    case SI522A_MIFARE_NACK:   return "A MIFARE PICC responded with NAK.";
    default:                   return "Unknown error";
    }
}
