#include "vocat_base_tools.h"
#include "vocat_emote_mcp_tools.h"
#include "echo_base_control.h"
#include "audio_analysis.h"
#include "base_control.h"
#include "boards/esp-vocat/esp_vocat_settings.h"
#include "mcp_server.h"
#include "board.h"
#include "assets/lang_config.h"
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#define TAG "VocatBaseTools"

void VocatBaseTools::Initialize(Board* board)
{
    VocatEmoteMcpTools::Initialize();

    auto &mcp_server = McpServer::GetInstance();

    mcp_server.AddTool("self.echo_base.set_action", "Echo base action control. Available actions:\n"
                       "shark_head: shake head\n"
                       "shark_head_decay: slow head shake\n"
                       "look_around: look around\n"
                       "cat_nuzzle: nuzzle gesture\n"
                       "calibrate: calibrate the base\n"
                       "turn_right: turn right\n"
                       "turn_left: turn left\n"
                       "cat_go_home: return to center\n",
    PropertyList({
        Property("action", kPropertyTypeString),
    }), [board](const PropertyList & properties) -> ReturnValue {
        const std::string &action = properties["action"].value<std::string>();
        int action_value = -1;

        ESP_LOGI(TAG, "Do Action: %s", action.c_str());
        if (action == "shark_head") {
            action_value = ECHO_BASE_CMD_SET_ACTION_SHARK_HEAD;
        } else if (action == "shark_head_decay") {
            action_value = ECHO_BASE_CMD_SET_ACTION_SHARK_HEAD_DECAY;
        } else if (action == "look_around") {
            action_value = ECHO_BASE_CMD_SET_ACTION_LOOK_AROUND;
        } else if (action == "cat_nuzzle") {
            action_value = ECHO_BASE_CMD_SET_ACTION_CAT_NUZZLE;
        } else if (action == "turn_right") {
            action_value = ECHO_BASE_CMD_SET_ACTION_CAT_TO_RIGHT;
        } else if (action == "turn_left") {
            action_value = ECHO_BASE_CMD_SET_ACTION_CAT_TO_LEFT;
        } else if (action == "cat_go_home") {
            action_value = ECHO_BASE_CMD_SET_ACTION_CAT_GO_HOME;
        } else if (action == "calibrate") {
            echo_base_control_set_calibrate();
            BaseControl* base_control = board->GetBaseControl();
            if (base_control != nullptr) {
                bool completed = base_control->WaitForCalibrationComplete(30000);
                if (!completed) {
                    ESP_LOGW(TAG, "self.echo_base.set_action return false: calibration wait timeout (action=%s)",
                             action.c_str());
                    return false;
                }
            }
        } else {
            ESP_LOGW(TAG, "self.echo_base.set_action return false: unsupported action=%s", action.c_str());
            return false;
        }

        if (action_value != -1) {
            esp_err_t ret = echo_base_control_set_action(action_value);
            if (ret != ESP_OK) {
                ESP_LOGE(TAG, "self.echo_base.set_action return false: failed to set action=%s value=%d ret=%d",
                         action.c_str(), action_value, ret);
                return false;
            }
        }
        return true;
    });

    mcp_server.AddTool("self.echo_base.set_audio_mode", "Set Echo base DOA audio follow mode (NOT head touch). Available modes:\n"
                       "doa_follow: follow the detected sound direction\n"
                       "disabled: disable base sound-direction following",
    PropertyList({
        Property("mode", kPropertyTypeString),
    }), [board](const PropertyList & properties) -> ReturnValue {
        const std::string &mode = properties["mode"].value<std::string>();
        AudioAnalysisMode analysis_mode = AudioAnalysisMode::DISABLED;

        if (mode == "doa_follow") {
            analysis_mode = AudioAnalysisMode::DOA_FOLLOW;
        } else if (mode == "disabled") {
            analysis_mode = AudioAnalysisMode::DISABLED;
        } else {
            ESP_LOGE(TAG, "Unknown audio analysis mode: %s", mode.c_str());
            return false;
        }

        board->SetAudioAnalysisMode(analysis_mode);
        ESP_LOGI(TAG, "Audio analysis mode set to: %s", mode.c_str());
        return true;
    });

    mcp_server.AddTool("self.head_touch.set_enabled",
        "Enable or disable head touch interaction on the device crown. "
        "When disabled, touching the head will not trigger pet chat messages like head-pat phrases. "
        "This is persisted in device NVS. "
        "Do NOT use self.echo_base.set_audio_mode for head touch.",
        PropertyList({
            Property("enabled", kPropertyTypeBoolean),
        }), [](const PropertyList& properties) -> ReturnValue {
            const bool enabled = properties["enabled"].value<bool>();
            EspVocatSetHeadTouchEnabled(enabled);
            ESP_LOGI(TAG, "Head touch %s", enabled ? "enabled" : "disabled");
            return true;
        });

    mcp_server.AddTool("self.gyro_shake.set_enabled",
        "Enable or disable shake detection (gyro) for emotion feedback. Persisted in device NVS.",
        PropertyList({
            Property("enabled", kPropertyTypeBoolean),
        }), [](const PropertyList& properties) -> ReturnValue {
            const bool enabled = properties["enabled"].value<bool>();
            EspVocatSetGyroEnabled(enabled);
            ESP_LOGI(TAG, "Gyro shake emotion %s", enabled ? "enabled" : "disabled");
            return true;
        });

    /*
     * Strict power-off tool: only when user explicitly asks to shut down.
     * Device also intercepts STT「关机」locally. Never call during greetings/chat.
     */
    mcp_server.AddTool(
        "self.device.power_off",
        "Power off this device ONLY when the user explicitly requests shutdown "
        "(e.g. 关机 / 关掉机器 / 关闭设备 / power off). "
        "Do NOT call for greetings, wake words, small talk, or when the user did not ask to shut down. "
        "Requires confirm=true. Shows shutdown UI then cuts power. Do not use self.reboot.",
        PropertyList({
            Property("confirm", kPropertyTypeBoolean),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            const bool confirm = properties["confirm"].value<bool>();
            if (!confirm) {
                ESP_LOGW(TAG, "Reject self.device.power_off: confirm!=true");
                return false;
            }
            ESP_LOGW(TAG, "MCP tools/call self.device.power_off confirm=true");
            BaseType_t ok = xTaskCreate(
                [](void*) {
                    vTaskDelay(pdMS_TO_TICKS(800));
                    Board::GetInstance().RequestPowerOff(Lang::Strings::DEVICE_SHUTDOWN);
                    vTaskDelete(nullptr);
                },
                "mcp_power_off", 4096, nullptr, 5, nullptr);
            if (ok != pdPASS) {
                ESP_LOGE(TAG, "Failed to create mcp_power_off task");
                return false;
            }
            return true;
        });
}
