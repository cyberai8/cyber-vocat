#include "afe_audio_processor.h"
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <freertos/task.h>
#include <iterator>

#define PROCESSOR_RUNNING 0x01
#define PROCESSOR_FETCH_IDLE 0x02

namespace {
constexpr uint32_t kFetchIdleTimeoutMs = 500;
}

#define TAG "AfeAudioProcessor"

AfeAudioProcessor::AfeAudioProcessor()
    : afe_data_(nullptr) {
    event_group_ = xEventGroupCreate();
    xEventGroupSetBits(event_group_, PROCESSOR_FETCH_IDLE);
}

void AfeAudioProcessor::Initialize(AudioCodec* codec, int frame_duration_ms, srmodel_list_t* models_list) {
    if (!Deinitialize()) {
        ESP_LOGE(TAG, "Cannot initialize AFE while the previous fetch is still active");
        return;
    }

    codec_ = codec;
    models_list_ = models_list;
    frame_duration_ms_ = frame_duration_ms;
    frame_samples_ = frame_duration_ms * 16000 / 1000;

    int ref_num = codec_->input_reference() ? 1 : 0;

    std::string input_format;
    for (int i = 0; i < codec_->input_channels() - ref_num; i++) {
        input_format.push_back('M');
    }
    for (int i = 0; i < ref_num; i++) {
        input_format.push_back('R');
    }

    srmodel_list_t *models;
    if (models_list == nullptr) {
        models = esp_srmodel_init("model");
    } else {
        models = models_list;
    }

    char* ns_model_name = esp_srmodel_filter(models, ESP_NSNET_PREFIX, NULL);
    char* vad_model_name = esp_srmodel_filter(models, ESP_VADN_PREFIX, NULL);
    
    /* LOW_COST for VoCat SRAM budget; AEC still optional via aec_init below. */
    afe_config_t* afe_config = afe_config_init(input_format.c_str(), NULL, AFE_TYPE_VC, AFE_MODE_LOW_COST);
    afe_config->aec_mode = AEC_MODE_VOIP_LOW_COST;
    afe_config->vad_mode = VAD_MODE_0;
    afe_config->vad_min_noise_ms = 100;
    if (vad_model_name != nullptr) {
        afe_config->vad_model_name = vad_model_name;
    }

    if (ns_model_name != nullptr) {
        afe_config->ns_init = true;
        afe_config->ns_model_name = ns_model_name;
        afe_config->afe_ns_mode = AFE_NS_MODE_NET;
    } else {
        afe_config->ns_init = false;
    }

    afe_config->agc_init = false;
    afe_config->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;

#ifdef CONFIG_USE_DEVICE_AEC
    afe_aec_available_ = codec_->input_reference();
#else
    afe_aec_available_ = false;
#endif
    afe_config->aec_init = afe_aec_available_;
    afe_config->vad_init = true;

    afe_iface_ = esp_afe_handle_from_config(afe_config);
    {
        std::lock_guard<std::mutex> afe_lock(afe_data_mutex_);
        afe_data_ = afe_iface_->create_from_config(afe_config);
        const bool desired_aec = aec_enabled_.load(std::memory_order_acquire);
        afe_aec_initialized_ = afe_aec_available_ && desired_aec;
        if (afe_data_ != nullptr && afe_aec_available_ && !desired_aec) {
            afe_iface_->disable_aec(afe_data_);
        }
        afe_initialized_.store(afe_data_ != nullptr, std::memory_order_release);
        deinitialize_pending_.store(false, std::memory_order_release);
        afe_control_dirty_.store(false, std::memory_order_release);
    }

    if (!afe_initialized_.load(std::memory_order_acquire)) {
        ESP_LOGE(TAG, "Failed to create AFE instance");
        return;
    }

    if (!task_created_) {
        /* Priority must be >= audio_input (8) so fetch keeps up with feed. */
        if (xTaskCreatePinnedToCoreWithCaps([](void* arg) {
            auto this_ = (AfeAudioProcessor*)arg;
            this_->AudioProcessorTask();
            vTaskDelete(NULL);
        }, "audio_communication", 4096, this, 9, NULL, 1,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            ESP_LOGE(TAG, "Failed to create audio_communication (SPIRAM stack required)");
            std::lock_guard<std::mutex> afe_lock(afe_data_mutex_);
            DestroyAfeDataLocked();
            return;
        }
        task_created_ = true;
    }
}

AfeAudioProcessor::~AfeAudioProcessor() {
    if (!Deinitialize()) {
        ESP_LOGE(TAG, "AFE fetch still active during destruction; keeping event group alive");
        return;
    }
    vEventGroupDelete(event_group_);
}

size_t AfeAudioProcessor::GetFeedSize() {
    std::lock_guard<std::mutex> afe_lock(afe_data_mutex_);
    if (afe_data_ == nullptr) {
        return 0;
    }
    return afe_iface_->get_feed_chunksize(afe_data_);
}

void AfeAudioProcessor::Feed(std::vector<int16_t>&& data) {
    /* Keep feed under lock so Deinitialize cannot destroy mid-feed.
     * Lock must stay short — AudioProcessorTask must not hold it while framing/callbacks. */
    std::lock_guard<std::mutex> afe_lock(afe_data_mutex_);
    if (afe_data_ == nullptr || !IsRunning()) {
        return;
    }
    afe_iface_->feed(afe_data_, data.data());
}

void AfeAudioProcessor::Start() {
    {
        std::lock_guard<std::mutex> state_lock(state_mutex_);
        startup_stabilizing_ = true;
        startup_frame_count_ = 0;
    }
    std::lock_guard<std::mutex> afe_lock(afe_data_mutex_);
    if (afe_data_ == nullptr || deinitialize_pending_.load(std::memory_order_acquire)) {
        ESP_LOGW(TAG, "Cannot start voice processing: AFE is not ready");
        return;
    }
    xEventGroupSetBits(event_group_, PROCESSOR_RUNNING);
}

void AfeAudioProcessor::Stop() {
    xEventGroupClearBits(event_group_, PROCESSOR_RUNNING);

    // Synchronize with a fetch/feed that may have passed its running check.
    {
        std::lock_guard<std::mutex> afe_lock(afe_data_mutex_);
    }

    if (WaitForFetchIdle(kFetchIdleTimeoutMs)) {
        std::lock_guard<std::mutex> afe_lock(afe_data_mutex_);
        if (afe_data_ != nullptr && !deinitialize_pending_.load(std::memory_order_acquire)) {
            afe_iface_->reset_buffer(afe_data_);
        }
    } else {
        ESP_LOGW(TAG, "Timed out waiting %u ms for AFE fetch to stop; preserving instance",
                 static_cast<unsigned>(kFetchIdleTimeoutMs));
    }
    ResetRuntimeState();
}

bool AfeAudioProcessor::Deinitialize() {
    xEventGroupClearBits(event_group_, PROCESSOR_RUNNING);
    deinitialize_pending_.store(true, std::memory_order_release);

    // Do not hold afe_data_mutex_ while waiting. Taking it once closes the race
    // with a fetch/feed that observed the old running state.
    {
        std::lock_guard<std::mutex> afe_lock(afe_data_mutex_);
    }

    const bool fetch_idle = WaitForFetchIdle(kFetchIdleTimeoutMs);
    ResetRuntimeState();
    if (!fetch_idle) {
        if (TryCompleteDeinitialize()) {
            return true;
        }
        ESP_LOGW(TAG, "AFE release deferred: fetch still active after %u ms (active=%d)",
                 static_cast<unsigned>(kFetchIdleTimeoutMs),
                 active_fetch_count_.load(std::memory_order_acquire));
        return false;
    }
    return TryCompleteDeinitialize();
}

bool AfeAudioProcessor::IsRunning() {
    return xEventGroupGetBits(event_group_) & PROCESSOR_RUNNING;
}

void AfeAudioProcessor::OnOutput(std::function<void(std::vector<int16_t>&& data)> callback) {
    std::lock_guard<std::mutex> state_lock(state_mutex_);
    output_callback_ = callback;
}

void AfeAudioProcessor::OnVadStateChange(std::function<void(bool speaking)> callback) {
    std::lock_guard<std::mutex> state_lock(state_mutex_);
    vad_state_change_callback_ = callback;
}

void AfeAudioProcessor::AudioProcessorTask() {
    // ESP_LOGI(TAG, "Audio communication task started");

    while (true) {
        xEventGroupWaitBits(event_group_, PROCESSOR_RUNNING, pdFALSE, pdTRUE, portMAX_DELAY);

        esp_afe_sr_data_t* afe_data = nullptr;
        const esp_afe_sr_iface_t* afe_iface = nullptr;
        bool wait_for_afe = false;
        {
            std::lock_guard<std::mutex> afe_lock(afe_data_mutex_);
            if (afe_data_ == nullptr || !IsRunning()) {
                wait_for_afe = true;
            } else {
                if (afe_control_dirty_.exchange(false, std::memory_order_acq_rel)) {
                    ApplyAfeControls();
                }
                afe_data = afe_data_;
                afe_iface = afe_iface_;
                xEventGroupClearBits(event_group_, PROCESSOR_FETCH_IDLE);
                active_fetch_count_.fetch_add(1, std::memory_order_acq_rel);
            }
        }
        if (wait_for_afe) {
            if (active_fetch_count_.load(std::memory_order_acquire) == 0) {
                xEventGroupSetBits(event_group_, PROCESSOR_FETCH_IDLE);
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        auto res = afe_iface->fetch_with_delay(afe_data, pdMS_TO_TICKS(200));
        std::vector<int16_t> chunk;
        vad_state_t vad_state = VAD_SILENCE;
        bool fetch_ok = false;
        if (res == nullptr || res->ret_value == ESP_FAIL) {
            if (res != nullptr) {
                ESP_LOGD(TAG, "AFE fetch error code: %d", res->ret_value);
            }
        } else {
            const size_t samples = res->data_size / sizeof(int16_t);
            chunk.assign(res->data, res->data + samples);
            vad_state = res->vad_state;
            fetch_ok = true;
        }
        const int previous_fetch_count = active_fetch_count_.fetch_sub(1, std::memory_order_acq_rel);
        if (previous_fetch_count <= 1) {
            active_fetch_count_.store(0, std::memory_order_release);
            xEventGroupSetBits(event_group_, PROCESSOR_FETCH_IDLE);
            if (previous_fetch_count <= 0) {
                ESP_LOGW(TAG, "AFE fetch active count underflow");
            }
        }
        if (deinitialize_pending_.load(std::memory_order_acquire)) {
            TryCompleteDeinitialize();
        }
        {
            std::lock_guard<std::mutex> afe_lock(afe_data_mutex_);
            if (afe_data_ != afe_data) {
                continue;
            }
            if ((xEventGroupGetBits(event_group_) & PROCESSOR_RUNNING) == 0) {
                continue;
            }
        }
        if (!fetch_ok) {
            continue;
        }

        std::vector<std::function<void()>> pending_callbacks;
        bool skip_output_for_stabilization = false;
        {
            std::lock_guard<std::mutex> state_lock(state_mutex_);

            if (vad_state_change_callback_) {
                auto vad_callback = vad_state_change_callback_;
                if (vad_state == VAD_SPEECH && !is_speaking_) {
                    is_speaking_ = true;
                    pending_callbacks.push_back([vad_callback]() { vad_callback(true); });
                } else if (vad_state == VAD_SILENCE && is_speaking_) {
                    is_speaking_ = false;
                    pending_callbacks.push_back([vad_callback]() { vad_callback(false); });
                }
            }

            if (startup_stabilizing_) {
                constexpr int kStartupIgnoreFrames = 10;
                startup_frame_count_++;
                if (startup_frame_count_ < kStartupIgnoreFrames) {
                    skip_output_for_stabilization = true;
                } else {
                    startup_stabilizing_ = false;
                    // ESP_LOGI(TAG, "Startup stabilization complete");
                }
            }

            if (!skip_output_for_stabilization && output_callback_ && !chunk.empty() && frame_samples_ > 0) {
                auto output_callback = output_callback_;
                output_buffer_.insert(output_buffer_.end(), chunk.begin(), chunk.end());
                while (output_buffer_.size() >= static_cast<size_t>(frame_samples_)) {
                    std::vector<int16_t> frame(output_buffer_.begin(),
                                               output_buffer_.begin() + frame_samples_);
                    output_buffer_.erase(output_buffer_.begin(),
                                        output_buffer_.begin() + frame_samples_);
                    pending_callbacks.push_back([output_callback, frame = std::move(frame)]() mutable {
                        output_callback(std::move(frame));
                    });
                }
            }
        }

        for (auto& callback : pending_callbacks) {
            callback();
        }
    }
}

bool AfeAudioProcessor::WaitForFetchIdle(uint32_t timeout_ms) {
    if (active_fetch_count_.load(std::memory_order_acquire) == 0) {
        return true;
    }

    xEventGroupClearBits(event_group_, PROCESSOR_FETCH_IDLE);
    if (active_fetch_count_.load(std::memory_order_acquire) == 0) {
        xEventGroupSetBits(event_group_, PROCESSOR_FETCH_IDLE);
        return true;
    }

    TickType_t timeout_ticks = pdMS_TO_TICKS(timeout_ms);
    if (timeout_ticks == 0) {
        timeout_ticks = 1;
    }
    const EventBits_t bits = xEventGroupWaitBits(event_group_, PROCESSOR_FETCH_IDLE,
                                                pdFALSE, pdTRUE, timeout_ticks);
    return (bits & PROCESSOR_FETCH_IDLE) != 0 &&
           active_fetch_count_.load(std::memory_order_acquire) == 0;
}

bool AfeAudioProcessor::TryCompleteDeinitialize() {
    if (!deinitialize_pending_.load(std::memory_order_acquire)) {
        return !afe_initialized_.load(std::memory_order_acquire);
    }
    if (IsRunning() || active_fetch_count_.load(std::memory_order_acquire) != 0) {
        return false;
    }

    std::lock_guard<std::mutex> afe_lock(afe_data_mutex_);
    if (IsRunning() || active_fetch_count_.load(std::memory_order_acquire) != 0) {
        return false;
    }
    DestroyAfeDataLocked();
    deinitialize_pending_.store(false, std::memory_order_release);
    xEventGroupSetBits(event_group_, PROCESSOR_FETCH_IDLE);
    return true;
}

void AfeAudioProcessor::DestroyAfeDataLocked() {
    if (afe_data_ != nullptr) {
        afe_iface_->destroy(afe_data_);
        afe_data_ = nullptr;
    }
    afe_initialized_.store(false, std::memory_order_release);
    afe_aec_available_ = false;
    afe_aec_initialized_ = false;
    afe_control_dirty_.store(false, std::memory_order_release);
}

void AfeAudioProcessor::ResetRuntimeState() {
    std::lock_guard<std::mutex> state_lock(state_mutex_);
    output_buffer_.clear();
    is_speaking_ = false;
    startup_stabilizing_ = false;
    startup_frame_count_ = 0;
}

void AfeAudioProcessor::ApplyAfeControls() {
#if CONFIG_USE_DEVICE_AEC
    if (afe_data_ == nullptr || afe_iface_ == nullptr || codec_ == nullptr) {
        return;
    }
    if (!codec_->input_reference() || !afe_aec_available_) {
        const bool desired_aec = aec_enabled_.load(std::memory_order_acquire);
        if (desired_aec) {
            ESP_LOGW(TAG, "Device AEC requires a playback reference channel");
        }
        afe_aec_initialized_ = false;
        return;
    }
    const bool desired_aec = aec_enabled_.load(std::memory_order_acquire);
    if (afe_aec_initialized_ == desired_aec) {
        return;
    }

    ESP_LOGI(TAG, "%s device AEC on existing AFE", desired_aec ? "Enabling" : "Disabling");
    if (desired_aec) {
        afe_iface_->enable_aec(afe_data_);
    } else {
        afe_iface_->disable_aec(afe_data_);
    }
    afe_aec_initialized_ = desired_aec;
#endif
}

void AfeAudioProcessor::EnableDeviceAec(bool enable) {
    aec_enabled_.store(enable, std::memory_order_release);
    if (codec_ == nullptr || frame_duration_ms_ <= 0) {
        ESP_LOGW(TAG, "EnableDeviceAec skipped: AFE not initialized");
        return;
    }
#if CONFIG_USE_DEVICE_AEC
    afe_control_dirty_.store(true, std::memory_order_release);
#else
    if (enable) {
        ESP_LOGE(TAG, "Device AEC is not supported (enable CONFIG_USE_DEVICE_AEC)");
    }
#endif
}
