#include <esp_log.h>
#include <esp_err.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <driver/gpio.h>
#include <esp_event.h>
#include <esp_netif.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "application.h"

#if CONFIG_BOARD_TYPE_ESP_VOCAT
#include "boards/esp-vocat/config.h"
#elif CONFIG_BOARD_TYPE_CYBER_VOCAT
#include "boards/cyber-vocat/config.h"
#elif CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
#include "boards/esp-vocat-v1_2/config.h"
#endif

#define TAG "main"

static uint64_t MakeGpioPinMask(gpio_num_t gpio)
{
    return 1ULL << static_cast<unsigned>(gpio);
}

#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
static void LatchVocatPowerEarly()
{
    gpio_config_t io_conf = {};
    io_conf.intr_type = GPIO_INTR_DISABLE;
    io_conf.mode = GPIO_MODE_OUTPUT;
    if (PG2_HOLD_GPIO == GPIO_NUM_NC) {
        return;
    }
    io_conf.pin_bit_mask = MakeGpioPinMask(PG2_HOLD_GPIO);
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
    gpio_config(&io_conf);
#if defined(PG2_POWER_OFF_PULSE_MS)
    /* Pulse-style PMIC (cyber / 3.0): keep PG2 inactive after boot. */
    gpio_set_level(PG2_HOLD_GPIO, !PG2_HOLD_ACTIVE_LEVEL);
#else
    /* Soft-latch PMIC: assert hold immediately. */
    gpio_set_level(PG2_HOLD_GPIO, PG2_HOLD_ACTIVE_LEVEL);
#endif
}
#endif

extern "C" void app_main(void)
{
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
    LatchVocatPowerEarly();
#endif

    // esp_log_level_set("*", ESP_LOG_NONE);

    // Initialize NVS flash for WiFi configuration
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "Erasing NVS flash to fix corruption");
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // Cache OTA URL before other subsystems consume internal RAM.
    auto& app = Application::GetInstance();
    app.EarlyPrepareActivation();

    ret = esp_netif_init();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(ret);
    }
    ret = esp_event_loop_create_default();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(ret);
    }

    // Initialize and run the application
    app.Initialize();
    app.Run();  // This function runs the main event loop and never returns
}
