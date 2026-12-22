#include "afe_wake_word.h"
#include "audio_service.h"
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <freertos/idf_additions.h>
#include <sstream>
#include <iterator>
#include <algorithm>
#include <cstring>

#define DETECTION_RUNNING_EVENT 0x01
#define DETECTION_FETCH_IDLE_EVENT 0x02

namespace {
constexpr uint32_t kFetchIdleTimeoutMs = 500;
}

#define TAG "AfeWakeWord"

AfeWakeWord::AfeWakeWord()
    : afe_data_(nullptr),
      wake_word_pcm_(),
      wake_word_opus_() {

    event_group_ = xEventGroupCreate();
    xEventGroupSetBits(event_group_, DETECTION_FETCH_IDLE_EVENT);
}

AfeWakeWord::~AfeWakeWord() {
    if (!Deinitialize()) {
        ESP_LOGE(TAG, "Wake-word fetch still active during destruction");
        return;
    }

    if (wake_word_encode_task_stack_ != nullptr) {
        heap_caps_free(wake_word_encode_task_stack_);
    }

    if (wake_word_encode_task_buffer_ != nullptr) {
        heap_caps_free(wake_word_encode_task_buffer_);
    }

    if (models_ != nullptr) {
        esp_srmodel_deinit(models_);
    }

    vEventGroupDelete(event_group_);
}

bool AfeWakeWord::Initialize(AudioCodec* codec, srmodel_list_t* models_list) {
    if (!Deinitialize()) {
        ESP_LOGE(TAG, "Cannot initialize WakeNet while the previous fetch is still active");
        return false;
    }

    codec_ = codec;
    int ref_num = codec_->input_reference() ? 1 : 0;

    if (models_list == nullptr) {
        models_ = esp_srmodel_init("model");
    } else {
        models_ = models_list;
    }

    if (models_ == nullptr || models_->num == -1) {
        ESP_LOGE(TAG, "Failed to initialize wakenet model");
        return false;
    }
    for (int i = 0; i < models_->num; i++) {
        ESP_LOGI(TAG, "Model %d: %s", i, models_->model_name[i]);
        if (strstr(models_->model_name[i], ESP_WN_PREFIX) != NULL) {
            wakenet_model_ = models_->model_name[i];
            auto words = esp_srmodel_get_wake_words(models_, wakenet_model_);
            // split by ";" to get all wake words
            std::stringstream ss(words);
            std::string word;
            while (std::getline(ss, word, ';')) {
                wake_words_.push_back(word);
            }
        }
    }

    std::string input_format;
    for (int i = 0; i < codec_->input_channels() - ref_num; i++) {
        input_format.push_back('M');
    }
    for (int i = 0; i < ref_num; i++) {
        input_format.push_back('R');
    }
    /* LOW_COST + MORE_PSRAM: long chat/idle wake keeps internal SRAM for DMA/TLS.
     * HIGH_PERF AEC was holding ~10KB+ internal even with MORE_PSRAM. */
    afe_config_t* afe_config = afe_config_init(input_format.c_str(), models_, AFE_TYPE_SR, AFE_MODE_LOW_COST);
    afe_config->aec_init = codec_->input_reference();
    afe_config->aec_mode = AEC_MODE_SR_LOW_COST;
    afe_config->afe_perferred_core = 1;
    afe_config->afe_perferred_priority = 1;
    afe_config->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;
    
    afe_iface_ = esp_afe_handle_from_config(afe_config);
    {
        std::lock_guard<std::mutex> afe_lock(afe_data_mutex_);
        afe_data_ = afe_iface_->create_from_config(afe_config);
        if (afe_data_ != nullptr) {
            const size_t chunk_size =
                afe_iface_->get_feed_chunksize(afe_data_) * codec_->input_channels();
            input_buffer_.assign(chunk_size, 0);
            input_buffer_size_ = 0;
        }
        afe_initialized_.store(afe_data_ != nullptr, std::memory_order_release);
        deinitialize_pending_.store(false, std::memory_order_release);
    }
    if (afe_data_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create AFE instance");
        return false;
    }

    if (!detection_task_created_) {
        BaseType_t task_ret = xTaskCreatePinnedToCoreWithCaps([](void* arg) {
            auto this_ = (AfeWakeWord*)arg;
            this_->AudioDetectionTask();
            vTaskDelete(NULL);
        }, "audio_detection", 4096, this, 9, nullptr, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (task_ret != pdPASS) {
            ESP_LOGE(TAG, "Failed to create audio_detection task (SPIRAM required; free internal=%u, free psram=%u)",
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
            std::lock_guard<std::mutex> afe_lock(afe_data_mutex_);
            DestroyAfeDataLocked();
            return false;
        }
        detection_task_created_ = true;
    }

    return true;
}

void AfeWakeWord::OnWakeWordDetected(std::function<void(const std::string& wake_word)> callback) {
    wake_word_detected_callback_ = callback;
}

void AfeWakeWord::Start() {
    std::lock_guard<std::mutex> afe_lock(afe_data_mutex_);
    if (afe_data_ == nullptr || deinitialize_pending_.load(std::memory_order_acquire)) {
        ESP_LOGW(TAG, "Cannot start wake-word detection: AFE is not ready");
        return;
    }
    xEventGroupSetBits(event_group_, DETECTION_RUNNING_EVENT);
}

void AfeWakeWord::Stop() {
    xEventGroupClearBits(event_group_, DETECTION_RUNNING_EVENT);

    // Synchronize with a fetch/feed that may have passed its running check.
    {
        std::lock_guard<std::mutex> afe_lock(afe_data_mutex_);
    }

    if (WaitForFetchIdle(kFetchIdleTimeoutMs)) {
        std::lock_guard<std::mutex> lock(input_buffer_mutex_);
        std::lock_guard<std::mutex> afe_lock(afe_data_mutex_);
        if (afe_data_ != nullptr && !deinitialize_pending_.load(std::memory_order_acquire)) {
            afe_iface_->reset_buffer(afe_data_);
        }
        input_buffer_size_ = 0;
    } else {
        ESP_LOGW(TAG, "Timed out waiting %u ms for WakeNet fetch to stop; preserving instance",
                 static_cast<unsigned>(kFetchIdleTimeoutMs));
        ClearInputBuffer();
    }
}

bool AfeWakeWord::Deinitialize() {
    xEventGroupClearBits(event_group_, DETECTION_RUNNING_EVENT);
    deinitialize_pending_.store(true, std::memory_order_release);

    // Close the race with a fetch/feed start, then wait without holding the mutex.
    {
        std::lock_guard<std::mutex> afe_lock(afe_data_mutex_);
    }

    const bool fetch_idle = WaitForFetchIdle(kFetchIdleTimeoutMs);
    ClearInputBuffer();
    if (!fetch_idle) {
        if (TryCompleteDeinitialize()) {
            return true;
        }
        ESP_LOGW(TAG, "WakeNet release deferred: fetch still active after %u ms (active=%d)",
                 static_cast<unsigned>(kFetchIdleTimeoutMs),
                 active_fetch_count_.load(std::memory_order_acquire));
        return false;
    }
    return TryCompleteDeinitialize();
}

void AfeWakeWord::Feed(const std::vector<int16_t>& data) {
    if (data.empty() ||
        !(xEventGroupGetBits(event_group_) & DETECTION_RUNNING_EVENT)) {
        return;
    }

    std::lock_guard<std::mutex> lock(input_buffer_mutex_);
    std::lock_guard<std::mutex> afe_lock(afe_data_mutex_);
    if (afe_data_ == nullptr ||
        !(xEventGroupGetBits(event_group_) & DETECTION_RUNNING_EVENT)) {
        return;
    }

    const size_t chunk_size =
        afe_iface_->get_feed_chunksize(afe_data_) * codec_->input_channels();
    if (chunk_size == 0 || input_buffer_.size() != chunk_size) {
        ESP_LOGW(TAG, "Skip AFE feed: invalid buffer size=%u chunk=%u",
                 static_cast<unsigned>(input_buffer_.size()),
                 static_cast<unsigned>(chunk_size));
        input_buffer_size_ = 0;
        return;
    }

    size_t offset = 0;
    while (offset < data.size()) {
        const size_t copy_size = std::min(chunk_size - input_buffer_size_, data.size() - offset);
        std::memcpy(input_buffer_.data() + input_buffer_size_,
                    data.data() + offset,
                    copy_size * sizeof(int16_t));
        input_buffer_size_ += copy_size;
        offset += copy_size;

        if (input_buffer_size_ == chunk_size) {
            afe_iface_->feed(afe_data_, input_buffer_.data());
            input_buffer_size_ = 0;
        }
    }
}

size_t AfeWakeWord::GetFeedSize() {
    std::lock_guard<std::mutex> afe_lock(afe_data_mutex_);
    if (afe_data_ == nullptr) {
        return 0;
    }
    return afe_iface_->get_feed_chunksize(afe_data_);
}

void AfeWakeWord::AudioDetectionTask() {
    // ESP_LOGI(TAG, "Audio detection task started");

    while (true) {
        xEventGroupWaitBits(event_group_, DETECTION_RUNNING_EVENT, pdFALSE, pdTRUE, portMAX_DELAY);

        esp_afe_sr_data_t* afe_data = nullptr;
        const esp_afe_sr_iface_t* afe_iface = nullptr;
        bool wait_for_afe = false;
        {
            std::lock_guard<std::mutex> afe_lock(afe_data_mutex_);
            if (afe_data_ == nullptr ||
                (xEventGroupGetBits(event_group_) & DETECTION_RUNNING_EVENT) == 0) {
                if (active_fetch_count_.load(std::memory_order_acquire) == 0) {
                    xEventGroupSetBits(event_group_, DETECTION_FETCH_IDLE_EVENT);
                }
                wait_for_afe = true;
            } else {
                afe_data = afe_data_;
                afe_iface = afe_iface_;
                xEventGroupClearBits(event_group_, DETECTION_FETCH_IDLE_EVENT);
                active_fetch_count_.fetch_add(1, std::memory_order_acq_rel);
            }
        }
        if (wait_for_afe) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        auto res = afe_iface->fetch_with_delay(afe_data, pdMS_TO_TICKS(200));
        bool still_valid = false;
        wakenet_state_t wakeup_state = WAKENET_NO_DETECT;
        int model_index = 0;
        std::vector<int16_t> pcm_copy;
        {
            std::lock_guard<std::mutex> afe_lock(afe_data_mutex_);
            if (afe_data_ == afe_data && res != nullptr && res->ret_value != ESP_FAIL &&
                (xEventGroupGetBits(event_group_) & DETECTION_RUNNING_EVENT) != 0) {
                still_valid = true;
                wakeup_state = res->wakeup_state;
                model_index = res->wakenet_model_index;
                pcm_copy.assign(res->data, res->data + res->data_size / sizeof(int16_t));
            }
        }
        const int previous_fetch_count = active_fetch_count_.fetch_sub(1, std::memory_order_acq_rel);
        if (previous_fetch_count <= 1) {
            active_fetch_count_.store(0, std::memory_order_release);
            xEventGroupSetBits(event_group_, DETECTION_FETCH_IDLE_EVENT);
            if (previous_fetch_count <= 0) {
                ESP_LOGW(TAG, "WakeNet fetch active count underflow");
            }
        }
        if (deinitialize_pending_.load(std::memory_order_acquire)) {
            TryCompleteDeinitialize();
        }
        if ((xEventGroupGetBits(event_group_) & DETECTION_RUNNING_EVENT) == 0) {
            still_valid = false;
        }
        if (!still_valid) {
            continue;
        }

        StoreWakeWordData(pcm_copy.data(), pcm_copy.size());

        std::function<void()> wake_callback;
        bool wake_detected = false;
        if (wakeup_state == WAKENET_DETECTED) {
            wake_detected = true;
            last_detected_wake_word_ = wake_words_[model_index - 1];
            if (wake_word_detected_callback_) {
                const std::string wake_word = last_detected_wake_word_;
                wake_callback = [this, wake_word]() { wake_word_detected_callback_(wake_word); };
            }
        }

        if (wake_detected) {
            Stop();
        }
        if (wake_callback) {
            wake_callback();
        }
    }
}

bool AfeWakeWord::WaitForFetchIdle(uint32_t timeout_ms) {
    if (active_fetch_count_.load(std::memory_order_acquire) == 0) {
        return true;
    }

    xEventGroupClearBits(event_group_, DETECTION_FETCH_IDLE_EVENT);
    if (active_fetch_count_.load(std::memory_order_acquire) == 0) {
        xEventGroupSetBits(event_group_, DETECTION_FETCH_IDLE_EVENT);
        return true;
    }

    TickType_t timeout_ticks = pdMS_TO_TICKS(timeout_ms);
    if (timeout_ticks == 0) {
        timeout_ticks = 1;
    }
    const EventBits_t bits = xEventGroupWaitBits(event_group_, DETECTION_FETCH_IDLE_EVENT,
                                                pdFALSE, pdTRUE, timeout_ticks);
    return (bits & DETECTION_FETCH_IDLE_EVENT) != 0 &&
           active_fetch_count_.load(std::memory_order_acquire) == 0;
}

bool AfeWakeWord::TryCompleteDeinitialize() {
    if (!deinitialize_pending_.load(std::memory_order_acquire)) {
        return !afe_initialized_.load(std::memory_order_acquire);
    }
    if ((xEventGroupGetBits(event_group_) & DETECTION_RUNNING_EVENT) != 0 ||
        active_fetch_count_.load(std::memory_order_acquire) != 0) {
        return false;
    }

    std::lock_guard<std::mutex> afe_lock(afe_data_mutex_);
    if ((xEventGroupGetBits(event_group_) & DETECTION_RUNNING_EVENT) != 0 ||
        active_fetch_count_.load(std::memory_order_acquire) != 0) {
        return false;
    }
    DestroyAfeDataLocked();
    deinitialize_pending_.store(false, std::memory_order_release);
    xEventGroupSetBits(event_group_, DETECTION_FETCH_IDLE_EVENT);
    return true;
}

void AfeWakeWord::DestroyAfeDataLocked() {
    if (afe_data_ != nullptr) {
        afe_iface_->destroy(afe_data_);
        afe_data_ = nullptr;
    }
    afe_initialized_.store(false, std::memory_order_release);
}

void AfeWakeWord::ClearInputBuffer() {
    std::lock_guard<std::mutex> lock(input_buffer_mutex_);
    input_buffer_size_ = 0;
}

void AfeWakeWord::StoreWakeWordData(const int16_t* data, size_t samples) {
    std::lock_guard<std::mutex> lock(wake_word_mutex_);
    wake_word_pcm_.emplace_back(std::vector<int16_t>(data, data + samples));
    // keep about 2 seconds of data, detect duration is 30ms (sample_rate == 16000, chunksize == 512)
    while (wake_word_pcm_.size() > 2000 / 30) {
        wake_word_pcm_.pop_front();
    }
}

void AfeWakeWord::EncodeWakeWordData() {
    const size_t stack_size = 4096 * 6;
    wake_word_opus_.clear();
    if (wake_word_encode_task_stack_ == nullptr) {
        wake_word_encode_task_stack_ = (StackType_t*)heap_caps_malloc(stack_size, MALLOC_CAP_SPIRAM);
        assert(wake_word_encode_task_stack_ != nullptr);
    }
    if (wake_word_encode_task_buffer_ == nullptr) {
        wake_word_encode_task_buffer_ = (StaticTask_t*)heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL);
        assert(wake_word_encode_task_buffer_ != nullptr);
    }

    wake_word_encode_task_ = xTaskCreateStatic([](void* arg) {
        auto this_ = (AfeWakeWord*)arg;
        {
            std::deque<std::vector<int16_t>> pcm_snapshot;
            {
                std::lock_guard<std::mutex> lock(this_->wake_word_mutex_);
                pcm_snapshot = std::move(this_->wake_word_pcm_);
            }

            auto start_time = esp_timer_get_time();
            // Create encoder
            esp_opus_enc_config_t opus_enc_cfg = AS_OPUS_ENC_CONFIG();
            void* encoder_handle = nullptr;
            auto ret = esp_opus_enc_open(&opus_enc_cfg, sizeof(esp_opus_enc_config_t), &encoder_handle);
            if (encoder_handle == nullptr) {
                ESP_LOGE(TAG, "Failed to create audio encoder, error code: %d", ret);
                std::lock_guard<std::mutex> lock(this_->wake_word_mutex_);
                this_->wake_word_opus_.push_back(std::vector<uint8_t>());
                this_->wake_word_cv_.notify_all();
                return;
            }
            
            // Get frame size
            int frame_size = 0;
            int outbuf_size = 0;
            esp_opus_enc_get_frame_size(encoder_handle, &frame_size, &outbuf_size);
            frame_size = frame_size / sizeof(int16_t);
            
            // Encode all PCM data
            int packets = 0;
            std::vector<int16_t> in_buffer;
            esp_audio_enc_in_frame_t in = {};
            esp_audio_enc_out_frame_t out = {};
            
            for (auto& pcm: pcm_snapshot) {
                if (in_buffer.empty()) {
                    in_buffer = std::move(pcm);
                } else {
                    in_buffer.reserve(in_buffer.size() + pcm.size());
                    in_buffer.insert(in_buffer.end(), pcm.begin(), pcm.end());
                }
                
                while (in_buffer.size() >= frame_size) {
                    std::vector<uint8_t> opus_buf(outbuf_size);
                    in.buffer = (uint8_t *)(in_buffer.data());
                    in.len = (uint32_t)(frame_size * sizeof(int16_t));
                    out.buffer = opus_buf.data();
                    out.len = outbuf_size;
                    out.encoded_bytes = 0;
                    
                    ret = esp_opus_enc_process(encoder_handle, &in, &out);
                    if (ret == ESP_AUDIO_ERR_OK) {
                        std::lock_guard<std::mutex> lock(this_->wake_word_mutex_);
                        this_->wake_word_opus_.emplace_back(opus_buf.data(), opus_buf.data() + out.encoded_bytes);
                        this_->wake_word_cv_.notify_all();
                        packets++;
                    } else {
                        ESP_LOGE(TAG, "Failed to encode audio, error code: %d", ret);
                    }
                    
                    in_buffer.erase(in_buffer.begin(), in_buffer.begin() + frame_size);
                }
            }
            // Close encoder
            esp_opus_enc_close(encoder_handle);
            auto end_time = esp_timer_get_time();
            ESP_LOGI(TAG, "Encode wake word opus %d packets in %ld ms", packets, (long)((end_time - start_time) / 1000));

            std::lock_guard<std::mutex> lock(this_->wake_word_mutex_);
            this_->wake_word_opus_.push_back(std::vector<uint8_t>());
            this_->wake_word_cv_.notify_all();
        }
        vTaskDelete(NULL);
    }, "encode_wake_word", stack_size, this, 2, wake_word_encode_task_stack_, wake_word_encode_task_buffer_);
}

bool AfeWakeWord::GetWakeWordOpus(std::vector<uint8_t>& opus) {
    std::unique_lock<std::mutex> lock(wake_word_mutex_);
    wake_word_cv_.wait(lock, [this]() {
        return !wake_word_opus_.empty();
    });
    opus.swap(wake_word_opus_.front());
    wake_word_opus_.pop_front();
    return !opus.empty();
}
