#include "audio_analysis.h"

#include "application.h"
#include "board.h"
#include "boards/esp-vocat/esp_vocat_settings.h"
#include "display/vocat_ui_display.h"
#include "echo_base_control.h"

#include <esp_log.h>
#include <esp_timer.h>

#include <limits>

#define TAG "AudioAnalysis"

namespace {

bool IsEchoBaseOnline()
{
    BaseControl* base = Board::GetInstance().GetBaseControl();
    return base != nullptr && base->IsOnline();
}

bool IsDoaRuntimeAllowed()
{
    return IsEchoBaseOnline() &&
           Application::GetInstance().GetDeviceState() == kDeviceStateListening;
}

}  // namespace

AudioAnalysis::AudioAnalysis() = default;

AudioAnalysis::~AudioAnalysis()
{
    ReleaseResources();
}

bool AudioAnalysis::InitializeLocked()
{
    if (doa_app_handle_ != nullptr) {
        return true;
    }

    audio_doa_app_config_t doa_app_cfg = {
        .output_interval_ms = 200,
        .audio_doa_result_callback = DoaTrackerResultCallback,
        .audio_doa_result_callback_ctx = this,
    };
    esp_err_t ret = audio_doa_app_create(&doa_app_handle_, &doa_app_cfg);
    if (ret != ESP_OK || doa_app_handle_ == nullptr) {
        doa_app_handle_ = nullptr;
        ESP_LOGE(TAG, "Failed to create audio DOA app: %s", esp_err_to_name(ret));
        return false;
    }

    // audio_doa_app_create() starts its task. Keep a prepared instance parked
    // until the application actually enters Listening.
    audio_doa_app_set_vad_detect(doa_app_handle_, false);
    audio_doa_app_stop(doa_app_handle_);
    ESP_LOGI(TAG, "Audio DOA app prepared and stopped");
    return true;
}

bool AudioAnalysis::Initialize()
{
    std::lock_guard<std::mutex> lock(mutex_);
    return InitializeLocked();
}

void AudioAnalysis::ReleaseResources()
{
    SetMode(AudioAnalysisMode::DISABLED);
    ClearCallbacks();

    audio_doa_app_handle_t handle = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        handle = doa_app_handle_;
        doa_app_handle_ = nullptr;
        ResetTrackingLocked();
    }

    if (handle != nullptr) {
        esp_err_t ret = audio_doa_app_destroy(handle);
        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "Audio DOA app released");
        } else {
            ESP_LOGE(TAG, "Failed to release audio DOA app: %s", esp_err_to_name(ret));
        }
    }
}

void AudioAnalysis::DoaTrackerResultCallback(float angle, void* ctx)
{
    auto* self = static_cast<AudioAnalysis*>(ctx);
    if (self != nullptr) {
        self->OnDoaTrackerResult(angle);
    }
}

void AudioAnalysis::OnDoaTrackerResult(float angle)
{
    if (!IsDoaRuntimeAllowed()) {
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (mode_ != AudioAnalysisMode::DOA_FOLLOW || doa_app_handle_ == nullptr) {
        return;
    }

    angle_sum_ += angle;
    ++angle_count_;
    ESP_LOGD(TAG, "Estimated direction: %.2f (count=%d, avg=%.2f)",
             angle, angle_count_, angle_sum_ / angle_count_);
}

void AudioAnalysis::SetAfeDataProcessCallback()
{
    auto& app = Application::GetInstance();
    app.GetAudioService().SetAfeDataProcessedCallback(
        [this](const int16_t* audio_data, size_t total_bytes) {
            OnAfeDataProcessed(audio_data, total_bytes);
        });
}

void AudioAnalysis::SetVadStateChangeCallback()
{
    auto& app = Application::GetInstance();
    app.GetAudioService().SetVadStateChangeCallback([this](bool speaking) {
        OnVadStateChange(speaking);
    });
}

void AudioAnalysis::SetAudioDataProcessedCallback()
{
    auto& app = Application::GetInstance();
    app.GetAudioService().SetAudioDataProcessedCallback(
        [this](const int16_t* audio_data, size_t bytes_per_channel, size_t channels) {
            OnAudioDataProcessed(audio_data, bytes_per_channel, channels);
        });
}

void AudioAnalysis::ClearCallbacks()
{
    auto& audio_service = Application::GetInstance().GetAudioService();
    audio_service.SetAfeDataProcessedCallback({});
    audio_service.SetVadStateChangeCallback({});
    audio_service.SetAudioDataProcessedCallback({});

    std::lock_guard<std::mutex> lock(mutex_);
    is_speaking_ = false;
    has_pending_angle_ = false;
}

void AudioAnalysis::OnAfeDataProcessed(const int16_t* audio_data, size_t total_bytes)
{
    (void)audio_data;
    (void)total_bytes;
}

void AudioAnalysis::OnVadStateChange(bool speaking)
{
    if (!IsDoaRuntimeAllowed()) {
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (mode_ != AudioAnalysisMode::DOA_FOLLOW || doa_app_handle_ == nullptr) {
        is_speaking_ = false;
        return;
    }

    if (speaking) {
        if (!is_speaking_) {
            is_speaking_ = true;
            angle_sum_ = 0.0f;
            angle_count_ = 0;
            has_pending_angle_ = false;
            speaking_start_time_ = esp_timer_get_time();
        }
        return;
    }

    if (!is_speaking_) {
        return;
    }

    is_speaking_ = false;
    const int duration_ms = static_cast<int>((esp_timer_get_time() - speaking_start_time_) / 1000);
    if (!has_sent_angle_ && duration_ms > 300 && angle_count_ >= 1) {
        pending_angle_ = angle_sum_ / angle_count_;
        has_pending_angle_ = true;
        ESP_LOGI(TAG, "User finished speaking (duration=%dms, count=%d), stored direction: %.2f",
                 duration_ms, angle_count_, pending_angle_);
    } else {
        ESP_LOGI(TAG, "User finished speaking but ignored (duration=%dms, count=%d)",
                 duration_ms, angle_count_);
    }
}

void AudioAnalysis::ResetTrackingLocked()
{
    has_sent_angle_ = false;
    is_speaking_ = false;
    angle_sum_ = 0.0f;
    angle_count_ = 0;
    speaking_start_time_ = 0;
    pending_angle_ = 0.0f;
    has_pending_angle_ = false;
}

bool AudioAnalysis::TakeFinalAngleLocked(float& angle)
{
    if (has_sent_angle_) {
        return false;
    }

    if (has_pending_angle_) {
        angle = pending_angle_;
    } else if (angle_count_ >= 1) {
        angle = angle_sum_ / angle_count_;
    } else {
        return false;
    }

    has_sent_angle_ = true;
    return true;
}

void AudioAnalysis::SetMode(AudioAnalysisMode requested_mode)
{
    AudioAnalysisMode mode = requested_mode;
    if (mode == AudioAnalysisMode::DOA_FOLLOW && !IsDoaRuntimeAllowed()) {
        ESP_LOGW(TAG, "Reject DOA start: base_online=%d state=%s",
                 IsEchoBaseOnline() ? 1 : 0,
                 DeviceStateMachine::GetStateName(Application::GetInstance().GetDeviceState()));
        mode = AudioAnalysisMode::DISABLED;
    }

    float final_angle = 0.0f;
    bool should_send_angle = false;
    bool mode_changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (mode == AudioAnalysisMode::DOA_FOLLOW) {
            if (mode_ == AudioAnalysisMode::DOA_FOLLOW && doa_app_handle_ != nullptr) {
                return;
            }
            if (!InitializeLocked()) {
                mode_ = AudioAnalysisMode::DISABLED;
                return;
            }

            ResetTrackingLocked();
            esp_err_t ret = audio_doa_app_start(doa_app_handle_);
            if (ret == ESP_OK) {
                ret = audio_doa_app_set_vad_detect(doa_app_handle_, true);
            }
            if (ret != ESP_OK) {
                audio_doa_app_set_vad_detect(doa_app_handle_, false);
                audio_doa_app_stop(doa_app_handle_);
                mode_ = AudioAnalysisMode::DISABLED;
                ESP_LOGE(TAG, "Failed to start audio DOA app: %s", esp_err_to_name(ret));
                return;
            }
            mode_ = AudioAnalysisMode::DOA_FOLLOW;
            mode_changed = true;
        } else {
            if (mode_ == AudioAnalysisMode::DOA_FOLLOW) {
                should_send_angle = TakeFinalAngleLocked(final_angle);
                mode_changed = true;
            }
            if (doa_app_handle_ != nullptr) {
                // DISABLED is a hard processing gate, not just a logical flag.
                audio_doa_app_set_vad_detect(doa_app_handle_, false);
                audio_doa_app_stop(doa_app_handle_);
            }
            mode_ = AudioAnalysisMode::DISABLED;
            is_speaking_ = false;
            has_pending_angle_ = false;
        }
    }

    if (should_send_angle) {
        if (EspVocatDoaEnabled() && IsEchoBaseOnline()) {
            ESP_LOGI(TAG, "Listening finished, sending direction: %.2f", final_angle);
            esp_err_t ret = echo_base_control_set_angle(final_angle);
            if (ret != ESP_OK) {
                ESP_LOGW(TAG, "Failed to send DOA direction: %s", esp_err_to_name(ret));
            }
        } else {
            ESP_LOGI(TAG, "Discard direction %.2f because DOA preference or base is unavailable",
                     final_angle);
        }
    }

    if (mode_changed) {
        ESP_LOGI(TAG, "Audio analysis mode: %s",
                 mode == AudioAnalysisMode::DOA_FOLLOW ? "DOA_FOLLOW" : "DISABLED");
    }

    Display* display = Board::GetInstance().GetDisplay();
    if (auto* emote_display = vocat::GetVocatUiDisplay(display); emote_display != nullptr) {
        emote_display->StopAnimDialog();
    }
}

AudioAnalysisMode AudioAnalysis::GetMode() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return mode_;
}

void AudioAnalysis::OnAudioDataProcessed(const int16_t* audio_data,
                                         size_t bytes_per_channel,
                                         size_t channels)
{
    if (audio_data == nullptr || channels < 2 || !IsDoaRuntimeAllowed()) {
        return;
    }
    if (bytes_per_channel > static_cast<size_t>(std::numeric_limits<int>::max()) / channels) {
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (mode_ != AudioAnalysisMode::DOA_FOLLOW || doa_app_handle_ == nullptr) {
        return;
    }

    const size_t total_bytes = bytes_per_channel * channels;
    esp_err_t ret = audio_doa_app_data_write(
        doa_app_handle_, reinterpret_cast<uint8_t*>(const_cast<int16_t*>(audio_data)),
        static_cast<int>(total_bytes));
    if (ret != ESP_OK) {
        ESP_LOGD(TAG, "DOA input dropped: %s", esp_err_to_name(ret));
    }
}
