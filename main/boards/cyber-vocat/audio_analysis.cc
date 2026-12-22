#include "audio_analysis.h"
#include "audio_doa_app.h"
#include "application.h"
#include "board.h"
#include "display/vocat_ui_display.h"
#include "device_state.h"
#include "echo_base_control.h"
#include <esp_timer.h>
#include <esp_log.h>
#include <cstring>

#define TAG "AudioAnalysis"

AudioAnalysis::AudioAnalysis() : doa_app_handle_(nullptr)
{
}

AudioAnalysis::~AudioAnalysis()
{
    ReleaseResources();
}

void AudioAnalysis::Initialize()
{
    if (doa_app_handle_ != nullptr) {
        return;
    }
    audio_doa_app_config_t doa_app_cfg = {
        .output_interval_ms = 200,
        .audio_doa_result_callback = DoaTrackerResultCallback,
        .audio_doa_result_callback_ctx = this,
    };
    esp_err_t ret = audio_doa_app_create(&doa_app_handle_, &doa_app_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create audio DOA app");
    } else {
        ESP_LOGI(TAG, "Audio DOA app created successfully");
    }
}

void AudioAnalysis::ReleaseResources()
{
    ClearCallbacks();
    if (doa_app_handle_ != nullptr) {
        audio_doa_app_destroy(doa_app_handle_);
        doa_app_handle_ = nullptr;
        ESP_LOGI(TAG, "Audio DOA app released");
    }
    mode_ = AudioAnalysisMode::DISABLED;
}

void AudioAnalysis::DoaTrackerResultCallback(float angle, void *ctx)
{
    AudioAnalysis* self = static_cast<AudioAnalysis*>(ctx);
    if (self == nullptr) {
        return;
    }

    if (self->is_speaking_ || self->mode_ == AudioAnalysisMode::DOA_FOLLOW) {
        self->angle_sum_ += angle;
        self->angle_count_++;
        self->last_detected_angle_ = angle;
        ESP_LOGD(TAG, "Estimated direction: %.2f (count=%d, avg=%.2f)",
                 angle, self->angle_count_, self->angle_sum_ / self->angle_count_);
    } else {
        ESP_LOGD(TAG, "Estimated direction: %.2f (ignored, not speaking)", angle);
    }
}

void AudioAnalysis::SetAfeDataProcessCallback()
{
    auto &app = Application::GetInstance();
    app.GetAudioService().SetAfeDataProcessedCallback([this](const int16_t* audio_data, size_t total_bytes) {
        OnAfeDataProcessed(audio_data, total_bytes);
    });
}

void AudioAnalysis::SetVadStateChangeCallback()
{
    auto &app = Application::GetInstance();
    app.GetAudioService().SetVadStateChangeCallback([this](bool speaking) {
        OnVadStateChange(speaking);
    });
}

void AudioAnalysis::SetAudioDataProcessedCallback()
{
    auto &app = Application::GetInstance();
    app.GetAudioService().SetAudioDataProcessedCallback([this](const int16_t* audio_data, size_t bytes_per_channel, size_t channels) {
        OnAudioDataProcessed(audio_data, bytes_per_channel, channels);
    });
}

void AudioAnalysis::ClearCallbacks()
{
    auto &app = Application::GetInstance();
    app.GetAudioService().SetAfeDataProcessedCallback({});
    app.GetAudioService().SetVadStateChangeCallback({});
    app.GetAudioService().SetAudioDataProcessedCallback({});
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
    if (mode_ != AudioAnalysisMode::DOA_FOLLOW) {
        is_speaking_ = false;
        return;
    }

    if (speaking) {
        int64_t now = esp_timer_get_time();
        ESP_LOGD(TAG, "active");

        if (!is_speaking_) {
            is_speaking_ = true;
            has_valid_angle_ = false;
            angle_sum_ = 0.0f;
            angle_count_ = 0;
            speaking_start_time_ = now;
        }

        audio_doa_app_set_vad_detect(doa_app_handle_, true);
    } else {
        if (!is_speaking_) {
            return;
        }

        ESP_LOGD(TAG, "silence");
        is_speaking_ = false;
        if (mode_ != AudioAnalysisMode::DOA_FOLLOW) {
            audio_doa_app_set_vad_detect(doa_app_handle_, false);
        }

        int64_t duration_us = esp_timer_get_time() - speaking_start_time_;
        int duration_ms = duration_us / 1000;

        auto &app = Application::GetInstance();
        if (app.GetDeviceState() == kDeviceStateListening) {
            if (!has_sent_angle_) {
                if (duration_ms > 300 && angle_count_ >= 1) {
                    float avg_angle = angle_sum_ / angle_count_;
                    pending_angle_ = avg_angle;
                    has_pending_angle_ = true;
                    ESP_LOGI(TAG, "User finished speaking (duration=%dms, count=%d), stored direction: %.2f",
                             duration_ms, angle_count_, avg_angle);
                } else {
                    ESP_LOGI(TAG, "User finished speaking but ignored (duration=%dms, count=%d)",
                             duration_ms, angle_count_);
                }
            }
        }
    }
}

void AudioAnalysis::SetMode(AudioAnalysisMode mode)
{
    /* Leaving listening calls DisableVocatDoaRuntime → SetMode(DISABLED) before
     * the audio callback can observe the state change. Flush pending DOA angle
     * here (same as esp-vocat), otherwise stored direction is never sent. */
    float final_angle = 0.0f;
    bool should_send_angle = false;
    if (mode != AudioAnalysisMode::DOA_FOLLOW && mode_ == AudioAnalysisMode::DOA_FOLLOW &&
        !has_sent_angle_) {
        if (has_pending_angle_) {
            final_angle = pending_angle_;
            should_send_angle = true;
        } else if (angle_count_ >= 1) {
            final_angle = angle_sum_ / angle_count_;
            should_send_angle = true;
        }
        if (should_send_angle) {
            has_sent_angle_ = true;
        }
        has_pending_angle_ = false;
        is_speaking_ = false;
    }

    mode_ = mode;
    if (mode_ == AudioAnalysisMode::DOA_FOLLOW && doa_app_handle_ != nullptr) {
        audio_doa_app_set_vad_detect(doa_app_handle_, true);
    }

    if (should_send_angle) {
        BaseControl* base = Board::GetInstance().GetBaseControl();
        if (base != nullptr && base->IsOnline()) {
            ESP_LOGI(TAG, "Listening finished, sending direction: %.2f", final_angle);
            esp_err_t ret = echo_base_control_set_angle(final_angle);
            if (ret != ESP_OK) {
                ESP_LOGW(TAG, "Failed to send DOA direction: %s", esp_err_to_name(ret));
            }
        } else {
            ESP_LOGI(TAG, "Discard direction %.2f because base is offline", final_angle);
        }
    }

    Display* display = Board::GetInstance().GetDisplay();
    if (display != nullptr) {
        vocat::VocatUiDisplay* emote_display = vocat::GetVocatUiDisplay(display);
        if (emote_display != nullptr) {
            emote_display->StopAnimDialog();
        }
    }
}

void AudioAnalysis::OnAudioDataProcessed(const int16_t* audio_data, size_t bytes_per_channel, size_t channels)
{
    if (mode_ != AudioAnalysisMode::DOA_FOLLOW) {
        last_device_state_ = Application::GetInstance().GetDeviceState();
        return;
    }

    auto &app = Application::GetInstance();
    DeviceState current_state = app.GetDeviceState();

    if (current_state == kDeviceStateListening && last_device_state_ != kDeviceStateListening) {
        has_sent_angle_ = false;
        has_valid_angle_ = false;
        has_pending_angle_ = false;
        last_detected_angle_ = 0.0f;
        angle_sum_ = 0.0f;
        angle_count_ = 0;
        listening_start_time_ = esp_timer_get_time();
        if (mode_ == AudioAnalysisMode::DOA_FOLLOW && doa_app_handle_ != nullptr) {
            audio_doa_app_set_vad_detect(doa_app_handle_, true);
        }
        ESP_LOGI(TAG, "Entering Listening state, resetting DOA angle sent flag");
    } else if (last_device_state_ == kDeviceStateListening && current_state != kDeviceStateListening) {
        if (!has_sent_angle_) {
            if (has_pending_angle_) {
                ESP_LOGI(TAG, "Exiting Listening state, sending stored direction: %.2f", pending_angle_);
                echo_base_control_set_angle(pending_angle_);
                has_sent_angle_ = true;
            } else if (is_speaking_ && angle_count_ >= 1) {
                float avg_angle = angle_sum_ / angle_count_;
                ESP_LOGI(TAG, "Exiting Listening state (while speaking), sending direction: %.2f", avg_angle);
                echo_base_control_set_angle(avg_angle);
                has_sent_angle_ = true;
            } else if (angle_count_ >= 1) {
                float avg_angle = angle_sum_ / angle_count_;
                ESP_LOGI(TAG, "Exiting Listening state (fallback), sending direction: %.2f", avg_angle);
                echo_base_control_set_angle(avg_angle);
                has_sent_angle_ = true;
            }
        }
        has_pending_angle_ = false;
        is_speaking_ = false;
    }
    last_device_state_ = current_state;

    switch (mode_) {
    case AudioAnalysisMode::DOA_FOLLOW:
        if (doa_app_handle_ != nullptr) {
            audio_doa_app_data_write(doa_app_handle_, (uint8_t *)audio_data, bytes_per_channel * channels);
        }
        break;
    case AudioAnalysisMode::DISABLED:
    default:
        break;
    }
}
