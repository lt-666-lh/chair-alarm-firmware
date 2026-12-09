/**
 * wake_manager.c - 深睡与唤醒原因管理
 */
#include "wake_manager.h"

#include "board_config.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "si522a.h"

static const char *TAG = "wake";

/* ESP32-C3 能做深睡唤醒的 RTC GPIO 只有 GPIO0~GPIO5 */
#define WAKE_RTC_GPIO_MAX 5

wake_cause_t wake_manager_get_cause(void)
{
    esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();

    if (cause == ESP_SLEEP_WAKEUP_UNDEFINED) {
        return WAKE_CAUSE_COLD;
    }
    /* 注意：ESP_SLEEP_WAKEUP_GPIO 是枚举而不是宏，不能写 #ifdef，
     * 否则会被编译掉、深睡唤醒会被误判成"其他" */
    if (cause == ESP_SLEEP_WAKEUP_GPIO) {
        return WAKE_CAUSE_NFC_IRQ;
    }
    return WAKE_CAUSE_OTHER;
}

esp_err_t wake_manager_enter_deep_sleep(void)
{
    if (SI522A_PIN_IRQ < 0 || SI522A_PIN_IRQ > WAKE_RTC_GPIO_MAX) {
        ESP_LOGE(TAG, "GPIO%d 不是 ESP32-C3 的 RTC GPIO（只有 GPIO0~GPIO5 能做深睡唤醒）",
                 SI522A_PIN_IRQ);
        return ESP_ERR_INVALID_ARG;
    }

    /* 深睡期间 ESP32 的 GPIO 会被隔离，必须锁存输出电平：
     *  - CS 保持高：避免模块把浮空片选当成"选中"
     *  - RST 保持高：否则模块进入掉电/复位，ACD 停止工作 */
    gpio_set_level(SI522A_PIN_CS, 1);
    gpio_hold_en(SI522A_PIN_CS);
#if (SI522A_PIN_RST >= 0)
    gpio_set_level(SI522A_PIN_RST, 1);
    gpio_hold_en(SI522A_PIN_RST);
#endif
    /* ESP32-C3 的数字 GPIO 单靠 gpio_hold_en 在深睡期间保不住电平，
     * 必须再开全局深睡保持，否则 CS/RST 在深睡时浮空，模块会被噪声复位：
     * 表现为唤醒后第一次读 VersionReg 得到 0xFF。 */
    gpio_deep_sleep_hold_en();

    /* IRQ 是输入脚：模块 IRQ 低有效、且可能是开漏输出，深睡时数字 GPIO 被隔离后
     * 若不加上拉会浮空，噪声会导致每次睡下立刻被"唤醒"（实测曾 120 秒唤醒 85 次）。
     * 用 sleep 配置把该脚在睡眠期间固定为输入+上拉。 */
    gpio_sleep_sel_en(SI522A_PIN_IRQ);
    gpio_sleep_set_direction(SI522A_PIN_IRQ, GPIO_MODE_INPUT);
    gpio_sleep_set_pull_mode(SI522A_PIN_IRQ, GPIO_PULLUP_ONLY);

    ESP_LOGI(TAG, "入睡前 IRQ(GPIO%d) 电平=%d（应高电平，低电平说明模块已触发）",
             SI522A_PIN_IRQ, gpio_get_level(SI522A_PIN_IRQ));

    /* Si522A IRQ 为低有效，且会保持到 MCU 读 DivIrqReg 清零，适合做电平唤醒 */
    esp_err_t err = esp_deep_sleep_enable_gpio_wakeup(1ULL << SI522A_PIN_IRQ,
                                                      ESP_GPIO_WAKEUP_GPIO_LOW);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "配置 GPIO%d 深睡唤醒失败: %s", SI522A_PIN_IRQ, esp_err_to_name(err));
        return err;
    }

    /* 调试开关：加一个定时唤醒，用来在无真卡的情况下验证"唤醒后 SPI/读卡路径" */
#if (BOARD_DEBUG_TIMER_WAKE_S > 0)
    esp_sleep_enable_timer_wakeup((uint64_t)BOARD_DEBUG_TIMER_WAKE_S * 1000000ULL);
    ESP_LOGW(TAG, "调试：启用 %d 秒定时唤醒（验证唤醒路径用，正式固件应关闭）",
             BOARD_DEBUG_TIMER_WAKE_S);
#endif

    ESP_LOGI(TAG, "进入深睡，等待 GPIO%d（NFC IRQ）低电平唤醒...", SI522A_PIN_IRQ);
    esp_deep_sleep_start();
    return ESP_OK; /* 不会执行到这里 */
}
