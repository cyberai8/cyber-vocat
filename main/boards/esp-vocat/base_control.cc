#include "sdkconfig.h"

#include "config.h"
#include "base_control.h"
#include "echo_base_control.h"
#include "board.h"
#include "display/display.h"
#include "display/vocat_ui_display.h"
#include "application.h"
#include "assets/lang_config.h"
#include "device_state.h"
#include "boards/esp-vocat/esp_vocat_settings.h"
#include <esp_log.h>
#include <esp_timer.h>

#define TAG "BaseControl"

#ifndef BASE_UART_NUM
#define BASE_UART_NUM UART_NUM_1
#endif

#ifndef BASE_UART_TX
#define BASE_UART_TX UART1_TX
#endif

#ifndef BASE_UART_RX
#define BASE_UART_RX UART1_RX
#endif

#ifndef BASE_UART_SOFTWARE
#define BASE_UART_SOFTWARE 0
#endif

BaseControl::BaseControl(SetModeFn set_mode, GetModeFn get_mode, GetDisplayFn get_display)
    : set_mode_(std::move(set_mode))
    , get_mode_(std::move(get_mode))
    , get_display_(std::move(get_display))
    , last_heartbeat_time_(0)
    , heartbeat_check_timer_(nullptr)
{
    calibrate_semaphore_ = xSemaphoreCreateBinary();
    if (calibrate_semaphore_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create calibrate semaphore");
    }
}

BaseControl::~BaseControl()
{
    if (heartbeat_check_timer_ != nullptr) {
        esp_timer_stop(heartbeat_check_timer_);
        esp_timer_delete(heartbeat_check_timer_);
    }
    if (calibrate_semaphore_ != nullptr) {
        vSemaphoreDelete(calibrate_semaphore_);
    }
}

void BaseControl::Initialize(uint8_t pcb_version)
{
    (void)pcb_version;

    ESP_LOGI(TAG, "Initialize echo base control: software=%d uart=%d tx=%d rx=%d",
             BASE_UART_SOFTWARE, BASE_UART_NUM, BASE_UART_TX, BASE_UART_RX);

    echo_base_control_config_t base_config = {
        .uart_num = BASE_UART_NUM,
        .tx_pin = BASE_UART_TX,
        .rx_pin = BASE_UART_RX,
        .baud_rate = 115200,
        .rx_buffer_size = 1024,
        .cmd_cb = CmdCallback,
        .user_ctx = this,
        .software_uart = BASE_UART_SOFTWARE,
    };

    esp_err_t ret = echo_base_control_init(&base_config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize echo base control");
        return;
    }

    const esp_timer_create_args_t heartbeat_timer_args = {
        .callback = &HeartbeatCheckTimerCallback,
        .arg = this,
        .name = "heartbeat_check"
    };
    ret = esp_timer_create(&heartbeat_timer_args, &heartbeat_check_timer_);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create heartbeat check timer");
        return;
    }

    ret = esp_timer_start_periodic(heartbeat_check_timer_, 500 * 1000);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start heartbeat check timer");
        esp_timer_delete(heartbeat_check_timer_);
        heartbeat_check_timer_ = nullptr;
        return;
    }

    last_heartbeat_time_.store(0);
}

bool BaseControl::IsOnline() const
{
    const int64_t last_heartbeat = last_heartbeat_time_.load();
    if (last_heartbeat <= 0) {
        return false;
    }
    return esp_timer_get_time() / 1000 - last_heartbeat <= HEARTBEAT_TIMEOUT_MS;
}

void BaseControl::ScheduleAudioProfileRefresh()
{
    Application::GetInstance().Schedule([]() {
        auto& app = Application::GetInstance();
        if (!app.GetAudioService().IsCapturePipelineReady()) {
            ESP_LOGW(TAG, "Defer base audio-profile refresh: pipeline not ready");
            return;
        }
        app.ApplyVocatAudioExperienceFromSettings();
    });
}

void BaseControl::MarkOffline(const char* reason)
{
    if (last_heartbeat_time_.exchange(0) == 0) {
        return;
    }

    ESP_LOGW(TAG, "Echo base disconnected (%s)", reason != nullptr ? reason : "unknown");
    ScheduleAudioProfileRefresh();
}

void BaseControl::HandleCommand(uint8_t cmd, uint8_t *data, int data_len)
{
    Display* display = get_display_ ? get_display_() : nullptr;
    if (display == nullptr) {
        return;
    }

    vocat::VocatUiDisplay* emote_display = vocat::GetVocatUiDisplay(display);

    switch (cmd) {
    case ECHO_BASE_CMD_RECV_SLIDE_SWITCH: {
        if (data_len >= 2) {
            auto &app = Application::GetInstance();
            uint16_t event = (data[0] << 8) | data[1];
            switch (event) {
            case ECHO_BASE_CMD_RECV_SWITCH_SLIDE_DOWN:
                ESP_LOGI(TAG, "Slide switch down");
                app.ToggleChatState();
                break;
            case ECHO_BASE_CMD_RECV_SWITCH_SLIDE_UP:
                ESP_LOGI(TAG, "Slide switch up");
                app.ToggleChatState();
                break;
            case ECHO_BASE_CMD_RECV_SWITCH_PLACE_FROM_UP:
            case ECHO_BASE_CMD_RECV_SWITCH_PLACE_FROM_DOWN:
                ESP_LOGI(TAG, "Base placed, event=0x%04X", event);
                display->ShowNotification(Lang::Strings::BASE_CONNECTED, 3000);
                break;
            case ECHO_BASE_CMD_RECV_SWITCH_REMOVE_FROM_UP:
            case ECHO_BASE_CMD_RECV_SWITCH_REMOVE_FROM_DOWN:
                ESP_LOGI(TAG, "Base removed, event=0x%04X", event);
                MarkOffline("slide switch");
                display->ShowNotification(Lang::Strings::BASE_REMOVED, 2500);
                break;
            case ECHO_BASE_CMD_RECV_CALIBRATE_START:
                ESP_LOGI(TAG, "Calibrate start");
                display->SetChatMessage("system", Lang::Strings::CALIBRATING_STEP1);
                break;
            case ECHO_BASE_CMD_RECV_CALIBRATE_STEP1:
                ESP_LOGI(TAG, "Calibrate step 1 Done");
                display->SetChatMessage("system", Lang::Strings::CALIBRATING_STEP2);
                break;
            case ECHO_BASE_CMD_RECV_CALIBRATE_STEP2:
                ESP_LOGI(TAG, "Calibrate step 2 Done");
                display->SetChatMessage("system", Lang::Strings::CALIBRATING_STEP3);
                if (calibrate_semaphore_ != nullptr) {
                    xSemaphoreGive(calibrate_semaphore_);
                }
                break;
            case ECHO_BASE_CMD_RECV_SWITCH_FISH_ATTACHED:
                ESP_LOGI(TAG, "Fish attached");
                if (emote_display != nullptr) {
                    emote_display->InsertAnimDialog("eat", 3500);
                }
                break;
            case ECHO_BASE_CMD_RECV_SWITCH_PAIR_DETECT:
                ESP_LOGI(TAG, "Pair detect");
                display->SetEmotion("neutral");
                echo_base_control_set_action(ECHO_BASE_CMD_SET_ACTION_LOOK_AROUND);
                break;
            default:
                ESP_LOGI(TAG, "Slide switch event: %d", event);
                break;
            }
        }
        break;
    }
    case ECHO_BASE_CMD_RECV_PERCEPTION:
        ESP_LOGI(TAG, "Perception mode response, data_len=%d", data_len);
        break;
    case ECHO_BASE_CMD_RECV_ACTION: {
        ESP_LOGI(TAG, "Action response, data_len=%d", data_len);
        if (data_len >= 2) {
            uint16_t event = (data[0] << 8) | data[1];
            if (event == ECHO_BASE_CMD_RECV_ACTION_DONE) {
                ESP_LOGI(TAG, "Action done");
            }
        }
        break;
    }
    case ECHO_BASE_CMD_RECV_HEARTBEAT: {
        if (data_len >= 2) {
            uint16_t event = (data[0] << 8) | data[1];
            if (event == ECHO_BASE_CMD_RECV_HEARTBEAT_ALIVE) {
                int64_t current_time = esp_timer_get_time() / 1000;
                const int64_t previous_heartbeat = last_heartbeat_time_.exchange(current_time);
                const int64_t heartbeat_gap = previous_heartbeat > 0 ? current_time - previous_heartbeat : 0;
                const bool was_offline = previous_heartbeat == 0 || heartbeat_gap > HEARTBEAT_TIMEOUT_MS;
                const bool looks_reinserted = previous_heartbeat > 0 &&
                                              heartbeat_gap > HEARTBEAT_REINSERT_GAP_MS;

                if (was_offline || looks_reinserted) {
                    ESP_LOGI(TAG, "Echo base connected%s", looks_reinserted ? " (reinserted)" : "");
                    ScheduleAudioProfileRefresh();
#if CONFIG_BOARD_TYPE_ESP_VOCAT
                    display->ShowNotification(Lang::Strings::BASE_CONNECTED, 3000);
#else
                    if (emote_display != nullptr) {
                        emote_display->InsertAnimDialog("insert", 3000);
                    }
#endif
                }
            }
        }
        break;
    }
    default:
        ESP_LOGI(TAG, "Unknown command: 0x%02X", cmd);
        break;
    }
}

void BaseControl::HeartbeatCheckTimerCallback(void* arg)
{
    BaseControl* self = static_cast<BaseControl*>(arg);
    if (self == nullptr) {
        return;
    }

    const int64_t last_heartbeat = self->last_heartbeat_time_.load();
    if (last_heartbeat == 0) {
        return;
    }

    int64_t current_time = esp_timer_get_time() / 1000;
    int64_t time_since_last_heartbeat = current_time - last_heartbeat;

    if (time_since_last_heartbeat > BaseControl::HEARTBEAT_TIMEOUT_MS) {
        int64_t expected_heartbeat = last_heartbeat;
        if (!self->last_heartbeat_time_.compare_exchange_strong(expected_heartbeat, 0)) {
            return;
        }
        ESP_LOGW(TAG, "Echo base disconnected (heartbeat timeout: %ld ms)",
                 static_cast<long>(time_since_last_heartbeat));
        self->ScheduleAudioProfileRefresh();
    }
}

bool BaseControl::WaitForCalibrationComplete(int timeout_ms)
{
    if (calibrate_semaphore_ == nullptr) {
        ESP_LOGE(TAG, "Calibrate semaphore not initialized");
        return false;
    }

    xSemaphoreTake(calibrate_semaphore_, 0);
    TickType_t timeout_ticks = pdMS_TO_TICKS(timeout_ms);
    BaseType_t result = xSemaphoreTake(calibrate_semaphore_, timeout_ticks);
    if (result == pdTRUE) {
        ESP_LOGI(TAG, "Calibration completed successfully");
        return true;
    }

    ESP_LOGW(TAG, "Calibration wait timeout after %d ms", timeout_ms);
    return false;
}

void BaseControl::CmdCallback(uint8_t cmd, uint8_t *data, int data_len, void *user_ctx)
{
    BaseControl* self = static_cast<BaseControl*>(user_ctx);
    if (self != nullptr) {
        self->HandleCommand(cmd, data, data_len);
    }
}
