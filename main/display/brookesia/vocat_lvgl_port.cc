#include "vocat_lvgl_port.h"

#include <esp_log.h>
#include <esp_lv_adapter.h>
#include <esp_lv_adapter_display.h>
#include <esp_lv_adapter_input.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#define TAG "VocatLvglPort"

namespace vocat {

bool VocatLvglPort::Init(esp_lcd_panel_handle_t panel, esp_lcd_panel_io_handle_t panel_io, int width, int height,
                         bool provisioning_resume)
{
    if (display != nullptr) {
        return true;
    }

    esp_lv_adapter_config_t adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    /* Keep LVGL task stack in PSRAM — internal SRAM is too tight on VoCat.
     * Pair with WifiBoard: idle uses MIN_MODEM (not MAX_MODEM) so cache stays
     * usable for PSRAM stacks during flush / AFE. */
    adapter_cfg.task_stack_size = provisioning_resume ? (8 * 1024) : (16 * 1024);
    adapter_cfg.task_priority = 4;
    adapter_cfg.task_core_id = 0; /* Prefer Core0; AFE WakeNet stays on Core1 */
    adapter_cfg.stack_in_psram = true;

    esp_err_t err = esp_lv_adapter_init(&adapter_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lv_adapter_init failed: %s", esp_err_to_name(err));
        return false;
    }

    err = esp_lv_adapter_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lv_adapter_start failed: %s", esp_err_to_name(err));
        esp_lv_adapter_deinit();
        return false;
    }

    /*
     * QSPI ST77916: partial refresh with internal DMA buffers.
     * 16 lines (~11KB) made full-screen swaps (return-to-ring) look like a top→bottom
     * curtain (~23 strips). 28 lines (~20KB @360w) is a compromise vs 32 (~23KB):
     * ~2.8KB more internal headroom for long MQTT/TLS chat, strip count still ~13.
     * Avoid full-frame PSRAM buffers: previously caused QSPI DMA queue failures on this panel.
     */
    esp_lv_adapter_display_config_t disp_cfg = ESP_LV_ADAPTER_DISPLAY_SPI_WITHOUT_PSRAM_DEFAULT_CONFIG(
        panel, panel_io, static_cast<uint16_t>(width), static_cast<uint16_t>(height), ESP_LV_ADAPTER_ROTATE_0);
    constexpr uint16_t kPartialBufH = 28;
    disp_cfg.profile.buffer_height = kPartialBufH;

    display = esp_lv_adapter_register_display(&disp_cfg);
    if (display == nullptr) {
        ESP_LOGE(TAG, "Failed to register LVGL display");
        esp_lv_adapter_deinit();
        return false;
    }

    ESP_LOGI(TAG, "LVGL display ready %dx%d partial_buf_h=%u (~%uKB int) stack=%s%u",
             width, height, kPartialBufH,
             static_cast<unsigned>((width * kPartialBufH * 2) / 1024),
             adapter_cfg.stack_in_psram ? "psram:" : "int:", adapter_cfg.task_stack_size);
    return true;
}

bool VocatLvglPort::RegisterTouch(esp_lcd_touch_handle_t touch)
{
    if (display == nullptr || touch == nullptr) {
        ESP_LOGE(TAG, "RegisterTouch: display/touch not ready");
        return false;
    }
    if (touch_indev != nullptr) {
        return true;
    }

    const esp_lv_adapter_touch_config_t cfg = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(display, touch);
    touch_indev = esp_lv_adapter_register_touch(&cfg);
    if (touch_indev == nullptr) {
        ESP_LOGE(TAG, "esp_lv_adapter_register_touch failed");
        return false;
    }
    ESP_LOGI(TAG, "LVGL touch indev registered");
    return true;
}

void VocatLvglPort::Deinit()
{
    if (touch_indev != nullptr) {
        esp_lv_adapter_unregister_touch(touch_indev);
        touch_indev = nullptr;
    }
    if (display != nullptr) {
        esp_lv_adapter_unregister_display(display);
        display = nullptr;
    }
    if (esp_lv_adapter_is_initialized()) {
        esp_lv_adapter_deinit();
    }
}

bool VocatLvglPort::WaitUntilReady(int timeout_ms)
{
    const int step_ms = 50;
    for (int waited = 0; waited < timeout_ms; waited += step_ms) {
        if (esp_lv_adapter_lock(step_ms) == ESP_OK) {
            esp_lv_adapter_unlock();
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(step_ms));
    }
    return false;
}

bool VocatLvglPort::Lock(int timeout_ms)
{
    if (display == nullptr || !esp_lv_adapter_is_initialized()) {
        return false;
    }
    return esp_lv_adapter_lock(timeout_ms) == ESP_OK;
}

void VocatLvglPort::Unlock()
{
    if (display == nullptr || !esp_lv_adapter_is_initialized()) {
        return;
    }
    esp_lv_adapter_unlock();
}

}  // namespace vocat
