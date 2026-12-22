#pragma once

#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_touch.h>
#include <lvgl.h>

namespace vocat {

struct VocatLvglPort {
    lv_display_t* display = nullptr;
    lv_indev_t* touch_indev = nullptr;

    bool Init(esp_lcd_panel_handle_t panel, esp_lcd_panel_io_handle_t panel_io, int width, int height,
              bool provisioning_resume = false);
    void Deinit();

    /** Register CST816 (or other esp_lcd_touch) as LVGL pointer indev. Call after Init. */
    bool RegisterTouch(esp_lcd_touch_handle_t touch);

    /** Poll until esp_lv_adapter mutex is ready after Init/Start. */
    bool WaitUntilReady(int timeout_ms);

    bool Lock(int timeout_ms);
    void Unlock();
};

}  // namespace vocat
