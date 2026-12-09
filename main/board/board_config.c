#include "board_config.h"
#include "esp_log.h"
#include "driver/gpio.h"

static const char *TAG = "board";

void board_config_print(void)
{
    ESP_LOGI(TAG, "板级配置: %s (%s)", BOARD_NAME, BOARD_TARGET_CHIP);
    ESP_LOGI(TAG, "压力: ADC1_CH%d GPIO%d, IRQ GPIO%d, PWR GPIO%d, Vref %dmV, R103 %dΩ",
             BOARD_PRESSURE_ADC_CHANNEL, BOARD_PRESSURE_ADC_GPIO,
             BOARD_PRESSURE_IRQ_GPIO, BOARD_PRESSURE_POWER_GPIO,
             BOARD_PRESSURE_VREF_MV, BOARD_PRESSURE_R_PULLUP_OHM);
    ESP_LOGI(TAG, "压力判定: 坐下 G>=%.0fµS / 离开 G<=%.0fµS, 采样周期 %dms (稳定 %dms)",
             (double)BOARD_PRESSURE_PRESS_G_US, (double)BOARD_PRESSURE_LEAVE_G_US,
             CHAIR_SAMPLE_PERIOD_MS, BOARD_PRESSURE_SETTLE_MS);
    ESP_LOGI(TAG, "NFC : SCK=%d MOSI=%d MISO=%d CS=%d IRQ=%d RST=%d, SPI %dHz",
             BOARD_NFC_SCK_GPIO, BOARD_NFC_MOSI_GPIO, BOARD_NFC_MISO_GPIO,
             BOARD_NFC_CS_GPIO, BOARD_NFC_IRQ_GPIO, BOARD_NFC_RST_GPIO,
             BOARD_NFC_SPI_CLOCK_HZ);
    ESP_LOGI(TAG, "电池: %s, 低电 %d%%, 严重 %d%%, 更换 %dmV",
             BOARD_HAS_BATTERY_ADC ? "ADC 采样" : "UNSUPPORTED(参考板无采样通路)",
             BOARD_BATTERY_LOW_PERCENT, BOARD_BATTERY_CRIT_PERCENT,
             BOARD_BATTERY_REPLACE_MV);
    ESP_LOGI(TAG, "蜂鸣器: %s, GPIO%d, %s触发, %s, 节拍 %dms",
             BOARD_HAS_BUZZER ? "有" : "无",
             BOARD_BUZZER_GPIO,
             BOARD_BUZZER_ACTIVE_LOW ? "低电平" : "高电平",
             BOARD_BUZZER_PASSIVE ? "无源(PWM 2.7kHz)" : "有源",
             BOARD_BUZZER_TICK_MS);
    ESP_LOGI(TAG, "ACD : 轮询 %dms, 灵敏度 0x%02x, 模式 0x%02x",
             BOARD_ACD_POLL_MS, BOARD_ACD_SENSITIVITY, BOARD_ACD_MODE_REG);
}
