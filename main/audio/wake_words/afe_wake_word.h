#ifndef AFE_WAKE_WORD_H
#define AFE_WAKE_WORD_H

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/event_groups.h>

#include <esp_afe_sr_models.h>
#include <esp_nsn_models.h>
#include <model_path.h>

#include <deque>
#include <string>
#include <vector>
#include <functional>
#include <mutex>
#include <condition_variable>
#include <atomic>

#include "audio_codec.h"
#include "wake_word.h"

class AfeWakeWord : public WakeWord {
public:
    AfeWakeWord();
    ~AfeWakeWord();

    bool Initialize(AudioCodec* codec, srmodel_list_t* models_list);
    void Feed(const std::vector<int16_t>& data);
    void OnWakeWordDetected(std::function<void(const std::string& wake_word)> callback);
    void Start();
    void Stop();
    /** Request AFE release. Returns false while an in-flight fetch is being drained. */
    bool Deinitialize();
    bool IsInitialized() const {
        return afe_initialized_.load(std::memory_order_acquire) &&
               !deinitialize_pending_.load(std::memory_order_acquire);
    }
    bool IsDeinitializePending() const {
        return deinitialize_pending_.load(std::memory_order_acquire);
    }
    size_t GetFeedSize();
    void EncodeWakeWordData();
    bool GetWakeWordOpus(std::vector<uint8_t>& opus);
    const std::string& GetLastDetectedWakeWord() const { return last_detected_wake_word_; }

private:
    srmodel_list_t *models_ = nullptr;
    const esp_afe_sr_iface_t* afe_iface_ = nullptr;
    esp_afe_sr_data_t* afe_data_ = nullptr;
    char* wakenet_model_ = NULL;
    std::vector<std::string> wake_words_;
    EventGroupHandle_t event_group_;
    std::function<void(const std::string& wake_word)> wake_word_detected_callback_;
    AudioCodec* codec_ = nullptr;
    std::string last_detected_wake_word_;
    std::vector<int16_t> input_buffer_;
    size_t input_buffer_size_ = 0;
    std::mutex input_buffer_mutex_;
    std::mutex afe_data_mutex_;
    std::atomic<int> active_fetch_count_{0};
    std::atomic<bool> afe_initialized_{false};
    std::atomic<bool> deinitialize_pending_{false};

    TaskHandle_t wake_word_encode_task_ = nullptr;
    StaticTask_t* wake_word_encode_task_buffer_ = nullptr;
    StackType_t* wake_word_encode_task_stack_ = nullptr;
    std::deque<std::vector<int16_t>> wake_word_pcm_;
    std::deque<std::vector<uint8_t>> wake_word_opus_;
    std::mutex wake_word_mutex_;
    std::condition_variable wake_word_cv_;
    bool detection_task_created_ = false;

    void StoreWakeWordData(const int16_t* data, size_t size);
    void AudioDetectionTask();
    bool WaitForFetchIdle(uint32_t timeout_ms);
    bool TryCompleteDeinitialize();
    void DestroyAfeDataLocked();
    void ClearInputBuffer();
};

#endif



