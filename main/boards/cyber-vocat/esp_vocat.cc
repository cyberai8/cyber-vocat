#include "device_state.h"
#include "dual_network_board.h"
#include "codecs/box_audio_codec.h"
#include "display/lcd_display.h"
#include "display/vocat_ui_display.h"
#if CONFIG_USE_BROOKESIA_UI
#include "display/brookesia/brookesia_display.h"
#elif CONFIG_USE_EMOTE_MESSAGE_STYLE
#include "display/emote_display.h"
#endif
#include "display/display.h"
#include "boards/common/TF_menthod.h"
#include "wifi_board.h"
#include "ring_menu_modules/ring_menu_dispatcher.h"
#include "application.h"
#include "assets.h"
#include "assets/lang_config.h"
#include "button.h"
#include "config.h"
#include "backlight.h"
#include "led/led.h"
#include "esp_video.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_system.h>
#include "esp_idf_version.h"
#include <cinttypes>
#include <vector>
#include <string>
#include <atomic>
#include <dirent.h>
#include <algorithm>
#include <cctype>
#include <cmath>

#include <driver/i2c_master.h>
#include <cstdlib>
#include "i2c_device.h"
#include "i2c_bus.h"
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_st77916.h>
#include "esp_lcd_touch_cst816s.h"
#include "touch.h"
#include <wifi_manager.h>

extern "C" {
#include "touch_button_sensor.h"
#include "touch_slider_sensor.h"
}

#include "driver/temperature_sensor.h"
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <freertos/idf_additions.h>
#include <esp_heap_caps.h>

#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"//SD卡相关头文件
#include "driver/sdmmc_host.h"

#include "esp_vocat_settings.h"
#include "audio_analysis.h"
#include "base_control.h"
#include "vocat_base_tools.h"
#include "bq27220_profile.h"
#include "bq27220.h"
#include "qma6100p_board.h"
#include "echo_base_control.h"
#include <cJSON.h>

#define TAG "Cyber-VoCat"

#ifndef HEAD_TOUCH_GPIO
#define HEAD_TOUCH_GPIO TOUCH_PAD2
#endif

#ifndef HEAD_TOUCH_ACTIVE_LEVEL
#define HEAD_TOUCH_ACTIVE_LEVEL 1
#endif

namespace Qma6100pMotion {
struct RawSample {
    int16_t ax = 0;
    int16_t ay = 0;
    int16_t az = 0;
    int16_t gx = 0;
    int16_t gy = 0;
    int16_t gz = 0;
};

bool ReadRaw(RawSample& sample)
{
    qma6100p_acce_value_t acce = {};
    if (qma6100p_board_read_acce(&acce) != ESP_OK) {
        return false;
    }
    sample.ax = static_cast<int16_t>(acce.acce_x * 4096.0f);
    sample.ay = static_cast<int16_t>(acce.acce_y * 4096.0f);
    sample.az = static_cast<int16_t>(acce.acce_z * 4096.0f);
    sample.gx = 0;
    sample.gy = 0;
    sample.gz = 0;
    return true;
}
} // namespace Qma6100pMotion

class SpeakingIndicatorLed : public Led {
public:
    SpeakingIndicatorLed(gpio_num_t gpio, int active_level)
        : gpio_(gpio), active_level_(active_level)
    {
        gpio_config_t io_conf = {};
        io_conf.intr_type = GPIO_INTR_DISABLE;
        io_conf.mode = GPIO_MODE_OUTPUT;
        io_conf.pin_bit_mask = 1ULL << gpio_;
        io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
        io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
        ESP_ERROR_CHECK(gpio_config(&io_conf));
        SetOn(false);
        ESP_LOGI(TAG, "Speaking LED ready: GPIO%d active_level=%d", (int)gpio_, active_level_);
    }

    void OnStateChanged() override
    {
        SetOn(Application::GetInstance().GetDeviceState() == kDeviceStateSpeaking);
    }

private:
    void SetOn(bool on)
    {
        gpio_set_level(gpio_, on ? active_level_ : !active_level_);
    }

    gpio_num_t gpio_;
    int active_level_;
};


temperature_sensor_handle_t temp_sensor = NULL;
static const st77916_lcd_init_cmd_t vendor_specific_init_yysj[] = {
    {0xF0, (uint8_t []){0x28}, 1, 0},
    {0xF2, (uint8_t []){0x28}, 1, 0},
    {0x73, (uint8_t []){0xF0}, 1, 0},
    {0x7C, (uint8_t []){0xD1}, 1, 0},
    {0x83, (uint8_t []){0xE0}, 1, 0},
    {0x84, (uint8_t []){0x61}, 1, 0},
    {0xF2, (uint8_t []){0x82}, 1, 0},
    {0xF0, (uint8_t []){0x00}, 1, 0},
    {0xF0, (uint8_t []){0x01}, 1, 0},
    {0xF1, (uint8_t []){0x01}, 1, 0},
    {0xB0, (uint8_t []){0x56}, 1, 0},
    {0xB1, (uint8_t []){0x4D}, 1, 0},
    {0xB2, (uint8_t []){0x24}, 1, 0},
    {0xB4, (uint8_t []){0x87}, 1, 0},
    {0xB5, (uint8_t []){0x44}, 1, 0},
    {0xB6, (uint8_t []){0x8B}, 1, 0},
    {0xB7, (uint8_t []){0x40}, 1, 0},
    {0xB8, (uint8_t []){0x86}, 1, 0},
    {0xBA, (uint8_t []){0x00}, 1, 0},
    {0xBB, (uint8_t []){0x08}, 1, 0},
    {0xBC, (uint8_t []){0x08}, 1, 0},
    {0xBD, (uint8_t []){0x00}, 1, 0},
    {0xC0, (uint8_t []){0x80}, 1, 0},
    {0xC1, (uint8_t []){0x10}, 1, 0},
    {0xC2, (uint8_t []){0x37}, 1, 0},
    {0xC3, (uint8_t []){0x80}, 1, 0},
    {0xC4, (uint8_t []){0x10}, 1, 0},
    {0xC5, (uint8_t []){0x37}, 1, 0},
    {0xC6, (uint8_t []){0xA9}, 1, 0},
    {0xC7, (uint8_t []){0x41}, 1, 0},
    {0xC8, (uint8_t []){0x01}, 1, 0},
    {0xC9, (uint8_t []){0xA9}, 1, 0},
    {0xCA, (uint8_t []){0x41}, 1, 0},
    {0xCB, (uint8_t []){0x01}, 1, 0},
    {0xD0, (uint8_t []){0x91}, 1, 0},
    {0xD1, (uint8_t []){0x68}, 1, 0},
    {0xD2, (uint8_t []){0x68}, 1, 0},
    {0xF5, (uint8_t []){0x00, 0xA5}, 2, 0},
    {0xDD, (uint8_t []){0x4F}, 1, 0},
    {0xDE, (uint8_t []){0x4F}, 1, 0},
    {0xF1, (uint8_t []){0x10}, 1, 0},
    {0xF0, (uint8_t []){0x00}, 1, 0},
    {0xF0, (uint8_t []){0x02}, 1, 0},
    {0xE0, (uint8_t []){0xF0, 0x0A, 0x10, 0x09, 0x09, 0x36, 0x35, 0x33, 0x4A, 0x29, 0x15, 0x15, 0x2E, 0x34}, 14, 0},
    {0xE1, (uint8_t []){0xF0, 0x0A, 0x0F, 0x08, 0x08, 0x05, 0x34, 0x33, 0x4A, 0x39, 0x15, 0x15, 0x2D, 0x33}, 14, 0},
    {0xF0, (uint8_t []){0x10}, 1, 0},
    {0xF3, (uint8_t []){0x10}, 1, 0},
    {0xE0, (uint8_t []){0x07}, 1, 0},
    {0xE1, (uint8_t []){0x00}, 1, 0},
    {0xE2, (uint8_t []){0x00}, 1, 0},
    {0xE3, (uint8_t []){0x00}, 1, 0},
    {0xE4, (uint8_t []){0xE0}, 1, 0},
    {0xE5, (uint8_t []){0x06}, 1, 0},
    {0xE6, (uint8_t []){0x21}, 1, 0},
    {0xE7, (uint8_t []){0x01}, 1, 0},
    {0xE8, (uint8_t []){0x05}, 1, 0},
    {0xE9, (uint8_t []){0x02}, 1, 0},
    {0xEA, (uint8_t []){0xDA}, 1, 0},
    {0xEB, (uint8_t []){0x00}, 1, 0},
    {0xEC, (uint8_t []){0x00}, 1, 0},
    {0xED, (uint8_t []){0x0F}, 1, 0},
    {0xEE, (uint8_t []){0x00}, 1, 0},
    {0xEF, (uint8_t []){0x00}, 1, 0},
    {0xF8, (uint8_t []){0x00}, 1, 0},
    {0xF9, (uint8_t []){0x00}, 1, 0},
    {0xFA, (uint8_t []){0x00}, 1, 0},
    {0xFB, (uint8_t []){0x00}, 1, 0},
    {0xFC, (uint8_t []){0x00}, 1, 0},
    {0xFD, (uint8_t []){0x00}, 1, 0},
    {0xFE, (uint8_t []){0x00}, 1, 0},
    {0xFF, (uint8_t []){0x00}, 1, 0},
    {0x60, (uint8_t []){0x40}, 1, 0},
    {0x61, (uint8_t []){0x04}, 1, 0},
    {0x62, (uint8_t []){0x00}, 1, 0},
    {0x63, (uint8_t []){0x42}, 1, 0},
    {0x64, (uint8_t []){0xD9}, 1, 0},
    {0x65, (uint8_t []){0x00}, 1, 0},
    {0x66, (uint8_t []){0x00}, 1, 0},
    {0x67, (uint8_t []){0x00}, 1, 0},
    {0x68, (uint8_t []){0x00}, 1, 0},
    {0x69, (uint8_t []){0x00}, 1, 0},
    {0x6A, (uint8_t []){0x00}, 1, 0},
    {0x6B, (uint8_t []){0x00}, 1, 0},
    {0x70, (uint8_t []){0x40}, 1, 0},
    {0x71, (uint8_t []){0x03}, 1, 0},
    {0x72, (uint8_t []){0x00}, 1, 0},
    {0x73, (uint8_t []){0x42}, 1, 0},
    {0x74, (uint8_t []){0xD8}, 1, 0},
    {0x75, (uint8_t []){0x00}, 1, 0},
    {0x76, (uint8_t []){0x00}, 1, 0},
    {0x77, (uint8_t []){0x00}, 1, 0},
    {0x78, (uint8_t []){0x00}, 1, 0},
    {0x79, (uint8_t []){0x00}, 1, 0},
    {0x7A, (uint8_t []){0x00}, 1, 0},
    {0x7B, (uint8_t []){0x00}, 1, 0},
    {0x80, (uint8_t []){0x48}, 1, 0},
    {0x81, (uint8_t []){0x00}, 1, 0},
    {0x82, (uint8_t []){0x06}, 1, 0},
    {0x83, (uint8_t []){0x02}, 1, 0},
    {0x84, (uint8_t []){0xD6}, 1, 0},
    {0x85, (uint8_t []){0x04}, 1, 0},
    {0x86, (uint8_t []){0x00}, 1, 0},
    {0x87, (uint8_t []){0x00}, 1, 0},
    {0x88, (uint8_t []){0x48}, 1, 0},
    {0x89, (uint8_t []){0x00}, 1, 0},
    {0x8A, (uint8_t []){0x08}, 1, 0},
    {0x8B, (uint8_t []){0x02}, 1, 0},
    {0x8C, (uint8_t []){0xD8}, 1, 0},
    {0x8D, (uint8_t []){0x04}, 1, 0},
    {0x8E, (uint8_t []){0x00}, 1, 0},
    {0x8F, (uint8_t []){0x00}, 1, 0},
    {0x90, (uint8_t []){0x48}, 1, 0},
    {0x91, (uint8_t []){0x00}, 1, 0},
    {0x92, (uint8_t []){0x0A}, 1, 0},
    {0x93, (uint8_t []){0x02}, 1, 0},
    {0x94, (uint8_t []){0xDA}, 1, 0},
    {0x95, (uint8_t []){0x04}, 1, 0},
    {0x96, (uint8_t []){0x00}, 1, 0},
    {0x97, (uint8_t []){0x00}, 1, 0},
    {0x98, (uint8_t []){0x48}, 1, 0},
    {0x99, (uint8_t []){0x00}, 1, 0},
    {0x9A, (uint8_t []){0x0C}, 1, 0},
    {0x9B, (uint8_t []){0x02}, 1, 0},
    {0x9C, (uint8_t []){0xDC}, 1, 0},
    {0x9D, (uint8_t []){0x04}, 1, 0},
    {0x9E, (uint8_t []){0x00}, 1, 0},
    {0x9F, (uint8_t []){0x00}, 1, 0},
    {0xA0, (uint8_t []){0x48}, 1, 0},
    {0xA1, (uint8_t []){0x00}, 1, 0},
    {0xA2, (uint8_t []){0x05}, 1, 0},
    {0xA3, (uint8_t []){0x02}, 1, 0},
    {0xA4, (uint8_t []){0xD5}, 1, 0},
    {0xA5, (uint8_t []){0x04}, 1, 0},
    {0xA6, (uint8_t []){0x00}, 1, 0},
    {0xA7, (uint8_t []){0x00}, 1, 0},
    {0xA8, (uint8_t []){0x48}, 1, 0},
    {0xA9, (uint8_t []){0x00}, 1, 0},
    {0xAA, (uint8_t []){0x07}, 1, 0},
    {0xAB, (uint8_t []){0x02}, 1, 0},
    {0xAC, (uint8_t []){0xD7}, 1, 0},
    {0xAD, (uint8_t []){0x04}, 1, 0},
    {0xAE, (uint8_t []){0x00}, 1, 0},
    {0xAF, (uint8_t []){0x00}, 1, 0},
    {0xB0, (uint8_t []){0x48}, 1, 0},
    {0xB1, (uint8_t []){0x00}, 1, 0},
    {0xB2, (uint8_t []){0x09}, 1, 0},
    {0xB3, (uint8_t []){0x02}, 1, 0},
    {0xB4, (uint8_t []){0xD9}, 1, 0},
    {0xB5, (uint8_t []){0x04}, 1, 0},
    {0xB6, (uint8_t []){0x00}, 1, 0},
    {0xB7, (uint8_t []){0x00}, 1, 0},
    {0xB8, (uint8_t []){0x48}, 1, 0},
    {0xB9, (uint8_t []){0x00}, 1, 0},
    {0xBA, (uint8_t []){0x0B}, 1, 0},
    {0xBB, (uint8_t []){0x02}, 1, 0},
    {0xBC, (uint8_t []){0xDB}, 1, 0},
    {0xBD, (uint8_t []){0x04}, 1, 0},
    {0xBE, (uint8_t []){0x00}, 1, 0},
    {0xBF, (uint8_t []){0x00}, 1, 0},
    {0xC0, (uint8_t []){0x10}, 1, 0},
    {0xC1, (uint8_t []){0x47}, 1, 0},
    {0xC2, (uint8_t []){0x56}, 1, 0},
    {0xC3, (uint8_t []){0x65}, 1, 0},
    {0xC4, (uint8_t []){0x74}, 1, 0},
    {0xC5, (uint8_t []){0x88}, 1, 0},
    {0xC6, (uint8_t []){0x99}, 1, 0},
    {0xC7, (uint8_t []){0x01}, 1, 0},
    {0xC8, (uint8_t []){0xBB}, 1, 0},
    {0xC9, (uint8_t []){0xAA}, 1, 0},
    {0xD0, (uint8_t []){0x10}, 1, 0},
    {0xD1, (uint8_t []){0x47}, 1, 0},
    {0xD2, (uint8_t []){0x56}, 1, 0},
    {0xD3, (uint8_t []){0x65}, 1, 0},
    {0xD4, (uint8_t []){0x74}, 1, 0},
    {0xD5, (uint8_t []){0x88}, 1, 0},
    {0xD6, (uint8_t []){0x99}, 1, 0},
    {0xD7, (uint8_t []){0x01}, 1, 0},
    {0xD8, (uint8_t []){0xBB}, 1, 0},
    {0xD9, (uint8_t []){0xAA}, 1, 0},
    {0xF3, (uint8_t []){0x01}, 1, 0},
    {0xF0, (uint8_t []){0x00}, 1, 0},
    {0x21, (uint8_t []){}, 0, 0},
    /* Enable tearing-effect output; QR direct flush waits for LCD_TE(GPIO17). */
    {0x35, (uint8_t []){0x00}, 1, 0},
    {0x11, (uint8_t []){}, 0, 0},
    {0x00, (uint8_t []){}, 0, 120},
};
class Cst816s : public I2cDevice {
public:
    struct TouchPoint_t {
        int num = 0;
        int x = -1;
        int y = -1;
    };

    enum TouchEvent {
        TOUCH_NONE,
        TOUCH_PRESS,
        TOUCH_RELEASE,
        TOUCH_HOLD
    };

    Cst816s(i2c_master_bus_handle_t i2c_bus, uint8_t addr) : I2cDevice(i2c_bus, addr)
    {
        read_buffer_ = new uint8_t[6];
        was_touched_ = false;
        press_count_ = 0;
        swipe_tracking_ = false;
        swipe_start_x_ = swipe_start_y_ = -1;
        swipe_last_x_ = swipe_last_y_ = -1;
        last_finger_x_ = last_finger_y_ = -1;

        // Create touch interrupt semaphore
        touch_isr_mux_ = xSemaphoreCreateBinary();
        if (touch_isr_mux_ == NULL) {
            ESP_LOGE(TAG, "Failed to create touch semaphore");
        }
    }

    ~Cst816s()
    {
        delete[] read_buffer_;

        // Delete semaphore if it exists
        if (touch_isr_mux_ != NULL) {
            vSemaphoreDelete(touch_isr_mux_);
            touch_isr_mux_ = NULL;
        }
    }

    void UpdateTouchPoint()
    {
        ReadRegs(0x02, read_buffer_, 6);
        tp_.num = read_buffer_[0] & 0x0F;
        tp_.x = ((read_buffer_[1] & 0x0F) << 8) | read_buffer_[2];
        tp_.y = ((read_buffer_[3] & 0x0F) << 8) | read_buffer_[4];
        if (tp_.num > 0) {
            last_finger_x_ = tp_.x;
            last_finger_y_ = tp_.y;
            if (!swipe_tracking_) {
                swipe_start_x_ = tp_.x;
                swipe_start_y_ = tp_.y;
                swipe_tracking_ = true;
            }
            swipe_last_x_ = tp_.x;
            swipe_last_y_ = tp_.y;
        }
    }

    /** 最后一次手指仍在屏上时的坐标；抬起后 TakeSwipeDelta 可能拿不到 sx/sy，用于点击命中回填。 */
    void GetLastFingerPos(int *x, int *y) const
    {
        if (x) {
            *x = last_finger_x_;
        }
        if (y) {
            *y = last_finger_y_;
        }
    }

    /**
     * 在 TOUCH_RELEASE 后调用：返回本次按下到抬起在屏幕上的位移（抬手时最后一次有效坐标 - 按下起点）。
     */
    bool TakeSwipeDelta(int* dx, int* dy, int* start_x = nullptr, int* start_y = nullptr,
                        int* end_x = nullptr, int* end_y = nullptr)
    {
        if (dx == nullptr || dy == nullptr) {
            return false;
        }
        if (!swipe_tracking_ || swipe_start_x_ < 0 || swipe_last_x_ < 0) {
            *dx = 0;
            *dy = 0;
            swipe_tracking_ = false;
            swipe_start_x_ = swipe_start_y_ = -1;
            swipe_last_x_ = swipe_last_y_ = -1;
            return false;
        }
        *dx = swipe_last_x_ - swipe_start_x_;
        *dy = swipe_last_y_ - swipe_start_y_;
        if (start_x != nullptr) {
            *start_x = swipe_start_x_;
        }
        if (start_y != nullptr) {
            *start_y = swipe_start_y_;
        }
        if (end_x != nullptr) {
            *end_x = swipe_last_x_;
        }
        if (end_y != nullptr) {
            *end_y = swipe_last_y_;
        }
        swipe_tracking_ = false;
        swipe_start_x_ = swipe_start_y_ = -1;
        swipe_last_x_ = swipe_last_y_ = -1;
        return true;
    }

    const TouchPoint_t &GetTouchPoint()
    {
        return tp_;
    }

    TouchEvent CheckTouchEvent()
    {
        bool is_touched = (tp_.num > 0);
        TouchEvent event = TOUCH_NONE;

        if (is_touched && !was_touched_) {
            // Press event (transition from not touched to touched)
            press_count_++;
            event = TOUCH_PRESS;
            ESP_LOGI(TAG, "TOUCH PRESS - count: %d, x: %d, y: %d", press_count_, tp_.x, tp_.y);
        } else if (!is_touched && was_touched_) {
            // Release event (transition from touched to not touched)
            event = TOUCH_RELEASE;
            ESP_LOGI(TAG, "TOUCH RELEASE - total presses: %d", press_count_);
        } else if (is_touched && was_touched_) {
            // Continuous touch (hold)
            event = TOUCH_HOLD;
            ESP_LOGD(TAG, "TOUCH HOLD - x: %d, y: %d", tp_.x, tp_.y);
        }

        // Update previous state
        was_touched_ = is_touched;
        return event;
    }

    int GetPressCount() const
    {
        return press_count_;
    }

    void ResetPressCount()
    {
        press_count_ = 0;
    }

    // Semaphore management methods
    SemaphoreHandle_t GetTouchSemaphore()
    {
        return touch_isr_mux_;
    }

    bool WaitForTouchEvent(TickType_t timeout = portMAX_DELAY)
    {
        if (touch_isr_mux_ != NULL) {
            return xSemaphoreTake(touch_isr_mux_, timeout) == pdTRUE;
        }
        return false;
    }

    bool IsTouched() const
    {
        return was_touched_;
    }

    void NotifyTouchEvent()
    {
        if (touch_isr_mux_ != NULL) {
            BaseType_t xHigherPriorityTaskWoken = pdFALSE;
            xSemaphoreGiveFromISR(touch_isr_mux_, &xHigherPriorityTaskWoken);
            portYIELD_FROM_ISR(xHigherPriorityTaskWoken);
        }
    }

private:
    uint8_t* read_buffer_ = nullptr;
    TouchPoint_t tp_;

    // Touch state tracking
    bool was_touched_;
    int press_count_;

    // LCD 滑动手势（与电容条 touch_slider 无关）
    bool swipe_tracking_;
    int swipe_start_x_;
    int swipe_start_y_;
    int swipe_last_x_;
    int swipe_last_y_;
    int last_finger_x_;
    int last_finger_y_;

    // Touch interrupt semaphore
    SemaphoreHandle_t touch_isr_mux_;
};

class EspVocat : public DualNetworkBoard {
private:
    i2c_master_bus_handle_t i2c_bus_;
    i2c_bus_handle_t shared_i2c_bus_handle_ = nullptr;
    Cst816s* cst816s_ = nullptr;
    bq27220_handle_t bq27220_ = nullptr;
    Button boot_button_;
    Display* display_ = nullptr;
    PwmBacklight* backlight_ = nullptr;
    esp_timer_handle_t touchpad_timer_;
    esp_lcd_touch_handle_t tp_ = nullptr;
    EspVideo* camera_ = nullptr;
    TaskHandle_t touch_task_handle_ = nullptr;
    TaskHandle_t imu_task_handle_ = nullptr;
    TaskHandle_t touch_slider_task_handle_ = nullptr;
    esp_timer_handle_t emotion_reset_timer_ = nullptr;
    bool motion_sensor_ready_ = false;
    touch_slider_handle_t touch_slider_handle_ = nullptr;
    touch_button_handle_t touch_button_handle_ = nullptr;
    TaskHandle_t power_key_task_handle_ = nullptr;
    std::vector<std::string> music_tracks_;
    BaseControl* base_control_ = nullptr;
    AudioAnalysis* audio_analysis_ = nullptr;
    bool battery_charging_latched_ = false;
    esp_timer_handle_t low_battery_timer_ = nullptr;
    bool low_battery_notified_ = false;
    int low_battery_shutdown_count_ = 0;
    std::atomic_bool power_off_in_progress_{false};

    static constexpr int kBatteryChargeEnterMa = 10;
    static constexpr int kBatteryChargeExitMa = -10;
    static constexpr int kBatteryDisplaySocOffset = 8;

    /** Prefer PSRAM for long-lived board task stacks to keep internal SRAM contiguous. */
    static BaseType_t CreatePsramTask(TaskFunction_t fn, const char* name, uint32_t stack,
                                      void* arg, UBaseType_t prio, TaskHandle_t* out)
    {
        BaseType_t ok = xTaskCreateWithCaps(fn, name, stack, arg, prio, out,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (ok != pdPASS) {
            ESP_LOGW(TAG, "%s: SPIRAM stack failed, retry internal", name);
            ok = xTaskCreate(fn, name, stack, arg, prio, out);
        }
        return ok;
    }

    static BaseType_t CreatePsramTaskPinned(TaskFunction_t fn, const char* name, uint32_t stack,
                                            void* arg, UBaseType_t prio, TaskHandle_t* out,
                                            BaseType_t core)
    {
        BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(fn, name, stack, arg, prio, out, core,
                                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (ok != pdPASS) {
            ESP_LOGW(TAG, "%s: SPIRAM stack failed, retry internal", name);
            ok = xTaskCreatePinnedToCore(fn, name, stack, arg, prio, out, core);
        }
        return ok;
    }

    static void CheckHeapIntegrity(const char* stage)
    {
        ESP_LOGI(TAG, "[HEAP-CHECK] %s", stage);
        if (!heap_caps_check_integrity_all(true)) {
            ESP_LOGE(TAG, "[HEAP-CHECK] CORRUPTION first observed after: %s", stage);
            abort();
        }
    }

    static constexpr int kLowBatteryNotifyLevel = 20;
    static constexpr int kLowBatteryRecoverLevel = 21;
    static constexpr int kLowBatteryShutdownLevel = 5;
    static constexpr int kStartupLowVoltageBlockMv = 3550;
    static constexpr int kStartupVoltageRecoverMv = 3650;
    static constexpr int kRuntimeCriticalVoltageMv = 3500;
    static constexpr int kStartupBatteryCheckIntervalMs = 5000;
    static constexpr int kLowBatteryShutdownConfirmCount = 2;
    static constexpr int64_t kLowBatteryCheckIntervalUs = 30LL * 1000 * 1000;

    struct BatterySnapshot {
        int level = 0;
        uint16_t voltage_mv = 0;
        int16_t current_ma = 0;
        bool charging = false;
        bool discharging = false;
    };

    static bool IsHeadTouchAllowedOnHomeChat(Display* disp)
    {
        auto* emote_display = vocat::GetVocatUiDisplay(disp);
        if (emote_display == nullptr || !emote_display->IsHomeChatVisible()) {
            return false;
        }
        const auto state = Application::GetInstance().GetDeviceState();
        return state == kDeviceStateIdle ||
               state == kDeviceStateListening ||
               state == kDeviceStateSpeaking;
    }

    static void emotion_reset_timer_callback(void* arg)
    {
        auto* self = static_cast<EspVocat*>(arg);
        if (self && self->display_ != nullptr) {
            self->display_->SetEmotion("neutral");
        }
    }

    static void low_battery_timer_callback(void* arg)
    {
        auto* self = static_cast<EspVocat*>(arg);
        if (self != nullptr) {
            self->CheckLowBatteryNotify();
        }
    }

    void ShowTemporaryEmotion(const char* emotion, uint32_t duration_ms)
    {
        if (display_ == nullptr || emotion == nullptr) {
            return;
        }
        display_->SetEmotion(emotion);
        if (emotion_reset_timer_ != nullptr) {
            esp_timer_stop(emotion_reset_timer_);
            esp_timer_start_once(emotion_reset_timer_, static_cast<uint64_t>(duration_ms) * 1000ULL);
        }
    }

    void ShowHappyTouchFeedback()
    {
        static int64_t s_last_us = 0;
        constexpr int64_t kCooldownUs = 1200000;
        const int64_t now = esp_timer_get_time();
        if ((now - s_last_us) < kCooldownUs) {
            return;
        }
        s_last_us = now;
        ShowTemporaryEmotion("happy", 2000);
    }

    void TryResetWifiConfigurationFromStartup()
    {
        auto& app = Application::GetInstance();
        if (GetNetworkType() != NetworkType::WIFI) {
            ESP_LOGI(TAG, "WiFi config ignored: current network is not WiFi");
            return;
        }
        if (app.GetDeviceState() != kDeviceStateStarting) {
            ESP_LOGI(TAG, "WiFi config ignored: state=%s",
                     DeviceStateMachine::GetStateName(app.GetDeviceState()));
            return;
        }
        if (WifiManager::GetInstance().IsConnected()) {
            ESP_LOGI(TAG, "WiFi config ignored: WiFi already connected");
            return;
        }

        auto& wifi_board = static_cast<WifiBoard&>(GetCurrentBoard());
        wifi_board.ResetWifiConfiguration();
    }

    void InitializePowerOffGpio()
    {
        gpio_config_t io_conf = {};
        io_conf.intr_type = GPIO_INTR_DISABLE;
        io_conf.mode = GPIO_MODE_OUTPUT;
        io_conf.pin_bit_mask = 1ULL << PG2_HOLD_GPIO;
        io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
        io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
        ESP_ERROR_CHECK(gpio_config(&io_conf));
        /* CBB1: PG2 上电后保持低电平，高电平脉冲才关机。 */
        gpio_set_level(PG2_HOLD_GPIO, !PG2_HOLD_ACTIVE_LEVEL);
        ESP_LOGI(TAG, "PG2 power-off pulse ready: GPIO%d inactive=%d active=%d (reason=%d)",
                 PG2_HOLD_GPIO, !PG2_HOLD_ACTIVE_LEVEL, PG2_HOLD_ACTIVE_LEVEL,
                 (int)esp_reset_reason());
    }

    void ForceBacklightOnForCriticalUi()
    {
        /*
         * Low-battery shutdown can run while Board::GetInstance() is still constructing this board.
         * Do not call Board::GetBacklight()/PwmBacklight here: re-entering GetInstance() deadlocks.
         * For shutdown UI, a plain GPIO full-on backlight is the most deterministic path.
         */
        gpio_config_t io_conf = {};
        io_conf.intr_type = GPIO_INTR_DISABLE;
        io_conf.mode = GPIO_MODE_OUTPUT;
        io_conf.pin_bit_mask = 1ULL << DISPLAY_BACKLIGHT_PIN;
        io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
        io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
        esp_err_t err = gpio_config(&io_conf);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Critical UI: backlight GPIO%d config failed: %s",
                     DISPLAY_BACKLIGHT_PIN, esp_err_to_name(err));
            return;
        }
        gpio_set_level(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT ? 0 : 1);
        ESP_LOGI(TAG, "Critical UI: forced backlight GPIO%d on", DISPLAY_BACKLIGHT_PIN);
    }

    void PowerOff(const char* message = nullptr)
    {
        if (power_off_in_progress_.exchange(true)) {
            ESP_LOGW(TAG, "Power OFF already in progress, ignore duplicate request");
            for (;;) {
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
        }

        if (low_battery_timer_ != nullptr) {
            esp_timer_stop(low_battery_timer_);
        }
        const TaskHandle_t current_task = xTaskGetCurrentTaskHandle();
        if (power_key_task_handle_ != nullptr && power_key_task_handle_ != current_task) {
            vTaskDelete(power_key_task_handle_);
            power_key_task_handle_ = nullptr;
        }

        /*
         * 流程：先全屏关机提示（hold）→ 提示结束 → 再发 PG2 脉冲断电。
         * 无软件开机；电源键任务栈小，UI 放到内部 RAM 任务。
         */
        ESP_LOGW(TAG, "Power OFF step1: show shutdown hint %d ms (then PG2 GPIO%d)",
                 KEY_SHUTDOWN_HINT_HOLD_MS, PG2_HOLD_GPIO);
        ForceBacklightOnForCriticalUi();

        struct PowerOffUiArg {
            EspVocat* self;
            std::string message;
            SemaphoreHandle_t done;
        };
        SemaphoreHandle_t done = xSemaphoreCreateBinary();
        auto* arg = new PowerOffUiArg{
            this,
            message != nullptr ? message : Lang::Strings::DEVICE_SHUTDOWN,
            done,
        };
        const int ui_wait_ms = KEY_SHUTDOWN_HINT_HOLD_MS + 1500;
        const BaseType_t ok = xTaskCreate(
            [](void* p) {
                auto* a = static_cast<PowerOffUiArg*>(p);
                if (a != nullptr && a->self != nullptr) {
                    a->self->ShowPowerOverlay(a->message.c_str(), KEY_SHUTDOWN_HINT_HOLD_MS);
                    a->self->SealPowerOffUi();
                    if (a->done != nullptr) {
                        xSemaphoreGive(a->done);
                    }
                }
                delete a;
                vTaskDelete(nullptr);
            },
            "power_off_ui", 8192, arg, 5, nullptr);

        if (ok == pdPASS) {
            if (done != nullptr) {
                if (xSemaphoreTake(done, pdMS_TO_TICKS(ui_wait_ms)) == pdTRUE) {
                    vSemaphoreDelete(done);
                    ESP_LOGI(TAG, "Power OFF step2: shutdown hint finished");
                } else {
                    ESP_LOGW(TAG, "Power OFF UI timeout, pulse PG2(GPIO%d) anyway", PG2_HOLD_GPIO);
                }
            }
        } else {
            ShowPowerOverlay(arg->message.c_str(), KEY_SHUTDOWN_HINT_HOLD_MS);
            SealPowerOffUi();
            delete arg;
            if (done != nullptr) {
                vSemaphoreDelete(done);
            }
            ESP_LOGI(TAG, "Power OFF step2: shutdown hint finished (inline)");
        }

        ESP_LOGW(TAG, "Power OFF step3: PG2(GPIO%d) pulse active=%d for %d ms",
                 PG2_HOLD_GPIO, PG2_HOLD_ACTIVE_LEVEL, PG2_POWER_OFF_PULSE_MS);
        gpio_set_level(PG2_HOLD_GPIO, PG2_HOLD_ACTIVE_LEVEL);
        vTaskDelay(pdMS_TO_TICKS(PG2_POWER_OFF_PULSE_MS));
        gpio_set_level(PG2_HOLD_GPIO, !PG2_HOLD_ACTIVE_LEVEL);

        vTaskDelay(pdMS_TO_TICKS(200));
        ESP_LOGW(TAG, "PG2 power-off pulse sent; if rails stay up (USB/debug), unplug to fully power down");
        for (;;) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }

    void ShowPowerOverlay(const char* message, int hold_ms = KEY_SHUTDOWN_HINT_HOLD_MS)
    {
        auto* emote_display = vocat::GetVocatUiDisplay(display_);
        if (emote_display != nullptr) {
            emote_display->ShowPowerOverlay(message, hold_ms);
        } else if (hold_ms > 0) {
            vTaskDelay(pdMS_TO_TICKS(hold_ms));
        }
    }

    void SealPowerOffUi()
    {
        auto* ui = vocat::GetVocatUiDisplay(display_);
        if (ui != nullptr) {
            ui->SealPowerOffUi();
        }
    }

    void ShowStartupStatus(const char* message)
    {
        auto* emote_display = vocat::GetVocatUiDisplay(display_);
        if (emote_display != nullptr) {
            emote_display->SetStatus(message);
        }
    }

    std::string BuildStartupBatteryMessage(bool charge_supported) const
    {
        std::string message = Lang::Strings::STARTUP_BATTERY_LOW;
        message += "\n";
        message += charge_supported ? Lang::Strings::STARTUP_BATTERY_CHARGING
                                    : Lang::Strings::STARTUP_BATTERY_NEED_CHARGE;
        message += "\n";
        message += Lang::Strings::STARTUP_BATTERY_TRY_LATER;
        return message;
    }

    void CheckLowBatteryNotify(bool startup_check = false)
    {
        BatterySnapshot battery;
        if (!ReadBatterySnapshot(battery)) {
            return;
        }

        if (battery.charging) {
            ESP_LOGI(TAG, "Battery charging, low battery shutdown skipped: %d%% %umV %dmA",
                     battery.level, battery.voltage_mv, battery.current_ma);
            low_battery_notified_ = false;
            low_battery_shutdown_count_ = 0;
            return;
        }

        if (battery.level >= kLowBatteryRecoverLevel &&
            battery.voltage_mv > kRuntimeCriticalVoltageMv) {
            low_battery_notified_ = false;
            low_battery_shutdown_count_ = 0;
            return;
        }

        if (battery.level <= kLowBatteryShutdownLevel ||
            battery.voltage_mv <= kRuntimeCriticalVoltageMv) {
            low_battery_shutdown_count_++;
            ESP_LOGW(TAG, "Critical low battery: %d%% %umV %dmA (%d/%d)",
                     battery.level, battery.voltage_mv, battery.current_ma,
                     low_battery_shutdown_count_, kLowBatteryShutdownConfirmCount);
            if (startup_check) {
                PowerOff(Lang::Strings::BATTERY_LOW_SHUTDOWN);
            }
            if (low_battery_shutdown_count_ >= kLowBatteryShutdownConfirmCount) {
                PowerOff(Lang::Strings::BATTERY_LOW_SHUTDOWN);
            }
        } else {
            low_battery_shutdown_count_ = 0;
        }

        if (battery.level <= kLowBatteryNotifyLevel && !low_battery_notified_) {
            low_battery_notified_ = true;
            ESP_LOGW(TAG, "Low battery: %d%% %umV %dmA",
                     battery.level, battery.voltage_mv, battery.current_ma);
            auto* display = GetDisplay();
            if (display != nullptr) {
                display->ShowNotification(Lang::Strings::BATTERY_BELOW_10_NEED_CHARGE, 5000);
            }
        }
    }

    void StartLowBatteryMonitor()
    {
        if (low_battery_timer_ != nullptr) {
            return;
        }

        const esp_timer_create_args_t timer_args = {
            .callback = &EspVocat::low_battery_timer_callback,
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "vocat_low_bat",
            .skip_unhandled_events = true,
        };
        ESP_ERROR_CHECK(esp_timer_create(&timer_args, &low_battery_timer_));
        ESP_ERROR_CHECK(esp_timer_start_periodic(low_battery_timer_, kLowBatteryCheckIntervalUs));
        CheckLowBatteryNotify(true);
    }

    bool ReadBatterySnapshot(BatterySnapshot& battery)
    {
        if (bq27220_ == nullptr) {
            return false;
        }

        battery_status_t status = {};
        bq27220_get_battery_status(bq27220_, &status);
        if (!status.BATTPRES) {
            return false;
        }

        battery.voltage_mv = bq27220_get_voltage(bq27220_);
        battery.current_ma = bq27220_get_current(bq27220_);
        const int soc = static_cast<int>(bq27220_get_state_of_charge(bq27220_));
        battery.level = std::max(0, std::min(100, soc - kBatteryDisplaySocOffset));

        /* FC = Full Charge (already full), not "currently charging". Using it
         * here kept the bolt icon stuck after unplug while FC stayed set. */
        if (battery.current_ma >= kBatteryChargeEnterMa) {
            battery_charging_latched_ = true;
        } else if (status.DSG || battery.current_ma <= kBatteryChargeExitMa) {
            battery_charging_latched_ = false;
        }

        battery.charging = battery_charging_latched_;
        if (battery.charging) {
            battery.discharging = false;
        } else if (status.DSG || battery.current_ma < kBatteryChargeExitMa) {
            battery.discharging = true;
        } else {
            battery.discharging = false;
        }
        return true;
    }

    bool HasStartupChargeSupport(const BatterySnapshot& battery) const
    {
        return battery.charging ||
               (!battery.discharging && battery.current_ma > kBatteryChargeExitMa);
    }

    void StartupBatteryGate()
    {
        BatterySnapshot battery;
        if (!ReadBatterySnapshot(battery)) {
            ESP_LOGW(TAG, "Startup battery gate skipped: BQ27220 not ready");
            return;
        }

        ESP_LOGI(TAG, "Startup battery: %d%% %umV %dmA charging=%d discharging=%d",
                 battery.level, battery.voltage_mv, battery.current_ma,
                 battery.charging, battery.discharging);
        if (battery.voltage_mv >= kStartupLowVoltageBlockMv) {
            return;
        }

        const bool charge_supported = HasStartupChargeSupport(battery);
        const std::string message = BuildStartupBatteryMessage(charge_supported);

        if (!charge_supported) {
            ESP_LOGW(TAG, "Startup blocked by low voltage: %umV %dmA, power off",
                     battery.voltage_mv, battery.current_ma);
            /* 直接进关机全屏提示，避免再插入其它状态文案。 */
            PowerOff(message.c_str());
        }

        /* 等待充电：临时全屏提示，不可走 ShowPowerOverlay（会停掉 LVGL 导致后续 SetupUI 失败）。 */
        ForceBacklightOnForCriticalUi();
        if (auto* ui = vocat::GetVocatUiDisplay(display_); ui != nullptr) {
            ui->ShowTemporaryFullscreenHint(message.c_str(), 2000);
        }
        ShowStartupStatus(Lang::Strings::STARTUP_BATTERY_STATUS_CHARGING);

        ESP_LOGW(TAG, "Startup blocked by low voltage: %umV %dmA, waiting for charge",
                 battery.voltage_mv, battery.current_ma);
        while (true) {
            vTaskDelay(pdMS_TO_TICKS(kStartupBatteryCheckIntervalMs));
            if (!ReadBatterySnapshot(battery)) {
                ESP_LOGW(TAG, "Startup battery wait: read failed");
                continue;
            }

            ESP_LOGW(TAG, "Startup battery wait: %d%% %umV %dmA charging=%d discharging=%d",
                     battery.level, battery.voltage_mv, battery.current_ma,
                     battery.charging, battery.discharging);
            if (battery.voltage_mv >= kStartupVoltageRecoverMv) {
                ESP_LOGI(TAG, "Startup battery recovered to %umV, restarting", battery.voltage_mv);
                esp_restart();
            }

            if (!HasStartupChargeSupport(battery)) {
                ESP_LOGW(TAG, "Startup charge support lost at %umV %dmA, power off",
                         battery.voltage_mv, battery.current_ma);
                const std::string power_off_message = BuildStartupBatteryMessage(false);
                PowerOff(power_off_message.c_str());
            }
        }
    }

    void HidePowerOverlay()
    {
        auto* emote_display = vocat::GetVocatUiDisplay(display_);
        if (emote_display != nullptr) {
            emote_display->HidePowerOverlay();
        }
    }

    bool ShowBootAnimation()
    {
        auto* emote_display = vocat::GetVocatUiDisplay(display_);
        if (emote_display != nullptr) {
            return emote_display->ShowBootAnimation();
        }
        return false;
    }

    static void boot_power_overlay_task(void* arg)
    {
        auto* self = static_cast<EspVocat*>(arg);
        if (self == nullptr) {
            vTaskDelete(NULL);
            return;
        }
        auto& assets = Assets::GetInstance();
        const int64_t start_time = esp_timer_get_time();
        const int64_t deadline = start_time + 5000000;
        constexpr int64_t kAutoBootAnimationFallbackMs = 4200;
        bool initializing_status_shown = false;
        bool loading_assets_status_shown = false;
        while (esp_timer_get_time() < deadline) {
            if (self->power_off_in_progress_.load()) {
                ESP_LOGW(TAG, "Boot overlay aborted: power-off in progress");
                vTaskDelete(NULL);
                return;
            }
            const int64_t elapsed_ms = (esp_timer_get_time() - start_time) / 1000;
            auto* ui = vocat::GetVocatUiDisplay(self->display_);
            const bool ui_ready = ui != nullptr && ui->IsSetupUICalled();
            if (ui_ready && !initializing_status_shown) {
                self->ShowStartupStatus(Lang::Strings::INITIALIZING);
                initializing_status_shown = true;
            } else if (ui_ready && !loading_assets_status_shown && elapsed_ms >= 3000) {
                self->ShowStartupStatus(Lang::Strings::LOADING_ASSETS);
                loading_assets_status_shown = true;
            }
            if (!assets.partition_valid()) {
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            if (!ui_ready) {
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            if (elapsed_ms < kAutoBootAnimationFallbackMs) {
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            if (self->ShowBootAnimation()) {
                vTaskDelete(NULL);
                return;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        self->ShowStartupStatus(Lang::Strings::CONNECTING);
        ESP_LOGW(TAG, "Boot animation skipped: boot.eaf not ready before timeout");
        vTaskDelete(NULL);
    }

    void InitializePowerKeyGpio()
    {
        gpio_config_t io_conf = {};
        io_conf.intr_type = GPIO_INTR_DISABLE;
        io_conf.mode = GPIO_MODE_INPUT;
        io_conf.pin_bit_mask = 1ULL << PG1_POWER_KEY_GPIO;
        io_conf.pull_down_en = GPIO_PULLDOWN_ENABLE;
        io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
        ESP_ERROR_CHECK(gpio_config(&io_conf));
        ESP_LOGI(TAG, "PG1 power key ready: GPIO%d active_level=%d (pressed=high)",
                 PG1_POWER_KEY_GPIO, PG1_POWER_KEY_ACTIVE_LEVEL);
    }

    int ReadPowerKeyLevel() const
    {
        return gpio_get_level(PG1_POWER_KEY_GPIO);
    }

    bool IsPowerKeyPressed() const
    {
        return ReadPowerKeyLevel() == PG1_POWER_KEY_ACTIVE_LEVEL;
    }

    static void power_off_worker_task(void* arg)
    {
        auto* self = static_cast<EspVocat*>(arg);
        self->PowerOff(Lang::Strings::DEVICE_SHUTDOWN);
        vTaskDelete(nullptr);
    }

    void StartPowerOffFromKey()
    {
        if (power_off_in_progress_.load()) {
            return;
        }
        ESP_LOGW(TAG, "[POWER] Long-press %d ms → show shutdown hint then PG2",
                 KEY_SW1_LONG_PRESS_MS);
        BaseType_t ok = xTaskCreate(power_off_worker_task, "power_off", 6144, this, 6, nullptr);
        if (ok != pdPASS) {
            ESP_LOGW(TAG, "[POWER] power_off task create failed, run inline");
            PowerOff(Lang::Strings::DEVICE_SHUTDOWN);
        }
    }

    static void power_key_task(void* arg)
    {
        auto* self = static_cast<EspVocat*>(arg);
        enum class Phase {
            WaitBootRelease, /* 上电按键可能仍按下：先等松开 */
            PostArmIgnore,   /* 松开后忽略一段，滤掉开机抖动 */
            WaitIdle,        /* 忽略结束时若仍按着：必须再松开一次才允许关机长按 */
            Ready,           /* 只统计 Ready 之后新按下的长按 */
        };

        Phase phase = self->IsPowerKeyPressed() ? Phase::WaitBootRelease : Phase::PostArmIgnore;
        int press_ms = 0;
        int release_stable_ms = 0;
        int release_reset_ms = 0;
        int press_stable_ms = 0;
        int post_arm_ignore_ms = (phase == Phase::PostArmIgnore) ? KEY_POST_ARM_IGNORE_MS : 0;
        int last_logged_press_ms = 0;
        bool shutdown_started = false;

        if (phase == Phase::WaitBootRelease) {
            ESP_LOGI(TAG, "[POWER] Boot: wait key release before arming long-press off");
        } else {
            ESP_LOGI(TAG, "[POWER] Boot: key idle, ignore window %d ms", KEY_POST_ARM_IGNORE_MS);
        }

        while (true) {
            if (shutdown_started || self->power_off_in_progress_.load()) {
                vTaskDelay(pdMS_TO_TICKS(KEY_GPIO_POLL_MS));
                continue;
            }

            const bool pressed = self->IsPowerKeyPressed();

            switch (phase) {
            case Phase::WaitBootRelease:
                if (!pressed) {
                    release_stable_ms += KEY_GPIO_POLL_MS;
                    if (release_stable_ms >= KEY_ARM_RELEASE_STABLE_MS) {
                        phase = Phase::PostArmIgnore;
                        post_arm_ignore_ms = KEY_POST_ARM_IGNORE_MS;
                        release_stable_ms = 0;
                        press_ms = 0;
                        press_stable_ms = 0;
                        release_reset_ms = 0;
                        last_logged_press_ms = 0;
                        ESP_LOGI(TAG, "[POWER] Released after boot; ignore presses %d ms",
                                 KEY_POST_ARM_IGNORE_MS);
                    }
                } else {
                    release_stable_ms = 0;
                }
                break;

            case Phase::PostArmIgnore:
                post_arm_ignore_ms -= KEY_GPIO_POLL_MS;
                press_ms = 0;
                press_stable_ms = 0;
                release_reset_ms = 0;
                last_logged_press_ms = 0;
                if (post_arm_ignore_ms <= 0) {
                    if (pressed) {
                        /* 开机手指还没抬完：不能直接开始计长按。 */
                        phase = Phase::WaitIdle;
                        release_stable_ms = 0;
                        ESP_LOGI(TAG, "[POWER] Ignore ended while still held → wait release before ready");
                    } else {
                        phase = Phase::Ready;
                        ESP_LOGI(TAG, "[POWER] Ready: hold %d ms to show shutdown hint",
                                 KEY_SW1_LONG_PRESS_MS);
                    }
                }
                break;

            case Phase::WaitIdle:
                if (!pressed) {
                    release_stable_ms += KEY_GPIO_POLL_MS;
                    if (release_stable_ms >= KEY_ARM_RELEASE_STABLE_MS) {
                        phase = Phase::Ready;
                        press_ms = 0;
                        press_stable_ms = 0;
                        release_reset_ms = 0;
                        last_logged_press_ms = 0;
                        ESP_LOGI(TAG, "[POWER] Ready after idle: hold %d ms to show shutdown hint",
                                 KEY_SW1_LONG_PRESS_MS);
                    }
                } else {
                    release_stable_ms = 0;
                }
                break;

            case Phase::Ready:
                if (pressed) {
                    release_reset_ms = 0;
                    press_stable_ms += KEY_GPIO_POLL_MS;
                    if (press_stable_ms >= KEY_PRESS_STABLE_MS) {
                        press_ms += KEY_GPIO_POLL_MS;
                        if (press_ms - last_logged_press_ms >= 500) {
                            last_logged_press_ms = press_ms;
                            ESP_LOGI(TAG, "[POWER] holding %d/%d ms", press_ms, KEY_SW1_LONG_PRESS_MS);
                        }
                        if (press_ms >= KEY_SW1_LONG_PRESS_MS) {
                            shutdown_started = true;
                            self->StartPowerOffFromKey();
                            press_ms = 0;
                            press_stable_ms = 0;
                            release_reset_ms = 0;
                            last_logged_press_ms = 0;
                        }
                    }
                } else if (press_ms > 0 || press_stable_ms > 0) {
                    release_reset_ms += KEY_GPIO_POLL_MS;
                    if (release_reset_ms >= KEY_RELEASE_RESET_MS) {
                        press_ms = 0;
                        press_stable_ms = 0;
                        release_reset_ms = 0;
                        last_logged_press_ms = 0;
                    }
                } else {
                    release_reset_ms = 0;
                }
                break;
            }

            vTaskDelay(pdMS_TO_TICKS(KEY_GPIO_POLL_MS));
        }
    }

    void InitializePowerKey()
    {
        InitializePowerOffGpio();
        InitializePowerKeyGpio();
        BaseType_t ok = xTaskCreate(power_key_task, "power_key", 3072, this, 5, &power_key_task_handle_);
        if (ok != pdPASS) {
            power_key_task_handle_ = nullptr;
            ESP_LOGE(TAG, "[POWER] failed to create power_key task");
        } else {
            ESP_LOGI(TAG, "[POWER] power_key task started (PG1=GPIO%d PG2=GPIO%d)",
                     PG1_POWER_KEY_GPIO, PG2_HOLD_GPIO);
        }
    }

    static void imu_event_task(void* arg)
    {
        auto* self = static_cast<EspVocat*>(arg);
        if (self == nullptr || !self->motion_sensor_ready_) {
            vTaskDelete(NULL);
            return;
        }

        Qma6100pMotion::RawSample prev = {};
        Qma6100pMotion::RawSample cur = {};
        bool has_prev = false;
        int64_t last_shake_ms = 0;
        int64_t last_motion_debug_ms = 0;
        int read_fail_count = 0;
        int motion_hit_count = 0;
        constexpr const char* kMotionSensorName = "QMA6100P";
        constexpr int kShakeDynamicThreshold = 8500;
        constexpr int kShakeFrameDeltaThreshold = 4500;
        constexpr int kMotionHitRequired = 3;
        constexpr int64_t kShakeCooldownMs = 6000;
        int32_t gravity_ax = 0;
        int32_t gravity_ay = 0;
        int32_t gravity_az = 0;
        bool has_gravity = false;

        while (true) {
            if (!EspVocatGyroEnabled()) {
                vTaskDelay(pdMS_TO_TICKS(80));
                continue;
            }
            if (Qma6100pMotion::ReadRaw(cur)) {
                read_fail_count = 0;
                if (has_prev) {
                    int dx = abs(static_cast<int>(cur.ax) - static_cast<int>(prev.ax));
                    int dy = abs(static_cast<int>(cur.ay) - static_cast<int>(prev.ay));
                    int dz = abs(static_cast<int>(cur.az) - static_cast<int>(prev.az));
                    int shake_score = dx + dy + dz;

                    int64_t now_ms = esp_timer_get_time() / 1000;
                    if (!has_gravity) {
                        gravity_ax = cur.ax;
                        gravity_ay = cur.ay;
                        gravity_az = cur.az;
                        has_gravity = true;
                    }
                    const int dynamic_score =
                        abs(static_cast<int>(cur.ax) - static_cast<int>(gravity_ax)) +
                        abs(static_cast<int>(cur.ay) - static_cast<int>(gravity_ay)) +
                        abs(static_cast<int>(cur.az) - static_cast<int>(gravity_az));
                    const int frame_delta_score = shake_score;
                    gravity_ax += (static_cast<int32_t>(cur.ax) - gravity_ax) / 16;
                    gravity_ay += (static_cast<int32_t>(cur.ay) - gravity_ay) / 16;
                    gravity_az += (static_cast<int32_t>(cur.az) - gravity_az) / 16;
                    shake_score = dynamic_score;
                    if (dynamic_score > kShakeDynamicThreshold &&
                        frame_delta_score > kShakeFrameDeltaThreshold) {
                        ++motion_hit_count;
                    } else if (motion_hit_count > 0) {
                        --motion_hit_count;
                    }

                    if (motion_hit_count >= kMotionHitRequired &&
                        (now_ms - last_shake_ms) > kShakeCooldownMs) {
                        motion_hit_count = 0;
                        last_shake_ms = now_ms;
                        // "dizzy/nauseated" are not guaranteed in current assets, use supported fallback.
                        ESP_LOGI(TAG, "%s motion detected, accel_score=%d frame_delta=%d",
                                 kMotionSensorName, shake_score, frame_delta_score);
                        auto* emote_display = vocat::GetVocatUiDisplay(
                            Board::GetInstance().GetDisplay());
                        if (emote_display != nullptr &&
                            emote_display->ShouldIgnoreHeadTouchForMenuUi()) {
                            ESP_LOGD(TAG, "Shake ignored on menu UI");
                        } else {
                            Application::GetInstance().TriggerWakeWord(Lang::Strings::SHAKE_USER);
                            self->ShowTemporaryEmotion("confused", 6000);
                        }
                    } else if (shake_score > (kShakeDynamicThreshold / 2) &&
                               (now_ms - last_motion_debug_ms) > 2000) {
                        last_motion_debug_ms = now_ms;
                        ESP_LOGI(TAG, "%s motion sample: dynamic=%d frame_delta=%d hit=%d raw=(%d,%d,%d)",
                                 kMotionSensorName, shake_score, frame_delta_score,
                                 motion_hit_count, cur.ax, cur.ay, cur.az);
                    }
                }
                if (!has_gravity) {
                    gravity_ax = cur.ax;
                    gravity_ay = cur.ay;
                    gravity_az = cur.az;
                    has_gravity = true;
                }
                prev = cur;
                has_prev = true;
            } else if (++read_fail_count % 50 == 0) {
                ESP_LOGW(TAG, "%s motion read failed, count=%d", kMotionSensorName, read_fail_count);
            }
            vTaskDelay(pdMS_TO_TICKS(80));
        }
    }

    void InitializeI2c()
    {
        i2c_config_t i2c_cfg = {
            .mode = I2C_MODE_MASTER,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .sda_pullup_en = true,
            .scl_pullup_en = true,
            .master = {
                .clk_speed = 400000,
            },
            .clk_flags = 0,
        };
        shared_i2c_bus_handle_ = i2c_bus_create(I2C_NUM_0, &i2c_cfg);
        if (!shared_i2c_bus_handle_) {
            ESP_LOGE(TAG, "Failed to create shared I2C bus");
            ESP_ERROR_CHECK(ESP_FAIL);
        }
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 3, 0) && !CONFIG_I2C_BUS_BACKWARD_CONFIG
        i2c_bus_ = i2c_bus_get_internal_bus_handle(shared_i2c_bus_handle_);
#else
#error "ESP-VoCat board requires i2c_bus_get_internal_bus_handle() support"
#endif
        if (!i2c_bus_) {
            ESP_LOGE(TAG, "Failed to get I2C master handle");
            ESP_ERROR_CHECK(ESP_FAIL);
        }

        temperature_sensor_config_t temp_sensor_config = TEMPERATURE_SENSOR_CONFIG_DEFAULT(10, 50);
        ESP_ERROR_CHECK(temperature_sensor_install(&temp_sensor_config, &temp_sensor));
        ESP_ERROR_CHECK(temperature_sensor_enable(temp_sensor));
    }
    static void touch_isr_callback(void* arg)
    {
        Cst816s* touchpad = static_cast<Cst816s*>(arg);
        if (touchpad != nullptr) {
            touchpad->NotifyTouchEvent();
        }
    }

    static void touch_event_task(void* arg)
    {
        Cst816s* touchpad = static_cast<Cst816s*>(arg);
        if (touchpad == nullptr) {
            ESP_LOGE(TAG, "Invalid touchpad pointer in touch_event_task");
            vTaskDelete(NULL);
            return;
        }

        bool suppress_music_release = false;
        while (true) {
            const TickType_t wait_ticks = touchpad->IsTouched() ? pdMS_TO_TICKS(16) : portMAX_DELAY;
            if (touchpad->WaitForTouchEvent(wait_ticks) || touchpad->IsTouched()) {
                auto &app = Application::GetInstance();
                auto &board = (EspVocat &)Board::GetInstance();

                ESP_LOGD(TAG, "Touch event, TP_PIN_NUM_INT: %d", gpio_get_level(TP_PIN_NUM_INT));
                touchpad->UpdateTouchPoint();
                auto touch_event = touchpad->CheckTouchEvent();
                auto* emote_display = vocat::GetVocatUiDisplay(board.GetDisplay());

                auto calc_ring_segment = [](int x, int y) -> int {
                    constexpr int kOuterDiameter = 360;
                    constexpr int kInnerDiameter = 220;
                    const float cx = DISPLAY_WIDTH * 0.5f;
                    const float cy = DISPLAY_HEIGHT * 0.5f;
                    const float dx = static_cast<float>(x) - cx;
                    const float dy = static_cast<float>(y) - cy;
                    const float r2 = dx * dx + dy * dy;
                    const float outer_r = kOuterDiameter * 0.5f;
                    const float inner_r = kInnerDiameter * 0.5f;
                    const float outer_r2 = outer_r * outer_r;
                    const float inner_r2 = inner_r * inner_r;
                    if (x < 0 || y < 0 || r2 > outer_r2 || r2 < inner_r2) {
                        return -1;
                    }
                    constexpr float kTwoPi = 6.28318530718f;
                    float angle = std::atan2(dy, dx);
                    if (angle < 0.0f) {
                        angle += kTwoPi;
                    }
                    constexpr int kRingSegmentCount = 9;
                    int segment = static_cast<int>(angle / (kTwoPi / static_cast<float>(kRingSegmentCount)));
                    if (segment < 0) segment = 0;
                    if (segment >= kRingSegmentCount) segment = kRingSegmentCount - 1;
                    return segment;
                };

                auto handle_music_main_icon_touch = [&board, emote_display](int tx, int ty) -> bool {
                    if (emote_display == nullptr || !emote_display->IsMusicPageVisible() ||
                        emote_display->IsMusicPlaylistVisible() ||
                        emote_display->IsMusicDownloadProgressVisible() ||
                        emote_display->IsMusicMoreMenuVisible()) {
                        return false;
                    }
                    auto hit_bottom_icon = [tx, ty](int min_x, int max_x) -> bool {
                        return tx >= min_x && tx <= max_x && ty >= 276 && ty <= 336;
                    };
                    auto hit_rect = [tx, ty](int cx, int cy, int w, int h) -> bool {
                        const int half_w = w / 2;
                        const int half_h = h / 2;
                        return tx >= (cx - half_w) && tx <= (cx + half_w) &&
                               ty >= (cy - half_h) && ty <= (cy + half_h);
                    };
                    if (hit_rect(180, 338, 184, 48)) {
                        ESP_LOGI(TAG, "Music back menu pressed");
                        Application::GetInstance().Schedule([emote_display]() {
                            if (emote_display != nullptr) {
                                emote_display->ReturnToMainMenu();
                            }
                        });
                        return true;
                    }
                    constexpr int kMusicCtrlIconCy = 206;
                    if (hit_bottom_icon(20, 124)) {
                        return false;
                    }
                    if (hit_bottom_icon(125, 235)) {
                        return false;
                    }
                    if (hit_bottom_icon(236, 340)) {
                        return false;
                    }
                    if (hit_rect(70, kMusicCtrlIconCy, 64, 64)) {
                        ESP_LOGI(TAG, "Music previous icon pressed");
                        emote_display->MusicPrevious();
                        const std::string selected_track = emote_display->GetCurrentMusicTrackName();
                        if (!selected_track.empty()) {
                            TF_Music_play_async(selected_track);
                        }
                        return true;
                    }
                    if (hit_rect(290, kMusicCtrlIconCy, 64, 64)) {
                        ESP_LOGI(TAG, "Music next icon pressed");
                        emote_display->MusicNext();
                        const std::string selected_track = emote_display->GetCurrentMusicTrackName();
                        if (!selected_track.empty()) {
                            TF_Music_play_async(selected_track);
                        }
                        return true;
                    }
                    if (hit_rect(180, kMusicCtrlIconCy, 120, 92)) {
                        auto* music_player = board.GetMusic();
                        if (music_player != nullptr && music_player->MusicPlaying() && !music_player->IsPaused()) {
                            music_player->Pause();
                            emote_display->SyncMusicPlayback(music_player->Get_song_name(),
                                                             -1,
                                                             false);
                        } else if (music_player != nullptr && music_player->MusicPlaying() && music_player->IsPaused()) {
                            music_player->Resume();
                            emote_display->SyncMusicPlayback(music_player->Get_song_name(),
                                                             -1,
                                                             true);
                        } else if (music_player != nullptr) {
                            (void)emote_display->TryStartLocalMusicPlayback();
                        }
                        ESP_LOGI(TAG, "Music play icon pressed");
                        return true;
                    }
                    return false;
                };

                if (touch_event == Cst816s::TOUCH_PRESS) {
                    suppress_music_release = false;
                    if (emote_display != nullptr && emote_display->IsMusicPageVisible()) {
                        const auto& tp = touchpad->GetTouchPoint();
                        if (handle_music_main_icon_touch(tp.x, tp.y)) {
                            suppress_music_release = true;
                            board.ShowHappyTouchFeedback();
                            continue;
                        }
                    }

                    if (emote_display != nullptr && emote_display->IsRingMenuVisible()) {
                        const auto& tp = touchpad->GetTouchPoint();
                        const int segment = calc_ring_segment(tp.x, tp.y);
                        if (segment >= 0) {
                            emote_display->SetRingMenuPressedSegment(segment);
                        } else {
                            emote_display->ClearRingMenuPressedSegment();
                        }
                    }

                    if (emote_display != nullptr && emote_display->IsHourglassPageVisible()) {
                        const auto& tp = touchpad->GetTouchPoint();
                        emote_display->HandleHourglassPickerFingerDown(tp.x, tp.y);
                    }

                    if (emote_display != nullptr && emote_display->IsClockPageVisible()) {
                        const auto& tp = touchpad->GetTouchPoint();
                        emote_display->HandleClockPickerFingerDown(tp.x, tp.y);
                    }

                    if (emote_display != nullptr && emote_display->IsSettingsPageVisible()) {
                        const auto& tp = touchpad->GetTouchPoint();
                        emote_display->HandleSettingsTouchPress(tp.x, tp.y);
                    }

                }

                if (touch_event == Cst816s::TOUCH_HOLD) {

                    if (emote_display != nullptr && emote_display->IsClockPageVisible() &&
                        !emote_display->IsAlarmRinging()) {
                        const auto& tp = touchpad->GetTouchPoint();
                        if (emote_display->HandleClockPickerFingerMove(tp.x, tp.y)) {
                            continue;
                        }
                    }
                }

                if (touch_event == Cst816s::TOUCH_HOLD) {
                    if (emote_display != nullptr && emote_display->IsSettingsPageVisible()) {
                        const auto& tp = touchpad->GetTouchPoint();
                        if (emote_display->HandleSettingsTouchHold(tp.x, tp.y)) {
                            continue;
                        }
                    }
                }

                if (touch_event == Cst816s::TOUCH_HOLD) {

                    if (emote_display != nullptr && emote_display->IsHourglassPageVisible()) {
                        const auto& tp = touchpad->GetTouchPoint();
                        if (emote_display->HandleHourglassPickerFingerMove(tp.x, tp.y)) {
                            continue;
                        }
                    }
                }

                if (touch_event == Cst816s::TOUCH_RELEASE) {
                    if (suppress_music_release) {
                        suppress_music_release = false;
                        continue;
                    }
                    int sdx = 0;
                    int sdy = 0;
                    int sx = -1;
                    int sy = -1;
                    int ex = -1;
                    int ey = -1;
                    touchpad->TakeSwipeDelta(&sdx, &sdy, &sx, &sy, &ex, &ey);
                    if (sx < 0 || sy < 0) {
                        touchpad->GetLastFingerPos(&sx, &sy);
                        ex = sx;
                        ey = sy;
                    }
                    if (emote_display != nullptr &&
                        emote_display->IsIntimacyPageVisible()) {
                        if (emote_display->HandleIntimacyTouchRelease(sdx, sdy, sx, sy, ex, ey)) {
                            board.ShowHappyTouchFeedback();
                            continue;
                        }
                    }
                    if (emote_display != nullptr &&
                        (emote_display->IsClockPageVisible() || emote_display->IsAlarmRinging())) {
                        ESP_LOGI(TAG, "Touch release routed to clock handler (clock=%d, ringing=%d) sdx=%d sdy=%d sx=%d sy=%d ex=%d ey=%d",
                                 emote_display->IsClockPageVisible(), emote_display->IsAlarmRinging(),
                                 sdx, sdy, sx, sy, ex, ey);
                        if (emote_display->HandleClockTouchRelease(sdx, sdy, sx, sy, ex, ey)) {
                            board.ShowHappyTouchFeedback();
                            continue;
                        }
                    }


                    if (emote_display != nullptr && emote_display->IsSettingsPageVisible()) {
                        ESP_LOGI(TAG, "Touch release routed to settings handler sdx=%d sdy=%d sx=%d sy=%d ex=%d ey=%d",
                                 sdx, sdy, sx, sy, ex, ey);
                        if (emote_display->HandleSettingsTouchRelease(sdx, sdy, sx, sy, ex, ey)) {
                            board.ShowHappyTouchFeedback();
                            continue;
                        }
                    }

                    if (emote_display != nullptr && emote_display->IsHourglassPageVisible()) {
                        if (emote_display->HandleHourglassTouchRelease(sdx, sdy, sx, sy, ex, ey)) {

                            board.ShowHappyTouchFeedback();
                            continue;
                        }
                    }

                    if (emote_display != nullptr && emote_display->IsTelnetDictationPageVisible()) {
                        if (emote_display->HandleTelnetDictationTouchRelease(sdx, sdy, sx, sy, ex, ey)) {
                            board.ShowHappyTouchFeedback();
                            continue;
                        }
                    }

                    if (emote_display != nullptr && emote_display->IsOpenClawPageVisible()) {
                        if (emote_display->HandleOpenClawTouchRelease(sdx, sdy, sx, sy, ex, ey)) {
                            board.ShowHappyTouchFeedback();
                            continue;
                        }
                    }

                    constexpr int kMinSwipePx = 55;
                    const int adx = sdx >= 0 ? sdx : -sdx;
                    const int ady = sdy >= 0 ? sdy : -sdy;
                    const bool horizontal_swipe = (adx >= kMinSwipePx) && (adx > ady);
                    constexpr int kMinUpSwipePx = 70;
                    const bool upward_swipe = (sdy <= -kMinUpSwipePx) && (ady > adx);
                    constexpr int kMinDownSwipePx = 70;
                    const bool downward_swipe = (sdy >= kMinDownSwipePx) && (ady > adx);
                    constexpr int kTapSlopPx = 18;
                    const bool tap_candidate = adx <= kTapSlopPx && ady <= kTapSlopPx;
                    const bool from_bottom = (sy >= 280);
                    if (upward_swipe && from_bottom && emote_display != nullptr &&
                        emote_display->IsMusicPageVisible()) {
                        ESP_LOGI(TAG, "Music page bottom swipe ignored");
                        continue;
                    } else if (upward_swipe && from_bottom && emote_display != nullptr &&
                               emote_display->ShouldIgnoreHeadTouchForMenuUi()) {
                        ESP_LOGD(TAG, "Bottom-up swipe ignored on module page");
                        continue;
                    } else if (upward_swipe && from_bottom && emote_display != nullptr) {
                        Application::GetInstance().Schedule([emote_display]() {
                            if (emote_display == nullptr) {
                                return;
                            }
                            emote_display->TriggerRingMenuFromBottom(true);
                        });
                        board.ShowHappyTouchFeedback();
                        continue;
                    } else if (downward_swipe && emote_display != nullptr && emote_display->IsRingMenuVisible()) {
                        ESP_LOGI(TAG, "Ring menu downward swipe ignored");
                        continue;
                    } else if (emote_display != nullptr && emote_display->IsRingMenuVisible()) {
                        // 圆环目录可见时，优先做分区点击命中，不再触发 AI 状态切换。
                        const int segment = calc_ring_segment(ex, ey);
                        emote_display->ClearRingMenuPressedSegment();
                        if (segment >= 0) {
                            RingMenuActionContext ring_ctx{app, board, emote_display, ex, ey, segment};
                            if (!DispatchRingMenuSegmentAction(segment, ring_ctx)) {
                                ESP_LOGW(TAG, "Ring menu click: no handler for segment=%d", segment + 1);
                            }
                        } else {
                            ESP_LOGI(TAG, "Ring menu click: out of ring (x=%d,y=%d)", ex, ey);
                        }
                    } else if (emote_display != nullptr && emote_display->IsPicturePageVisible()) {
                        // 图片全屏页自行处理点击/滑动，避免普通点击切换 AI 状态。
                        emote_display->HandlePictureTouchRelease(sdx, sdy, sx, sy, ex, ey);
                        board.ShowHappyTouchFeedback();
                    } else if (emote_display != nullptr && emote_display->IsMusicPageVisible() &&
                               (emote_display->IsMusicDownloadProgressVisible() ||
                                emote_display->IsMusicPlaylistVisible() ||
                                emote_display->IsMusicMoreMenuVisible())) {
                        if (emote_display->IsMusicDownloadProgressVisible()) {
                            (void)emote_display->HandleMusicDownloadProgressTouchRelease(sx, sy, ex, ey);
                        } else if (emote_display->IsMusicPlaylistVisible()) {
                            (void)emote_display->HandleMusicPlaylistTouchRelease(sdy, sx, sy, ex, ey);
                        } else if (emote_display->IsMusicMoreMenuVisible()) {
                            (void)emote_display->HandleMusicMoreMenuTouchRelease(sx, sy, ex, ey);
                        }
                        board.ShowHappyTouchFeedback();
                        continue;
                    } else if (horizontal_swipe) {
                        bool music_handled = false;
                        if (emote_display != nullptr) {
                            if (sdx < 0) {
                                if (emote_display->IsMusicPageVisible()) {
                                    emote_display->MusicPrevious();
                                    music_handled = true;
                                    ESP_LOGI(TAG, "上一首1");
                                } else if (false) {
                                    auto* player = board.GetMusic();
                                    if (player != nullptr) {
                                        emote_display->SyncMusicPlayback(player->Get_song_name(),
                                                                         player->GetTotalDuration() / 1000,
                                                                         player->MusicPlaying());
                                    }
                                    // Music page is opened only from the ring menu music icon.
                                    //app.StopListening();
                                    ESP_LOGI(TAG, "切换到音乐页");
                                    app.SwitchToIdle();
                                }
                            } else if (emote_display->IsMusicPageVisible()) {
                                ESP_LOGI(TAG, "Music page right swipe ignored");
                                music_handled = true;
                            }
                        }
                        if (music_handled) {
                            board.ShowHappyTouchFeedback();
                        }
	                    } else if (emote_display != nullptr && emote_display->IsMusicPageVisible()) {
	                        const int tx = (ex >= 0) ? ex : sx;
	                        const int ty = (ey >= 0) ? ey : sy;
	                        auto hit_bottom_icon = [tx, ty](int min_x, int max_x) -> bool {
	                            return tx >= min_x && tx <= max_x && ty >= 276 && ty <= 336;
	                        };
	                        auto hit_rect = [tx, ty](int cx, int cy, int w, int h) -> bool {
	                            const int half_w = w / 2;
	                            const int half_h = h / 2;
	                            return tx >= (cx - half_w) && tx <= (cx + half_w) &&
	                                   ty >= (cy - half_h) && ty <= (cy + half_h);
                        };
                        bool handled = false;
                        auto* music_player = board.GetMusic();
                        if (tap_candidate && hit_rect(180, 338, 184, 48)) {
                            ESP_LOGI(TAG, "Music back menu clicked");
                            Application::GetInstance().Schedule([emote_display]() {
                                if (emote_display != nullptr) {
                                    emote_display->ReturnToMainMenu();
                                }
                            });
                            handled = true;
                        }
                        if (emote_display->IsMusicDownloadProgressVisible()) {
                            if (emote_display->HandleMusicDownloadProgressTouchRelease(sx, sy, ex, ey)) {
                                board.ShowHappyTouchFeedback();
                                continue;
                            }
                        }
	                        // 歌单弹层：先处理返回/列表，并吞掉底部音量/更多幽灵热区
	                        if (!handled && emote_display->IsMusicPlaylistVisible()) {
	                            if (emote_display->HandleMusicPlaylistTouchRelease(sdy, sx, sy, ex, ey)) {
	                                handled = true;
	                            }
	                        }
	                        // 主控图标保持在 UI 当前坐标（emote_music_page.cc: kCtrlIconY=26）
	                        // 屏幕中心 y=180，因此图标中心 y=180+26=206。
	                        constexpr int kMusicCtrlIconCy = 206;
	                        if (!handled && tap_candidate && !emote_display->IsMusicPlaylistVisible() &&
	                                   hit_bottom_icon(20, 124)) { // music_icon_volume_
	                            auto* codec = board.GetAudioCodec();
	                            if (codec != nullptr) {
	                                int volume = emote_display->MusicCycleVolumeLevel();
	                                codec->SetOutputVolume(volume);
	                            }
	                            ESP_LOGI(TAG, "Music volume icon clicked");
	                            handled = true;
	                        } else if (!handled && tap_candidate && !emote_display->IsMusicPlaylistVisible() &&
	                                   hit_bottom_icon(125, 235)) { // music_icon_menu_
	                            ESP_LOGI(TAG, "Music menu icon clicked");
	                            emote_display->ToggleMusicPlaylist();
	                            handled = true;
	                        } else if (!handled && tap_candidate && !emote_display->IsMusicPlaylistVisible() &&
	                                   hit_bottom_icon(236, 340)) { // music_icon_more_
	                            ESP_LOGI(TAG, "Music more icon clicked");
	                            emote_display->ToggleMusicMoreMenu();
	                            handled = true;
	                        }
	                        // “更多/下载”弹层可见时优先处理
	                        if (!handled && emote_display->IsMusicMoreMenuVisible()) {
	                            if (emote_display->HandleMusicMoreMenuTouchRelease(sx, sy, ex, ey)) {
	                                handled = true;
	                            }
	                        }
	                        if (!handled && hit_rect(70, kMusicCtrlIconCy, 64, 64)) { // music_icon_last_
	                            ESP_LOGI(TAG, "下一首");
	                            emote_display->MusicPrevious();
	                            const std::string selected_track = emote_display->GetCurrentMusicTrackName();
	                            if (!selected_track.empty()) {
	                                TF_Music_play_async(selected_track);
                            }
                            handled = true;
                        } else if (!handled && hit_rect(290, kMusicCtrlIconCy, 64, 64)) { // music_icon_next_
                            ESP_LOGI(TAG, "上一首");
                            emote_display->MusicNext();
                            const std::string selected_track = emote_display->GetCurrentMusicTrackName();
                            if (!selected_track.empty()) {
                                TF_Music_play_async(selected_track);
                            }
                            handled = true;
                        } else if (!handled && hit_rect(180, kMusicCtrlIconCy, 120, 92)) { // music_icon_start_/stop
                            if (music_player != nullptr && music_player->MusicPlaying() && !music_player->IsPaused()) {
                                music_player->Pause();
                                emote_display->SyncMusicPlayback(music_player->Get_song_name(),
                                                                 -1,
                                                                 false);
                            } else if (music_player != nullptr && music_player->MusicPlaying() && music_player->IsPaused()) {
                                music_player->Resume();
                                emote_display->SyncMusicPlayback(music_player->Get_song_name(),
                                                                 -1,
                                                                 true);
                            } else if (music_player != nullptr) {
                                (void)emote_display->TryStartLocalMusicPlayback();
                            }
                            handled = true;
	                        }
                        if (handled) {
                            board.ShowHappyTouchFeedback();
                        }
                    } else if (app.GetDeviceState() == kDeviceStateStarting ||
                               app.GetDeviceState() == kDeviceStateConnecting ||
                               app.GetDeviceState() == kDeviceStateActivating) {
                        //1秒内点击屏幕3次后进入wifi配置模式
                        static int click_count = 0;
                        static int64_t last_click_time = 0;
                        const int64_t now = esp_timer_get_time();
                        if (now - last_click_time < 1000000) {
                            click_count++;
                        } else {
                            click_count = 1;
                        }
                        last_click_time = now;
                        if (click_count >= 3) {
                            ESP_LOGI(TAG, "Screen triple-click: enter WiFi configuration mode");
                            board.TryResetWifiConfigurationFromStartup();
                            click_count = 0;
                        }
                    } else {
                        app.ToggleChatState();
                    }
                }
            }
        }
    }

    void InitializeBq27220()
    {
        if (shared_i2c_bus_handle_ == nullptr) {
            ESP_LOGE(TAG, "I2C bus not ready, BQ27220 init skipped");
            return;
        }

        vTaskDelay(pdMS_TO_TICKS(50));

        const bq27220_config_t cfg = {
            .i2c_bus = shared_i2c_bus_handle_,
            .cfg = &kBq27220GaugingConfig,
            .cedv = &kBq27220Cedv,
        };
        bq27220_ = bq27220_create(&cfg);
        if (bq27220_ == nullptr) {
            ESP_LOGE(TAG, "BQ27220 initialization failed");
            return;
        }
        ESP_LOGI(TAG, "BQ27220 initialized (I2C 0x55)");
    }

    void InitializeCst816sTouchPad()
    {
#if CONFIG_USE_BROOKESIA_UI
        esp_lcd_panel_io_handle_t tp_io_handle = nullptr;
        /* Manual init: component macro field order mismatches IDF 5.5 struct. */
        esp_lcd_panel_io_i2c_config_t tp_io_config = {
            .dev_addr = ESP_LCD_TOUCH_IO_I2C_CST816S_ADDRESS,
            .on_color_trans_done = nullptr,
            .user_ctx = nullptr,
            .control_phase_bytes = 1,
            .dc_bit_offset = 0,
            .lcd_cmd_bits = 8,
            .lcd_param_bits = 0,
            .flags = {
                .dc_low_on_data = 0,
                .disable_control_phase = 1,
            },
            .scl_speed_hz = 100000,
        };
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(i2c_bus_, &tp_io_config, &tp_io_handle));

        const esp_lcd_touch_config_t tp_cfg = {
            .x_max = DISPLAY_WIDTH,
            .y_max = DISPLAY_HEIGHT,
            .rst_gpio_num = TP_PIN_NUM_RST,
            .int_gpio_num = TP_PIN_NUM_INT,
            .levels = {
                .reset = 0,
                .interrupt = 0,
            },
            .flags = {
                .swap_xy = 0,
                .mirror_x = 0,
                .mirror_y = 0,
            },
        };
        ESP_ERROR_CHECK(esp_lcd_touch_new_i2c_cst816s(tp_io_handle, &tp_cfg, &tp_));

        auto* brookesia = dynamic_cast<vocat::BrookesiaDisplay*>(display_);
        if (brookesia == nullptr || !brookesia->RegisterTouch(tp_)) {
            ESP_LOGE(TAG, "Failed to register CST816 touch with LVGL");
        } else {
            ESP_LOGI(TAG, "CST816 touch registered via LVGL indev");
        }
#else
        cst816s_ = new Cst816s(i2c_bus_, 0x15);

        CreatePsramTaskPinned(touch_event_task, "touch_task", 8 * 1024, cst816s_, 5, &touch_task_handle_, 1);

        const gpio_config_t int_gpio_config = {
            .pin_bit_mask = (1ULL << TP_PIN_NUM_INT),
            .mode = GPIO_MODE_INPUT,
            .intr_type = GPIO_INTR_ANYEDGE
        };
        gpio_config(&int_gpio_config);
        gpio_install_isr_service(0);
        gpio_intr_enable(TP_PIN_NUM_INT);
        gpio_isr_handler_add(TP_PIN_NUM_INT, EspVocat::touch_isr_callback, cst816s_);
#endif
    }

    void InitializeQma6100p()
    {
        if (qma6100p_board_init(i2c_bus_) == ESP_OK) {
            motion_sensor_ready_ = true;
            CreatePsramTaskPinned(imu_event_task, "qma6100p_evt", 3072, this, 3,
                                    &imu_task_handle_, 1);
            ESP_LOGI(TAG, "QMA6100P motion task started");
        } else {
            ESP_LOGW(TAG, "QMA6100P init failed, shake emotion disabled");
        }
    }

    static uint32_t TouchChannelFromPadGpio(gpio_num_t gpio)
    {
        if (gpio == GPIO_NUM_NC) {
            return 0;
        }
        if (gpio >= GPIO_NUM_1 && gpio <= GPIO_NUM_14) {
            return static_cast<uint32_t>(gpio);
        }
        return 0;
    }

    static void touch_slider_event_callback(touch_slider_handle_t handle, touch_slider_event_t event, int32_t data, void* cb_arg)
    {
        (void)handle;
        auto* self = static_cast<EspVocat*>(cb_arg);
        if (self == nullptr) {
            return;
        }
        Display* disp = Board::GetInstance().GetDisplay();
        if (disp != nullptr && disp->TryDismissAlarmFromHeadTouch()) {
            self->ShowHappyTouchFeedback();
            return;
        }
        if (self->display_ == nullptr) {
            return;
        }
        if (event == TOUCH_SLIDER_EVENT_POSITION) {
            if (!EspVocatHeadTouchPositionEnabled()) {
                return;
            }
            if (!IsHeadTouchAllowedOnHomeChat(disp)) {
                ESP_LOGD(TAG, "Touch slider position ignored off active home chat");
                return;
            }
            self->ShowHappyTouchFeedback();
            return;
        }
        if (event != TOUCH_SLIDER_EVENT_POSITION) {
            if (auto* emote_display = vocat::GetVocatUiDisplay(disp)) {
                if (emote_display->ShouldIgnoreHeadTouchForMenuUi()) {
                    ESP_LOGD(TAG, "Touch slider wake ignored on menu UI");
                    return;
                }
            }
            if (!IsHeadTouchAllowedOnHomeChat(disp)) {
                ESP_LOGD(TAG, "Touch slider wake ignored off active home chat");
                return;
            }
            Application::GetInstance().TriggerWakeWord(Lang::Strings::TOUCH_HEAD_SLIDER);
            ESP_LOGI(TAG, "Touch slider evt=%d data=%" PRId32, static_cast<int>(event), data);
        }

        bool gesture = false;
        if (event == TOUCH_SLIDER_EVENT_LEFT_SWIPE || event == TOUCH_SLIDER_EVENT_RIGHT_SWIPE) {
            gesture = true;
        } else if (event == TOUCH_SLIDER_EVENT_RELEASE) {
            gesture = true;
        }

        if (!gesture) {
            return;
        }

        if (event == TOUCH_SLIDER_EVENT_LEFT_SWIPE) {
            // if (auto* emote_display = vocat::GetVocatUiDisplay(self->display_)) {
            //     if (emote_display->IsMusicPageVisible()) {
            //         emote_display->MusicPrevious();
            //     } else {
            //         auto* player = Board::GetInstance().GetMusic();
            //         if (player != nullptr) {
            //             emote_display->SyncMusicPlayback(player->Get_song_name(),
            //                                              player->GetTotalDuration() / 1000,
            //                                              player->MusicPlaying());
            //         }
            //         emote_display->ShowMusicPage(true);
            //         Application::GetInstance().StopListening();
            //     }
            // }
        } else if (event == TOUCH_SLIDER_EVENT_RIGHT_SWIPE) {
            // if (auto* emote_display = vocat::GetVocatUiDisplay(self->display_)) {
            //     if (emote_display->IsMusicPageVisible()) {
            //         emote_display->ShowMusicPage(false);
            //     }
            // }
        } else if (event == TOUCH_SLIDER_EVENT_RELEASE) {
            // 慢滑通常只有 RELEASE，没有 LEFT_SWIPE/RIGHT_SWIPE（速度未过 swipe_threshold）。
            // data = 抬手时 position - start_position；两通道条上“从左到右/从右到左”对应符号因走线而异，
            // 非音乐页任一侧明显位移都打开音乐页。
            // constexpr int32_t kSlideIntent = 8;
            // if (auto* emote_display = vocat::GetVocatUiDisplay(self->display_)) {
            //     if (!emote_display->IsMusicPageVisible()) {
            //         if (data <= -kSlideIntent || data >= kSlideIntent) {
            //             auto* player = Board::GetInstance().GetMusic();
            //             if (player != nullptr) {
            //                 emote_display->SyncMusicPlayback(player->Get_song_name(),
            //                                                  player->GetTotalDuration() / 1000,
            //                                                  player->MusicPlaying());
            //             }
            //             emote_display->ShowMusicPage(true);
            //             Application::GetInstance().StopListening();
            //         }
            //     } else if (data > -24 && data < 24) {
            //         emote_display->MusicTogglePause();
            //     } else if (data <= -kSlideIntent) {
            //         emote_display->MusicPrevious();
            //     } else if (data >= kSlideIntent) {
            //         emote_display->ShowMusicPage(false);
            //     }
            // }
        }

        self->ShowHappyTouchFeedback();
    }

    static void touch_button_event_callback(touch_button_handle_t handle, uint32_t channel, touch_state_t state, void* cb_arg)
    {
        (void)handle;
        auto* self = static_cast<EspVocat*>(cb_arg);
        if (self == nullptr) {
            return;
        }
        if (state == TOUCH_STATE_ACTIVE) {
            Display* disp = Board::GetInstance().GetDisplay();
            if (disp != nullptr && disp->TryDismissAlarmFromHeadTouch()) {
                self->ShowHappyTouchFeedback();
                return;
            }
            if (self->display_ == nullptr) {
                return;
            }
            if (!IsHeadTouchAllowedOnHomeChat(disp)) {
                ESP_LOGD(TAG, "Touch button ignored off active home chat");
                return;
            }
            ESP_LOGI(TAG, "Touch button ACTIVE ch=%" PRIu32, channel);
            self->ShowHappyTouchFeedback();
        }
    }

    static void touch_cap_poll_task(void* arg)
    {
        auto* self = static_cast<EspVocat*>(arg);
        while (true) {
            if (self != nullptr) {
                if (self->touch_slider_handle_ != nullptr) {
                    touch_slider_sensor_handle_events(self->touch_slider_handle_);
                } else if (self->touch_button_handle_ != nullptr) {
                    touch_button_sensor_handle_events(self->touch_button_handle_);
                }
            }
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }

    static void head_touch_gpio_task(void* arg)
    {
        auto* self = static_cast<EspVocat*>(arg);
        constexpr int kPollMs = 20;
        constexpr int kDebounceSamples = 3;
        constexpr int64_t kTriggerCooldownUs = 800000;

        int stable_level = gpio_get_level(HEAD_TOUCH_GPIO);
        int last_raw_level = stable_level;
        int same_count = 0;
        bool was_active = (stable_level == HEAD_TOUCH_ACTIVE_LEVEL);
        int64_t last_trigger_us = 0;

        while (true) {
            const int raw_level = gpio_get_level(HEAD_TOUCH_GPIO);
            if (raw_level == last_raw_level) {
                ++same_count;
            } else {
                last_raw_level = raw_level;
                same_count = 1;
            }

            if (same_count >= kDebounceSamples && raw_level != stable_level) {
                stable_level = raw_level;
                const bool active = (stable_level == HEAD_TOUCH_ACTIVE_LEVEL);
                if (self != nullptr && active && !was_active) {
                    const int64_t now = esp_timer_get_time();
                    if ((now - last_trigger_us) >= kTriggerCooldownUs) {
                        last_trigger_us = now;
                        Display* disp = Board::GetInstance().GetDisplay();
                        if (disp != nullptr && disp->TryDismissAlarmFromHeadTouch()) {
                            self->ShowHappyTouchFeedback();
                        } else if (EspVocatHeadTouchPositionEnabled()) {
                            auto* emote_display =
                                vocat::GetVocatUiDisplay(disp);
                            if (emote_display != nullptr &&
                                emote_display->ShouldIgnoreHeadTouchForMenuUi()) {
                                ESP_LOGD(TAG, "Head touch ignored on menu UI");
                            } else if (!IsHeadTouchAllowedOnHomeChat(disp)) {
                                ESP_LOGD(TAG, "Head touch ignored off active home chat");
                            } else {
                                ESP_LOGI(TAG, "Head touch GPIO%d active", (int)HEAD_TOUCH_GPIO);
                                Application::GetInstance().TriggerWakeWord(Lang::Strings::TOUCH_HEAD_USER);
                                self->ShowHappyTouchFeedback();
                            }
                        }
                    }
                }
                was_active = active;
            }

            vTaskDelay(pdMS_TO_TICKS(kPollMs));
        }
    }

    void InitializeCapacitiveTouchPads()
    {
        if (HEAD_TOUCH_GPIO == GPIO_NUM_NC) {
            ESP_LOGW(TAG, "Head touch GPIO disabled: GPIO_NUM_NC");
            return;
        }

        gpio_config_t io_conf = {};
        io_conf.pin_bit_mask = 1ULL << HEAD_TOUCH_GPIO;
        io_conf.mode = GPIO_MODE_INPUT;
        io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
        io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
        io_conf.intr_type = GPIO_INTR_DISABLE;
        esp_err_t gpio_err = gpio_config(&io_conf);
        if (gpio_err != ESP_OK) {
            ESP_LOGW(TAG, "Head touch GPIO%d config failed: %s", (int)HEAD_TOUCH_GPIO, esp_err_to_name(gpio_err));
            return;
        }

        BaseType_t task_ret = CreatePsramTaskPinned(head_touch_gpio_task, "head_touch", 3072, this, 3,
                                                      &touch_slider_task_handle_, 1);
        if (task_ret != pdPASS) {
            ESP_LOGW(TAG, "Head touch GPIO%d task create failed", (int)HEAD_TOUCH_GPIO);
            return;
        }
        ESP_LOGI(TAG, "Head touch GPIO%d ready, active_level=%d", (int)HEAD_TOUCH_GPIO, HEAD_TOUCH_ACTIVE_LEVEL);
        return;

        if (TOUCH_PAD1 == GPIO_NUM_NC) {
            ESP_LOGW(TAG, "Capacitive touch disabled: TOUCH_PAD1 NC");
            return;
        }

        const uint32_t ch1 = TouchChannelFromPadGpio(TOUCH_PAD1);
        if (ch1 == 0) {
            ESP_LOGW(TAG, "TOUCH_PAD1 GPIO %d is not a touch channel (expect GPIO1..GPIO14)", (int)TOUCH_PAD1);
            return;
        }

        if (TOUCH_PAD2 != GPIO_NUM_NC) {
            const uint32_t ch2 = TouchChannelFromPadGpio(TOUCH_PAD2);
            if (ch2 == 0) {
                ESP_LOGW(TAG, "TOUCH_PAD2 GPIO %d is not a touch channel", (int)TOUCH_PAD2);
                return;
            }

            static uint32_t slider_ch[2];
            static float slider_thr[2];
            slider_ch[0] = ch1;
            slider_ch[1] = ch2;
            slider_thr[0] = 0.004f;
            slider_thr[1] = 0.006f;

            touch_slider_config_t sld_cfg = {
                .channel_num = 2,
                .channel_list = slider_ch,
                .channel_threshold = slider_thr,
                .channel_gold_value = nullptr,
                .debounce_times = 1,
                .filter_reset_times = 5,
                .position_range = 10000,
                .calculate_window = 2,
                /* 阈值过高时只有 RELEASE(data≈0)、很难出现 LEFT/RIGHT_SWIPE，音乐页手势依赖位移与快滑事件 */
                .swipe_threshold = 12.f,
                .swipe_hysterisis = 8.f,
                .swipe_alpha = 0.85f,
                .skip_lowlevel_init = false,
            };
            esp_err_t err = touch_slider_sensor_create(&sld_cfg, &touch_slider_handle_, touch_slider_event_callback, this);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "touch_slider_sensor_create failed: %s", esp_err_to_name(err));
                touch_slider_handle_ = nullptr;
                return;
            }
            CreatePsramTaskPinned(touch_cap_poll_task, "touch_cap", 3072, this, 3, &touch_slider_task_handle_, 1);
            ESP_LOGI(TAG, "Touch slider (PCB v1.2+): PAD1 GPIO%d ch%u, PAD2 GPIO%d ch%u",
                     (int)TOUCH_PAD1, (unsigned)slider_ch[0], (int)TOUCH_PAD2, (unsigned)slider_ch[1]);
            return;
        }

        static uint32_t btn_ch[1];
        static float btn_thr[1];
        btn_ch[0] = ch1;
        btn_thr[0] = 0.004f;

        touch_button_config_t btn_cfg = {
            .channel_num = 1,
            .channel_list = btn_ch,
            .channel_threshold = btn_thr,
            .channel_gold_value = nullptr,
            .debounce_times = 2,
            .skip_lowlevel_init = false,
        };
        esp_err_t err = touch_button_sensor_create(&btn_cfg, &touch_button_handle_, touch_button_event_callback, this);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "touch_button_sensor_create failed: %s", esp_err_to_name(err));
            touch_button_handle_ = nullptr;
            return;
        }
        CreatePsramTaskPinned(touch_cap_poll_task, "touch_cap", 3072, this, 3, &touch_slider_task_handle_, 1);
        ESP_LOGI(TAG, "Touch button (PCB v1.0): TOUCH_PAD1 GPIO%d ch%u", (int)TOUCH_PAD1, (unsigned)btn_ch[0]);
    }

    void InitializeSpi()
    {
        const spi_bus_config_t bus_config = TAIJIPI_ST77916_PANEL_BUS_QSPI_CONFIG(QSPI_PIN_NUM_LCD_PCLK,
                                                                                  QSPI_PIN_NUM_LCD_DATA0,
                                                                                  QSPI_PIN_NUM_LCD_DATA1,
                                                                                  QSPI_PIN_NUM_LCD_DATA2,
                                                                                  QSPI_PIN_NUM_LCD_DATA3,
                                                                                  QSPI_LCD_H_RES * 360 * sizeof(uint16_t));
        ESP_ERROR_CHECK(spi_bus_initialize(QSPI_LCD_HOST, &bus_config, SPI_DMA_CH_AUTO));
    }

    void InitializeSt77916Display()
    {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;

        /*
         * BluFi stacks Wi-Fi + BT + heavy task load: default 40 MHz QSPI + shallow queue caused
         * spi_device_queue_trans failures (logged as lcd_panel.io.spi "spi transmit (queue) color failed")
         * when SPI master needs extra DMA staging under heap pressure — lower clock / deeper queue buys margin.
         */
        const esp_lcd_panel_io_spi_config_t io_config = {
            .cs_gpio_num        = QSPI_PIN_NUM_LCD_CS,
            .dc_gpio_num        = -1,
            .spi_mode           = 0,
            .pclk_hz            = 60 * 1000 * 1000,
            .trans_queue_depth  = 8,
            .on_color_trans_done = nullptr,
            .user_ctx           = nullptr,
            .lcd_cmd_bits       = 32,
            .lcd_param_bits     = 8,
            .flags = {
                .quad_mode = true,
            },
        };
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)QSPI_LCD_HOST, &io_config, &panel_io));
        st77916_vendor_config_t vendor_config = {
            .init_cmds = vendor_specific_init_yysj,
            .init_cmds_size = sizeof(vendor_specific_init_yysj) / sizeof(st77916_lcd_init_cmd_t),
            .flags = {
                .use_qspi_interface = 1,
            },
        };
        const esp_lcd_panel_dev_config_t panel_config = {
            .reset_gpio_num = QSPI_PIN_NUM_LCD_RST,
            .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
            .bits_per_pixel = QSPI_LCD_BIT_PER_PIXEL,
            .flags = {
                .reset_active_high = false,
            },
            .vendor_config = &vendor_config,
        };
        ESP_ERROR_CHECK(esp_lcd_new_panel_st77916(panel_io, &panel_config, &panel));

        esp_lcd_panel_reset(panel);
        esp_lcd_panel_init(panel);
        esp_lcd_panel_swap_xy(panel, DISPLAY_SWAP_XY);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);

#if CONFIG_USE_BROOKESIA_UI
        /* Construct display (clears GRAM + paints LVGL black) before enabling panel output. */
        display_ = new vocat::BrookesiaDisplay(panel, panel_io, DISPLAY_WIDTH, DISPLAY_HEIGHT);
        esp_lcd_panel_disp_on_off(panel, true);
#elif CONFIG_USE_EMOTE_MESSAGE_STYLE
        esp_lcd_panel_disp_on_off(panel, true);
        display_ = new emote::EmoteDisplay(panel, panel_io, DISPLAY_WIDTH, DISPLAY_HEIGHT);
#else
        esp_lcd_panel_disp_on_off(panel, true);
        display_ = new SpiLcdDisplay(panel_io, panel,
            DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
#endif
        backlight_ = new PwmBacklight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
#if CONFIG_USE_BROOKESIA_UI
        /* Keep backlight off until SetupUI paints the real black UI (avoids LVGL default white flash). */
#else
        backlight_->RestoreBrightness();
#endif
    }

    /** 开机联网/激活完成前：可用 BOOT 双击切换 WiFi ↔ 4G */
    static bool IsBeforeStartupComplete()
    {
        const auto state = Application::GetInstance().GetDeviceState();
        return state == kDeviceStateUnknown ||
               state == kDeviceStateStarting ||
               state == kDeviceStateWifiConfiguring;
    }

    void InitializeButtons()
    {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (IsBeforeStartupComplete()) {
                if (app.GetDeviceState() == kDeviceStateStarting) {
                    ESP_LOGI(TAG, "Boot click: enter WiFi configuration mode");
                    TryResetWifiConfigurationFromStartup();
                }
                return;
            }
            app.ToggleChatState();
        });
        boot_button_.OnDoubleClick([this]() {
            if (!IsBeforeStartupComplete()) {
                return;
            }
            ESP_LOGI(TAG, "Boot double-click: switch network (WiFi <-> 4G), then reboot");
            SwitchNetworkType();
        });
    }

#ifdef CONFIG_ESP_VIDEO_ENABLE_USB_UVC_VIDEO_DEVICE
    void InitializeCamera() {
        esp_video_init_usb_uvc_config_t usb_uvc_config = {
            .uvc = {
                .uvc_dev_num = 1,
                .task_stack = 4096,
                .task_priority = 5,
                .task_affinity = -1,
            },
            .usb = {
                .init_usb_host_lib = true,
                .task_stack = 4096,
                .task_priority = 5,
                .task_affinity = -1,
            },
        };

        esp_video_init_config_t video_config = {
            .usb_uvc = &usb_uvc_config,
        };

        camera_ = new EspVideo(video_config);
    }
#endif // CONFIG_ESP_VIDEO_ENABLE_USB_UVC_VIDEO_DEVICE
    void InitializeTFCard()
    {
        esp_err_t ret;

        esp_vfs_fat_sdmmc_mount_config_t mount_config = {
            .format_if_mount_failed = false,   // 如果挂载不成功是否需要格式化SD卡,需要FAT格式
            .max_files = 5, // 允许打开的最大文件数
            .allocation_unit_size = 16 * 1024  // 分配单元大小
        };
        
        sdmmc_card_t *card;
        const char mount_point[] = MOUNT_POINT;
        ESP_LOGI(TAG, "gpio_get_level SD card");
        ESP_LOGI(TAG, "Using SDMMC peripheral");

        sdmmc_host_t host = SDMMC_HOST_DEFAULT(); // SDMMC主机接口配置
        sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT(); // SDMMC插槽配置
        slot_config.width = 1;  // 设置为1线SD模式
        slot_config.clk = BSP_SD_CLK; 
        slot_config.cmd = BSP_SD_CMD;
        slot_config.d0 = BSP_SD_D0;
        slot_config.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP; // 打开内部上拉电阻

        ESP_LOGI(TAG, "Mounting filesystem");
        ret = esp_vfs_fat_sdmmc_mount(mount_point, &host, &slot_config, &mount_config, &card); // 挂载SD卡

        if (ret != ESP_OK) {  // 如果没有挂载成功
            if (ret == ESP_FAIL) { // 如果挂载失败
                ESP_LOGE(TAG, "Failed to mount filesystem. ");
            } else { // 如果是其它错误 打印错误名称
                ESP_LOGE(TAG, "Failed to initialize the card (%s). ", esp_err_to_name(ret));
            }
            /* SD 初始化可能动过 GPIO，确保 PG2 仍保持关机控制输出。 */
            InitializePowerOffGpio();
            return;
        }
        ESP_LOGI(TAG, "Filesystem mounted"); // 提示挂载成功
        sdmmc_card_print_info(stdout, card); // 终端打印SD卡的一些信息
        LoadMusicTracksFromSd();
        InitializePowerOffGpio();
    }

    void LoadMusicTracksFromSd()
    {
        music_tracks_.clear();
        if (TF_InitMp3Cache() != ESP_OK) {
            ESP_LOGW(TAG, "Failed to init MP3 cache from %s", MOUNT_POINT);
            return;
        }

        music_tracks_ = TF_GetMp3TrackNames();

        if (auto* emote_display = vocat::GetVocatUiDisplay(display_)) {
            emote_display->SetMusicTracks(music_tracks_);
        }
        ESP_LOGI(TAG, "Loaded %u MP3 music tracks from SD", (unsigned)music_tracks_.size());
    }


public:
    ~EspVocat() {
        // Stop tasks
        if (low_battery_timer_ != nullptr) {
            esp_timer_stop(low_battery_timer_);
            esp_timer_delete(low_battery_timer_);
            low_battery_timer_ = nullptr;
        }
        if (bq27220_ != nullptr) {
            bq27220_delete(bq27220_);
            bq27220_ = nullptr;
        }
        if (touch_task_handle_ != nullptr) {
            vTaskDelete(touch_task_handle_);
        }
        if (imu_task_handle_ != nullptr) {
            vTaskDelete(imu_task_handle_);
        }
        if (touch_slider_task_handle_ != nullptr) {
            vTaskDelete(touch_slider_task_handle_);
            touch_slider_task_handle_ = nullptr;
        }
        if (power_key_task_handle_ != nullptr) {
            vTaskDelete(power_key_task_handle_);
            power_key_task_handle_ = nullptr;
        }
        if (touch_slider_handle_ != nullptr) {
            touch_slider_sensor_delete(touch_slider_handle_);
            touch_slider_handle_ = nullptr;
        }
        if (touch_button_handle_ != nullptr) {
            touch_button_sensor_delete(touch_button_handle_);
            touch_button_handle_ = nullptr;
        }
        delete audio_analysis_;
        audio_analysis_ = nullptr;
        delete base_control_;
        base_control_ = nullptr;

        // Delete objects
        delete cst816s_;
        cst816s_ = nullptr;
        delete display_;
        // Note: backlight_ (PwmBacklight) and camera_ (EspVideo) are not deleted here
        // because their base classes (Backlight, Camera) don't have virtual destructors.
        // Since EspVocat is a singleton that lives for the device lifetime, this is acceptable.

#if !CONFIG_USE_BROOKESIA_UI
        // Remove GPIO ISR handler
        gpio_isr_handler_remove(TP_PIN_NUM_INT);
#endif
        if (emotion_reset_timer_ != nullptr) {
            esp_timer_stop(emotion_reset_timer_);
            esp_timer_delete(emotion_reset_timer_);
            emotion_reset_timer_ = nullptr;
        }

        // Disable temperature sensor
        if (temp_sensor != NULL) {
            temperature_sensor_disable(temp_sensor);
            temperature_sensor_uninstall(temp_sensor);
            temp_sensor = NULL;
        }
    }

    EspVocat() : DualNetworkBoard(ML307_TX_PIN, ML307_RX_PIN, GPIO_NUM_NC, 0, ML307_EN_PIN, ML307_UART_NUM),
                 boot_button_(BOOT_BUTTON_GPIO)
    {
        const esp_timer_create_args_t emotion_timer_args = {
            .callback = &EspVocat::emotion_reset_timer_callback,
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "emotion_rst",
            .skip_unhandled_events = true,
        };
        ESP_ERROR_CHECK(esp_timer_create(&emotion_timer_args, &emotion_reset_timer_));

        /* PSRAM-stack tasks must not touch NVS; warm caches on internal stack first. */
        EspVocatSettingsWarmup();
        CheckHeapIntegrity("settings warmup");

        InitializePowerKey();
        CheckHeapIntegrity("power key");
        InitializeButtons();
        CheckHeapIntegrity("buttons");
        InitializeI2c();
        CheckHeapIntegrity("I2C and temperature sensor");
        InitializeBq27220();
        CheckHeapIntegrity("BQ27220");
        InitializeSpi();
        CheckHeapIntegrity("LCD SPI bus");
        InitializeSt77916Display();
        CheckHeapIntegrity("ST77916 and LVGL display");
        StartupBatteryGate();
        CheckHeapIntegrity("startup battery gate");

        GetAudioCodec()->Start();
        CheckHeapIntegrity("audio codec start");
        InitializeCst816sTouchPad();
        CheckHeapIntegrity("CST816 touch");
        InitializeQma6100p();
        CheckHeapIntegrity("QMA6100P and motion task");
        StartLowBatteryMonitor();
        CheckHeapIntegrity("low battery monitor");
        /* Assets mmap freezes cache; must run on internal stack before PSRAM boot task. */
        (void)Assets::GetInstance();
        CheckHeapIntegrity("assets mmap/checksum");
        CreatePsramTask(boot_power_overlay_task, "boot_power_msg", 8192, this, 3, nullptr);
        CheckHeapIntegrity("boot overlay task");
        InitializeTFCard();
        CheckHeapIntegrity("SDMMC mount attempt");
        InitializeCapacitiveTouchPads();
        CheckHeapIntegrity("head touch task");
#ifdef CONFIG_ESP_VIDEO_ENABLE_USB_UVC_VIDEO_DEVICE
        InitializeCamera();
        CheckHeapIntegrity("camera");
#endif // CONFIG_ESP_VIDEO_ENABLE_USB_UVC_VIDEO_DEVICE

        CheckHeapIntegrity("before BaseControl allocation");
        base_control_ = new BaseControl(
            [this](AudioAnalysisMode mode) { SetAudioAnalysisMode(mode); },
            [this]() { return GetAudioAnalysisMode(); },
            [this]() { return GetDisplay(); });
        CheckHeapIntegrity("BaseControl allocation");
        base_control_->Initialize(1);
        CheckHeapIntegrity("BaseControl initialization");

        audio_analysis_ = new AudioAnalysis();
        CheckHeapIntegrity("AudioAnalysis allocation");
        audio_analysis_->Initialize();
        CheckHeapIntegrity("AudioAnalysis initialization");

        VocatBaseTools::Initialize(this);
        CheckHeapIntegrity("VocatBaseTools initialization");
    }

    virtual AudioCodec* GetAudioCodec() override
    {
        static BoxAudioCodec audio_codec(
            i2c_bus_,
            AUDIO_INPUT_SAMPLE_RATE,
            AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK,
            AUDIO_I2S_GPIO_BCLK,
            AUDIO_I2S_GPIO_WS,
            AUDIO_I2S_GPIO_DOUT,
            AUDIO_I2S_GPIO_DIN,
            AUDIO_CODEC_PA_PIN,
            AUDIO_CODEC_ES8311_ADDR,
            AUDIO_CODEC_ES7210_ADDR,
            AUDIO_INPUT_REFERENCE);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override
    {
        return display_;
    }

    Cst816s* GetTouchpad()
    {
        return cst816s_;
    }

    virtual Backlight* GetBacklight() override
    {
        return backlight_;
    }

    virtual Led* GetLed() override
    {
        static SpeakingIndicatorLed led(SPEAKING_LED_GPIO, SPEAKING_LED_ACTIVE_LEVEL);
        return &led;
    }

    void SetAfeDataProcessCallback(std::function<void(const int16_t* audio_data, size_t total_bytes)> callback) override
    {
        if (audio_analysis_ != nullptr) {
            if (!callback) {
                audio_analysis_->ClearCallbacks();
                return;
            }
            audio_analysis_->SetAfeDataProcessCallback();
        }
    }

    void SetVadStateChangeCallback(std::function<void(bool speaking)> callback) override
    {
        if (audio_analysis_ != nullptr) {
            if (!callback) {
                audio_analysis_->ClearCallbacks();
                return;
            }
            audio_analysis_->SetVadStateChangeCallback();
        }
    }

    void SetAudioDataProcessedCallback(std::function<void(const int16_t* audio_data, size_t bytes_per_channel, size_t channels)> callback) override
    {
        if (audio_analysis_ != nullptr) {
            if (!callback) {
                audio_analysis_->ClearCallbacks();
                return;
            }
            audio_analysis_->SetAudioDataProcessedCallback();
        }
    }

    void SetAudioAnalysisMode(AudioAnalysisMode mode) override
    {
        if (audio_analysis_ != nullptr) {
            audio_analysis_->SetMode(mode);
        }
    }

    AudioAnalysisMode GetAudioAnalysisMode() const override
    {
        if (audio_analysis_ != nullptr) {
            return audio_analysis_->GetMode();
        }
        return AudioAnalysisMode::DISABLED;
    }

    void ReleaseDoaForBlufiProvisioning() override
    {
        if (audio_analysis_ != nullptr) {
            audio_analysis_->ReleaseResources();
        }
    }

    BaseControl* GetBaseControl() override
    {
        return base_control_;
    }

    void OnEnterIdleFromConversation() override
    {
        ESP_LOGI(TAG, "Transitioning to idle, setting base angle to 90 degrees");
        echo_base_control_set_angle(90);
    }

    void RequestPowerOff(const char* message = nullptr) override
    {
        PowerOff(message);
    }

    bool IsPowerOffInProgress() const override
    {
        return power_off_in_progress_.load();
    }

    bool GetBatteryLevel(int& level, bool& charging, bool& discharging) override
    {
        BatterySnapshot battery;
        if (!ReadBatterySnapshot(battery)) {
            return false;
        }

        level = battery.level;
        charging = battery.charging;
        discharging = battery.discharging;
        return true;
    }

    virtual Camera* GetCamera() override {
        return camera_;
    }

    std::string GetDeviceStatusJson() override
    {
        std::string json = DualNetworkBoard::GetDeviceStatusJson();
        cJSON* root = cJSON_Parse(json.c_str());
        if (root == nullptr) {
            return json;
        }

        auto* vocat = cJSON_CreateObject();
        cJSON_AddBoolToObject(vocat, "head_touch_enabled", EspVocatHeadTouchEnabled());
        cJSON_AddBoolToObject(vocat, "gyro_shake_enabled", EspVocatGyroEnabled());
        cJSON_AddBoolToObject(vocat, "doa_enabled", EspVocatDoaEnabled());
        cJSON_AddItemToObject(root, "esp_vocat", vocat);

        char* rendered = cJSON_PrintUnformatted(root);
        std::string result = rendered ? rendered : json;
        if (rendered != nullptr) {
            cJSON_free(rendered);
        }
        cJSON_Delete(root);
        return result;
    }
};

DECLARE_BOARD(EspVocat);
