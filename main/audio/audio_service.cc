#include "audio_service.h"
#include "application.h"
#include "board.h"
#include "codecs/box_audio_codec.h"
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <algorithm>
#include <cstring>
#include <freertos/task.h>
#include <freertos/idf_additions.h>

#define RATE_CVT_CFG(_src_rate, _dest_rate, _channel)        \
    (esp_ae_rate_cvt_cfg_t)                                  \
    {                                                        \
        .src_rate        = (uint32_t)(_src_rate),            \
        .dest_rate       = (uint32_t)(_dest_rate),           \
        .channel         = (uint8_t)(_channel),              \
        .bits_per_sample = ESP_AUDIO_BIT16,                  \
        .complexity      = 2,                                \
        .perf_type       = ESP_AE_RATE_CVT_PERF_TYPE_SPEED,  \
    }

#define OPUS_DEC_CFG(_sample_rate, _frame_duration_ms)                                                    \
    (esp_opus_dec_cfg_t)                                                                                  \
    {                                                                                                     \
        .sample_rate    = (uint32_t)(_sample_rate),                                                       \
        .channel        = ESP_AUDIO_MONO,                                                                 \
        .frame_duration = (esp_opus_dec_frame_duration_t)AS_OPUS_GET_FRAME_DRU_ENUM(_frame_duration_ms),  \
        .self_delimited = false,                                                                          \
    }

#if CONFIG_USE_AUDIO_PROCESSOR
#include "processors/afe_audio_processor.h"
#else
#include "processors/no_audio_processor.h"
#endif

#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4
#include "wake_words/afe_wake_word.h"
#include "wake_words/custom_wake_word.h"
#else
#include "wake_words/esp_wake_word.h"
#endif

#define TAG "AudioService"

namespace {
constexpr size_t kTtsPrebufferPlaybackTasks = 5;
constexpr uint32_t kTtsPrebufferMaxWaitMs = 350;
constexpr size_t kSoundEffectPrebufferPlaybackTasks = 8;
constexpr uint32_t kSoundEffectPrebufferMaxWaitMs = 1200;
constexpr uint32_t kTtsFadeInMs = 30;
constexpr uint32_t kTtsFadeOutMs = 30;
constexpr size_t kMaxOpusPacketBytes = 1500;
constexpr int kMaxOpusFrameDurationMs = 120;

bool IsSupportedOpusSampleRate(int sample_rate)
{
    return sample_rate == 8000 || sample_rate == 12000 || sample_rate == 16000 ||
           sample_rate == 24000 || sample_rate == 48000;
}

bool IsSupportedOpusFrameDuration(int frame_duration)
{
    switch (frame_duration) {
    case 5:
    case 10:
    case 20:
    case 40:
    case 60:
    case 80:
    case 100:
    case 120:
        return true;
    default:
        return false;
    }
}
}


AudioService::AudioService() {
    event_group_ = xEventGroupCreate();
}

AudioService::~AudioService() {
    if (event_group_ != nullptr) {
        vEventGroupDelete(event_group_);
    }
    if (opus_encoder_ != nullptr) {
        esp_opus_enc_close(opus_encoder_);
    }
    if (opus_decoder_ != nullptr) {
        esp_opus_dec_close(opus_decoder_);
    }
    if (input_resampler_ != nullptr) {
        esp_ae_rate_cvt_close(input_resampler_);
    }
    if (reference_resampler_ != nullptr) {
        esp_ae_rate_cvt_close(reference_resampler_);
    }
    if (output_resampler_ != nullptr) {
        esp_ae_rate_cvt_close(output_resampler_);
    }
}

void AudioService::Initialize(AudioCodec* codec) {
    codec_ = codec;
    codec_->Start();

    esp_opus_dec_cfg_t opus_dec_cfg = OPUS_DEC_CFG(codec->output_sample_rate(), OPUS_FRAME_DURATION_MS);
    auto ret = esp_opus_dec_open(&opus_dec_cfg, sizeof(esp_opus_dec_cfg_t), &opus_decoder_);
    if (opus_decoder_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create audio decoder, error code: %d", ret);
    } else {
        decoder_sample_rate_ = codec->output_sample_rate();
        decoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
        decoder_frame_size_ = decoder_sample_rate_ / 1000 * OPUS_FRAME_DURATION_MS;
    }
    esp_opus_enc_config_t opus_enc_cfg = AS_OPUS_ENC_CONFIG();
    ret = esp_opus_enc_open(&opus_enc_cfg, sizeof(esp_opus_enc_config_t), &opus_encoder_);
    if (opus_encoder_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create audio encoder, error code: %d", ret);
    } else {
        encoder_sample_rate_ = 16000;
        encoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
        esp_opus_enc_get_frame_size(opus_encoder_, &encoder_frame_size_, &encoder_outbuf_size_);
        encoder_frame_size_ = encoder_frame_size_ / sizeof(int16_t);
    }

    if (codec->input_sample_rate() != 16000) {
        esp_ae_rate_cvt_cfg_t input_resampler_cfg = RATE_CVT_CFG(
            codec->input_sample_rate(), ESP_AUDIO_SAMPLE_RATE_16K, 1);
        auto resampler_ret = esp_ae_rate_cvt_open(&input_resampler_cfg, &input_resampler_);
        if (input_resampler_ == nullptr) {
            ESP_LOGE(TAG, "Failed to create input resampler, error code: %d", resampler_ret);
        }
        if (codec->input_channels() == 2) {
            esp_ae_rate_cvt_cfg_t reference_resampler_cfg = RATE_CVT_CFG(
                codec->input_sample_rate(), ESP_AUDIO_SAMPLE_RATE_16K, 1);
            resampler_ret = esp_ae_rate_cvt_open(&reference_resampler_cfg, &reference_resampler_);
            if (reference_resampler_ == nullptr) {
                ESP_LOGE(TAG, "Failed to create reference resampler, error code: %d", resampler_ret);
            }
        }
    }

#if CONFIG_USE_AUDIO_PROCESSOR
    audio_processor_ = std::make_unique<AfeAudioProcessor>();
#else
    audio_processor_ = std::make_unique<NoAudioProcessor>();
#endif

    audio_processor_->OnOutput([this](std::vector<int16_t>&& data) {
        /* Never block here: this runs on AFE fetch task. Blocking stalls fetch and
         * overflows AFE(FEED) ringbuffer (continuous "Ringbuffer of AFE(FEED) is full"). */
        PushTaskToEncodeQueue(kAudioTaskTypeEncodeToSendQueue, std::move(data), false);
    });

    audio_processor_->OnVadStateChange([this](bool speaking) {
        voice_detected_ = speaking;
        std::function<void(bool)> callback;
        {
            std::lock_guard<std::mutex> lock(callbacks_mutex_);
            callback = callbacks_.on_vad_change;
        }
        if (callback) {
            callback(speaking);
        }
    });

    esp_timer_create_args_t audio_power_timer_args = {
        .callback = [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->CheckAndUpdateAudioPowerState();
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "audio_power_timer",
        .skip_unhandled_events = true,
    };
    esp_timer_create(&audio_power_timer_args, &audio_power_timer_);
}

void AudioService::Start() {
    service_stopped_ = false;
    xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING | AS_EVENT_WAKE_WORD_RUNNING | AS_EVENT_AUDIO_PROCESSOR_RUNNING);

    esp_timer_start_periodic(audio_power_timer_, 1000000);

#if CONFIG_USE_AUDIO_PROCESSOR
    /* Start the audio input task */
    constexpr UBaseType_t kAudioInputTaskPriority = 8;
    constexpr BaseType_t kAudioInputTaskCore = 0;
    if (xTaskCreatePinnedToCoreWithCaps([](void* arg) {
        AudioService* audio_service = (AudioService*)arg;
        audio_service->AudioInputTask();
        vTaskDelete(NULL);
    }, "audio_input", 2048 * 3, this, kAudioInputTaskPriority, &audio_input_task_handle_, kAudioInputTaskCore,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create audio_input (SPIRAM stack required)");
    }

    /* Start the audio output task */
    if (xTaskCreatePinnedToCoreWithCaps([](void* arg) {
        AudioService* audio_service = (AudioService*)arg;
        audio_service->AudioOutputTask();
        vTaskDelete(NULL);
    }, "audio_output", 2048 * 2, this, 7, &audio_output_task_handle_, tskNO_AFFINITY,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create audio_output (SPIRAM stack required)");
    }
#else
    /* Start the audio input task */
    xTaskCreate([](void* arg) {
        AudioService* audio_service = (AudioService*)arg;
        audio_service->AudioInputTask();
        vTaskDelete(NULL);
    }, "audio_input", 2048 * 2, this, 8, &audio_input_task_handle_);

    /* Start the audio output task */
    xTaskCreate([](void* arg) {
        AudioService* audio_service = (AudioService*)arg;
        audio_service->AudioOutputTask();
        vTaskDelete(NULL);
    }, "audio_output", 2048, this, 7, &audio_output_task_handle_);
#endif

    /* Start the opus codec task (PCM boards: below audio_input 8, above AFE fetch 5). */
    if (xTaskCreatePinnedToCoreWithCaps([](void* arg) {
        AudioService* audio_service = (AudioService*)arg;
        audio_service->OpusCodecTask();
        vTaskDelete(NULL);
    }, "opus_codec", 2048 * 12, this, 6, &opus_codec_task_handle_, 1,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        /* 24KB stack must never land in internal SRAM — would shatter free/largest blocks. */
        ESP_LOGE(TAG, "Failed to create opus_codec (SPIRAM stack required)");
    }
}

void AudioService::Stop() {
    esp_timer_stop(audio_power_timer_);
    service_stopped_ = true;
    xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING |
        AS_EVENT_WAKE_WORD_RUNNING |
        AS_EVENT_AUDIO_PROCESSOR_RUNNING);

    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    audio_encode_queue_.clear();
    audio_decode_queue_.clear();
    audio_playback_queue_.clear();
    audio_testing_queue_.clear();
    audio_queue_cv_.notify_all();
}

bool AudioService::ReadAudioData(std::vector<int16_t>& data, int sample_rate, int samples) {
    if (!codec_->input_enabled()) {
        esp_timer_stop(audio_power_timer_);
        esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
        codec_->EnableInput(true);
        if (!codec_->input_enabled()) {
            return false;
        }
    }

    size_t channels = codec_->input_channels();

    if (codec_->input_sample_rate() != sample_rate) {
        data.resize(samples * codec_->input_sample_rate() / sample_rate * codec_->input_channels());
        if (!codec_->InputData(data)) {
            return false;
        }

        if (codec_->input_channels() == 2 && input_resampler_ != nullptr && reference_resampler_ != nullptr) {
            auto mic_channel = std::vector<int16_t>(data.size() / 2);
            auto reference_channel = std::vector<int16_t>(data.size() / 2);
            for (size_t i = 0, j = 0; i < mic_channel.size(); ++i, j += 2) {
                mic_channel[i] = data[j];
                reference_channel[i] = data[j + 1];
            }

            std::lock_guard<std::mutex> lock(input_resampler_mutex_);
            uint32_t in_sample_num = mic_channel.size();
            uint32_t output_samples = 0;
            esp_ae_rate_cvt_get_max_out_sample_num(input_resampler_, in_sample_num, &output_samples);
            const uint32_t output_capacity = std::max<uint32_t>(output_samples + 32, in_sample_num * 2 + 64);
            auto resampled_mic = std::vector<int16_t>(output_capacity);
            auto resampled_reference = std::vector<int16_t>(output_capacity);
            uint32_t mic_out = output_capacity;
            uint32_t ref_out = output_capacity;
            esp_ae_rate_cvt_process(input_resampler_, (esp_ae_sample_t)mic_channel.data(), in_sample_num,
                                   (esp_ae_sample_t)resampled_mic.data(), &mic_out);
            esp_ae_rate_cvt_process(reference_resampler_, (esp_ae_sample_t)reference_channel.data(), in_sample_num,
                                   (esp_ae_sample_t)resampled_reference.data(), &ref_out);
            if (mic_out > output_capacity || ref_out > output_capacity) {
                ESP_LOGW(TAG, "Resampler output exceeds capacity: mic=%u ref=%u cap=%u",
                         static_cast<unsigned>(mic_out),
                         static_cast<unsigned>(ref_out),
                         static_cast<unsigned>(output_capacity));
                esp_ae_rate_cvt_reset(input_resampler_);
                esp_ae_rate_cvt_reset(reference_resampler_);
                return false;
            }
            if (output_samples > 0 && (mic_out > output_samples + 8 || ref_out > output_samples + 8)) {
                ESP_LOGW(TAG, "Resampler output abnormal: mic=%u ref=%u expected=%u cap=%u",
                         static_cast<unsigned>(mic_out),
                         static_cast<unsigned>(ref_out),
                         static_cast<unsigned>(output_samples),
                         static_cast<unsigned>(output_capacity));
                esp_ae_rate_cvt_reset(input_resampler_);
                esp_ae_rate_cvt_reset(reference_resampler_);
                return false;
            }
            resampled_mic.resize(mic_out);
            resampled_reference.resize(ref_out);
            const size_t pair_count = resampled_mic.size() < resampled_reference.size()
                                          ? resampled_mic.size()
                                          : resampled_reference.size();
            if (resampled_mic.size() != resampled_reference.size()) {
                ESP_LOGW(TAG, "Resampler channel length mismatch: mic=%u ref=%u use=%u",
                         static_cast<unsigned>(resampled_mic.size()),
                         static_cast<unsigned>(resampled_reference.size()),
                         static_cast<unsigned>(pair_count));
            }
            if (pair_count == 0) {
                return false;
            }
            data.resize(pair_count * 2);
            for (size_t i = 0, j = 0; i < pair_count; ++i, j += 2) {
                data[j + 0] = resampled_mic[i];
                data[j + 1] = resampled_reference[i];
            }
        } else if (input_resampler_ != nullptr) {
            std::lock_guard<std::mutex> lock(input_resampler_mutex_);
            uint32_t in_sample_num = data.size() / codec_->input_channels();
            uint32_t output_samples = 0;
            esp_ae_rate_cvt_get_max_out_sample_num(input_resampler_, in_sample_num, &output_samples);
            auto resampled = std::vector<int16_t>(output_samples * codec_->input_channels());
            uint32_t actual_output = output_samples;
            esp_ae_rate_cvt_process(input_resampler_, (esp_ae_sample_t)data.data(), in_sample_num,
                                   (esp_ae_sample_t)resampled.data(), &actual_output);
            resampled.resize(actual_output * codec_->input_channels());
            data = std::move(resampled);
        }
    } else {
        data.resize(samples * codec_->input_channels());
        if (!codec_->InputData(data)) {
            return false;
        }
    }

    size_t samples_per_channel = data.size() / channels;
    size_t bytes_per_channel = samples_per_channel * sizeof(int16_t);
    std::function<void(const int16_t*, size_t, size_t)> audio_data_callback;
    {
        std::lock_guard<std::mutex> lock(callbacks_mutex_);
        audio_data_callback = callbacks_.on_audio_data_processed;
    }
    if (audio_data_callback) {
        audio_data_callback(data.data(), bytes_per_channel, channels);
    }

    /* Update the last input time */
    last_input_time_ = std::chrono::steady_clock::now();
    debug_statistics_.input_count++;

#if CONFIG_USE_AUDIO_DEBUGGER
    // 音频调试：发送原始音频数据
    if (audio_debugger_ == nullptr) {
        audio_debugger_ = std::make_unique<AudioDebugger>();
    }
    audio_debugger_->Feed(data);
#endif

    return true;
}

void AudioService::AudioInputTask() {
    while (true) {
        EventBits_t bits = xEventGroupWaitBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING |
            AS_EVENT_WAKE_WORD_RUNNING | AS_EVENT_AUDIO_PROCESSOR_RUNNING,
            pdFALSE, pdFALSE, portMAX_DELAY);

        if (service_stopped_) {
            break;
        }
        if (audio_input_need_warmup_) {
            audio_input_need_warmup_ = false;
            vTaskDelay(pdMS_TO_TICKS(120));
            continue;
        }


        /* Used for audio testing in NetworkConfiguring mode by clicking the BOOT button */
        if (bits & AS_EVENT_AUDIO_TESTING_RUNNING) {
            if (audio_testing_queue_.size() >= AUDIO_TESTING_MAX_DURATION_MS / OPUS_FRAME_DURATION_MS) {
                ESP_LOGW(TAG, "Audio testing queue is full, stopping audio testing");
                EnableAudioTesting(false);
                continue;
            }
            std::vector<int16_t> data;
            int samples = OPUS_FRAME_DURATION_MS * 16000 / 1000;
            if (ReadAudioData(data, 16000, samples)) {
                // If input channels is 2, we need to fetch the left channel data
                if (codec_->input_channels() == 2) {
                    auto mono_data = std::vector<int16_t>(data.size() / 2);
                    for (size_t i = 0, j = 0; i < mono_data.size(); ++i, j += 2) {
                        mono_data[i] = data[j];
                    }
                    data = std::move(mono_data);
                }
                PushTaskToEncodeQueue(kAudioTaskTypeEncodeToTestingQueue, std::move(data), true);
                continue;
            }
        }

        /* Feed the wake word and/or audio processor (separate reads, same as EchoEar reference) */
        if (bits & AS_EVENT_WAKE_WORD_RUNNING) {
            if (wake_word_ != nullptr) {
                std::vector<int16_t> data;
                int samples = wake_word_->GetFeedSize();
                if (samples > 0 && ReadAudioData(data, 16000, samples)) {
                    wake_word_->Feed(data);
                    continue;
                }
            }
        }

        if (bits & AS_EVENT_AUDIO_PROCESSOR_RUNNING) {
            if (audio_processor_ != nullptr) {
                std::vector<int16_t> data;
                int samples = static_cast<int>(audio_processor_->GetFeedSize());
                if (samples > 0 && ReadAudioData(data, 16000, samples)) {
                    audio_processor_->Feed(std::move(data));
                    continue;
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS(10));
    }

    ESP_LOGW(TAG, "Audio input task stopped");
}

void AudioService::AudioOutputTask() {
    while (true) {
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);
        audio_queue_cv_.wait(lock, [this]() { return !audio_playback_queue_.empty() || service_stopped_; });
        if (service_stopped_) {
            audio_output_active_ = false;
            audio_queue_cv_.notify_all();
            break;
        }

        if (tts_prebuffer_pending_ &&
            audio_playback_queue_.front() != nullptr &&
            audio_playback_queue_.front()->tts_stream) {
            audio_queue_cv_.wait_for(lock, std::chrono::milliseconds(kTtsPrebufferMaxWaitMs), [this]() {
                    return service_stopped_ ||
                           audio_playback_queue_.empty() ||
                           audio_playback_queue_.size() >= kTtsPrebufferPlaybackTasks;
                });
            if (service_stopped_) {
                audio_output_active_ = false;
                audio_queue_cv_.notify_all();
                break;
            }
            const bool buffered = audio_playback_queue_.size() >= kTtsPrebufferPlaybackTasks;
            // ESP_LOGI(TAG, "TTS prebuffer release: buffered=%d playback=%u",
            //          buffered ? 1 : 0,
            //          static_cast<unsigned>(audio_playback_queue_.size()));
            tts_prebuffer_pending_ = false;
            if (audio_playback_queue_.empty()) {
                audio_queue_cv_.notify_all();
                continue;
            }
        }

        if (sound_effect_prebuffer_pending_ &&
            audio_playback_queue_.front() != nullptr &&
            audio_playback_queue_.front()->sound_effect) {
            audio_queue_cv_.wait_for(lock, std::chrono::milliseconds(kSoundEffectPrebufferMaxWaitMs), [this]() {
                    return service_stopped_ ||
                           audio_playback_queue_.empty() ||
                           audio_playback_queue_.size() >= kSoundEffectPrebufferPlaybackTasks;
                });
            if (service_stopped_) {
                audio_output_active_ = false;
                audio_queue_cv_.notify_all();
                break;
            }
            const bool buffered = audio_playback_queue_.size() >= kSoundEffectPrebufferPlaybackTasks;
            ESP_LOGI(TAG, "Sound effect prebuffer release: buffered=%d playback=%u",
                     buffered ? 1 : 0,
                     static_cast<unsigned>(audio_playback_queue_.size()));
            sound_effect_prebuffer_pending_ = false;
            if (audio_playback_queue_.empty()) {
                audio_queue_cv_.notify_all();
                continue;
            }
        }

        auto task = std::move(audio_playback_queue_.front());
        audio_playback_queue_.pop_front();
        audio_output_active_ = true;
        audio_queue_cv_.notify_all();
        lock.unlock();

        if (!codec_->output_enabled()) {
            esp_timer_stop(audio_power_timer_);
            esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
            codec_->EnableOutput(true);
            ESP_LOGI(TAG, "Playback output enabled: ok=%d volume=%d sample_rate=%d pcm=%u",
                     codec_->output_enabled(),
                     codec_->output_volume(),
                     codec_->output_sample_rate(),
                     static_cast<unsigned>(task->pcm.size()));
        }

        const int transient_volume = transient_playback_volume_.load();
        if (transient_volume >= 0 && transient_volume < 100) {
            for (auto& sample : task->pcm) {
                sample = static_cast<int16_t>((static_cast<int32_t>(sample) * transient_volume) / 100);
            }
        }

        if (task->fade_in && !task->pcm.empty()) {
            if (tts_fade_in_samples_remaining_ == 0) {
                tts_fade_in_total_samples_ =
                    static_cast<uint32_t>(std::max<size_t>(1, codec_->output_sample_rate() * kTtsFadeInMs / 1000));
                tts_fade_in_samples_remaining_ = tts_fade_in_total_samples_;
            }
            const size_t fade_samples = std::min<size_t>(task->pcm.size(), tts_fade_in_samples_remaining_);
            for (size_t i = 0; i < fade_samples; ++i) {
                const uint32_t done = tts_fade_in_total_samples_ - tts_fade_in_samples_remaining_ + 1;
                task->pcm[i] = static_cast<int16_t>(
                    (static_cast<int32_t>(task->pcm[i]) * static_cast<int32_t>(done)) /
                    static_cast<int32_t>(tts_fade_in_total_samples_));
                --tts_fade_in_samples_remaining_;
            }
        }

        /*
        playback_output_log_count_++;
        if (playback_output_log_count_ <= 3 || (playback_output_log_count_ % 20) == 0) {
            ESP_LOGI(TAG, "Playback PCM #%lu: samples=%u ts=%lu output=%d volume=%d transient=%d",
                     static_cast<unsigned long>(playback_output_log_count_),
                     static_cast<unsigned>(task->pcm.size()),
                     static_cast<unsigned long>(task->timestamp),
                     codec_->output_enabled(),
                     codec_->output_volume(),
                     transient_volume);
        }
        */

        codec_->OutputData(task->pcm);

        /* Update the last output time */
        last_output_time_ = std::chrono::steady_clock::now();
        debug_statistics_.playback_count++;

        lock.lock();
        audio_output_active_ = false;
        audio_queue_cv_.notify_all();
        lock.unlock();

#if CONFIG_USE_SERVER_AEC
        /* Record the timestamp for server AEC */
        if (task->timestamp > 0) {
            lock.lock();
            timestamp_queue_.push_back(task->timestamp);
        }
#endif
    }

    ESP_LOGW(TAG, "Audio output task stopped");
}

void AudioService::OpusCodecTask() {
    while (true) {
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);
        audio_queue_cv_.wait(lock, [this]() {
            return service_stopped_ ||
                (!audio_encode_queue_.empty() && audio_send_queue_.size() < MAX_SEND_PACKETS_IN_QUEUE) ||
                (!audio_decode_queue_.empty() && audio_playback_queue_.size() < MAX_PLAYBACK_TASKS_IN_QUEUE);
        });
        if (service_stopped_) {
            break;
        }

        /* Decode the audio from decode queue */
        if (!audio_decode_queue_.empty() && audio_playback_queue_.size() < MAX_PLAYBACK_TASKS_IN_QUEUE) {
            auto packet = std::move(audio_decode_queue_.front());
            audio_decode_queue_.pop_front();
            const uint32_t stream_generation = decode_stream_generation_.load();
            audio_queue_cv_.notify_all();
            lock.unlock();

            if (packet == nullptr ||
                packet->payload.empty() ||
                packet->payload.size() > kMaxOpusPacketBytes ||
                !IsSupportedOpusSampleRate(packet->sample_rate) ||
                !IsSupportedOpusFrameDuration(packet->frame_duration)) {
                ESP_LOGW(TAG, "Drop invalid Opus packet: bytes=%u rate=%d duration=%d",
                         packet == nullptr ? 0U : static_cast<unsigned>(packet->payload.size()),
                         packet == nullptr ? 0 : packet->sample_rate,
                         packet == nullptr ? 0 : packet->frame_duration);
                lock.lock();
                continue;
            }

            auto task = std::make_unique<AudioTask>();
            task->type = kAudioTaskTypeDecodeToPlaybackQueue;
            task->timestamp = packet->timestamp;
            task->tts_stream = !packet->sound_effect;
            task->sound_effect = packet->sound_effect;

            if (!SetDecodeSampleRate(packet->sample_rate, packet->frame_duration)) {
                lock.lock();
                continue;
            }
            if (opus_decoder_ != nullptr) {
                /* Only fade on large holes. Small gaps during singing are common
                 * under WiFi reorder; fading each one makes music pump/stutter. */
                if (packet->sequence_gap && packet->sequence_huge_gap) {
                    tts_fade_in_next_frame_ = true;
                    ESP_LOGW(TAG, "Smooth large UDP sequence gap with fade: seq=%lu missing=%lu",
                             static_cast<unsigned long>(packet->sequence),
                             static_cast<unsigned long>(packet->sequence_gap_count));
                } else if (packet->sequence_gap) {
                    ESP_LOGD(TAG, "UDP sequence gap without fade: seq=%lu missing=%lu",
                             static_cast<unsigned long>(packet->sequence),
                             static_cast<unsigned long>(packet->sequence_gap_count));
                }
                // Opus packets may contain up to 120 ms of audio regardless of
                // the nominal server frame duration.
                task->pcm.resize(static_cast<size_t>(decoder_sample_rate_) *
                                 kMaxOpusFrameDurationMs / 1000);
                esp_audio_dec_in_raw_t raw = {
                    .buffer = (uint8_t *)(packet->payload.data()),
                    .len = (uint32_t)(packet->payload.size()),
                    .consumed = 0,
                    .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE,
                };
                esp_audio_dec_out_frame_t out_frame = {
                    .buffer = (uint8_t *)(task->pcm.data()),
                    .len = (uint32_t)(task->pcm.size() * sizeof(int16_t)),
                    .decoded_size = 0,
                };
                esp_audio_dec_info_t dec_info = {};
                std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
                if (stream_generation != decode_stream_generation_.load()) {
                    decoder_lock.unlock();
                    ESP_LOGI(TAG, "Drop stale Opus packet before decode after stream reset");
                    lock.lock();
                    continue;
                }
                auto ret = esp_opus_dec_decode(opus_decoder_, &raw, &out_frame, &dec_info);
                decoder_lock.unlock();
                if (ret == ESP_AUDIO_ERR_OK &&
                    out_frame.decoded_size > 0 &&
                    out_frame.decoded_size <= task->pcm.size() * sizeof(int16_t) &&
                    raw.consumed > 0 &&
                    raw.consumed <= packet->payload.size()) {
                    task->pcm.resize(out_frame.decoded_size / sizeof(int16_t));
                    task->fade_in = tts_fade_in_next_frame_;
                    tts_fade_in_next_frame_ = false;
                    if (decoder_sample_rate_ != codec_->output_sample_rate() && output_resampler_ != nullptr) {
                        uint32_t target_size = 0;
                        esp_ae_rate_cvt_get_max_out_sample_num(output_resampler_, task->pcm.size(), &target_size);
                        std::vector<int16_t> resampled(target_size);
                        uint32_t actual_output = target_size;
                        esp_ae_rate_cvt_process(output_resampler_, (esp_ae_sample_t)task->pcm.data(), task->pcm.size(),
                                                (esp_ae_sample_t)resampled.data(), &actual_output);
                        resampled.resize(actual_output);
                        task->pcm = std::move(resampled);
                    }
                    /* 
                    playback_decode_log_count_++;
                    if (playback_decode_log_count_ <= 3 || (playback_decode_log_count_ % 20) == 0) {
                        ESP_LOGI(TAG, "Decoded TTS packet #%lu: opus=%u pcm=%u sr=%d->%d dur=%d",
                                 static_cast<unsigned long>(playback_decode_log_count_),
                                 static_cast<unsigned>(packet->payload.size()),
                                 static_cast<unsigned>(task->pcm.size()),
                                 decoder_sample_rate_,
                                 codec_->output_sample_rate(),
                                 decoder_duration_ms_);
                    }
                    */
                    lock.lock();
                    if (stream_generation == decode_stream_generation_.load()) {
                        audio_playback_queue_.push_back(std::move(task));
                    } else {
                        ESP_LOGI(TAG, "Drop stale decoded Opus packet after stream reset");
                    }
                    audio_queue_cv_.notify_all();
                    debug_statistics_.decode_count++;
                } else {
                    ESP_LOGW(TAG, "Drop malformed Opus packet: ret=%d consumed=%u/%u decoded=%u/%u",
                             ret,
                             static_cast<unsigned>(raw.consumed),
                             static_cast<unsigned>(packet->payload.size()),
                             static_cast<unsigned>(out_frame.decoded_size),
                             static_cast<unsigned>(task->pcm.size() * sizeof(int16_t)));
                    lock.lock();
                }
            } else {
                ESP_LOGE(TAG, "Audio decoder is not configured");
                lock.lock();
            }
            debug_statistics_.decode_count++;
        }
        /* Encode the audio to send queue */
        if (!audio_encode_queue_.empty() && audio_send_queue_.size() < MAX_SEND_PACKETS_IN_QUEUE) {
            auto task = std::move(audio_encode_queue_.front());
            audio_encode_queue_.pop_front();
            audio_queue_cv_.notify_all();
            lock.unlock();

            auto packet = std::make_unique<AudioStreamPacket>();
            packet->frame_duration = OPUS_FRAME_DURATION_MS;
            packet->sample_rate = 16000;
            packet->timestamp = task->timestamp;

            if (opus_encoder_ != nullptr && task->pcm.size() == encoder_frame_size_) {
                std::vector<uint8_t> buf(encoder_outbuf_size_);
                esp_audio_enc_in_frame_t in = {
                    .buffer = (uint8_t *)(task->pcm.data()),
                    .len = (uint32_t)(encoder_frame_size_ * sizeof(int16_t)),
                };
                esp_audio_enc_out_frame_t out = {
                    .buffer = buf.data(),
                    .len = (uint32_t)encoder_outbuf_size_,
                    .encoded_bytes = 0,
                };
                auto ret = esp_opus_enc_process(opus_encoder_, &in, &out);
                if (ret == ESP_AUDIO_ERR_OK) {
                    packet->payload.assign(buf.data(), buf.data() + out.encoded_bytes);

                    if (task->type == kAudioTaskTypeEncodeToSendQueue) {
                        {
                            std::lock_guard<std::mutex> lock2(audio_queue_mutex_);
                            if (audio_send_queue_.size() >= MAX_SEND_PACKETS_IN_QUEUE) {
                                audio_send_queue_.pop_front();
                            }
                            audio_send_queue_.push_back(std::move(packet));
                        }
                        std::function<void(void)> callback;
                        {
                            std::lock_guard<std::mutex> lock(callbacks_mutex_);
                            callback = callbacks_.on_send_queue_available;
                        }
                        if (callback) {
                            callback();
                        }
                    } else if (task->type == kAudioTaskTypeEncodeToTestingQueue) {
                        std::lock_guard<std::mutex> lock2(audio_queue_mutex_);
                        audio_testing_queue_.push_back(std::move(packet));
                    }
                    debug_statistics_.encode_count++;
                } else {
                    ESP_LOGE(TAG, "Failed to encode audio, error code: %d", ret);
                }
            } else {
                ESP_LOGE(TAG, "Failed to encode audio: encoder not configured or invalid frame size (got %u, expected %u)",
                         task->pcm.size(), encoder_frame_size_);
            }
            lock.lock();
        }

        taskYIELD();
    }

    ESP_LOGW(TAG, "Opus codec task stopped");
}

bool AudioService::SetDecodeSampleRate(int sample_rate, int frame_duration) {
    if (!IsSupportedOpusSampleRate(sample_rate) ||
        !IsSupportedOpusFrameDuration(frame_duration)) {
        ESP_LOGW(TAG, "Unsupported Opus format: rate=%d duration=%d", sample_rate, frame_duration);
        return false;
    }
    if (decoder_sample_rate_ == sample_rate && decoder_duration_ms_ == frame_duration) {
        return opus_decoder_ != nullptr;
    }
    std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
    if (opus_decoder_ != nullptr) {
        esp_opus_dec_close(opus_decoder_);
        opus_decoder_ = nullptr;
    }
    esp_opus_dec_cfg_t opus_dec_cfg = OPUS_DEC_CFG(sample_rate, frame_duration);
    auto ret = esp_opus_dec_open(&opus_dec_cfg, sizeof(esp_opus_dec_cfg_t), &opus_decoder_);
    if (opus_decoder_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create audio decoder, error code: %d", ret);
        return false;
    }
    decoder_sample_rate_ = sample_rate;
    decoder_duration_ms_ = frame_duration;
    decoder_frame_size_ = decoder_sample_rate_ / 1000 * frame_duration;

    auto codec = Board::GetInstance().GetAudioCodec();
    if (decoder_sample_rate_ != codec->output_sample_rate()) {
        ESP_LOGI(TAG, "Resampling audio from %d to %d", decoder_sample_rate_, codec->output_sample_rate());
        if (output_resampler_ != nullptr) {
            esp_ae_rate_cvt_close(output_resampler_);
            output_resampler_ = nullptr;
        }
        esp_ae_rate_cvt_cfg_t output_resampler_cfg = RATE_CVT_CFG(
            decoder_sample_rate_, codec->output_sample_rate(), ESP_AUDIO_MONO);
        auto resampler_ret = esp_ae_rate_cvt_open(&output_resampler_cfg, &output_resampler_);
        if (output_resampler_ == nullptr) {
            ESP_LOGE(TAG, "Failed to create output resampler, error code: %d", resampler_ret);
        }
    }
    return true;
}

bool AudioService::IsEncodePathBusy() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return audio_encode_queue_.size() >= MAX_ENCODE_TASKS_IN_QUEUE ||
           audio_send_queue_.size() >= MAX_SEND_PACKETS_IN_QUEUE;
}

void AudioService::PushTaskToEncodeQueue(AudioTaskType type, std::vector<int16_t>&& pcm, bool wait) {
    auto task = std::make_unique<AudioTask>();
    task->type = type;
    task->pcm = std::move(pcm);
    /* Push the task to the encode queue */
    std::unique_lock<std::mutex> lock(audio_queue_mutex_);

    /* If the task is to send queue, we need to set the timestamp */
    if (type == kAudioTaskTypeEncodeToSendQueue && !timestamp_queue_.empty()) {
        if (timestamp_queue_.size() <= MAX_TIMESTAMPS_IN_QUEUE) {
            task->timestamp = timestamp_queue_.front();
        } else {
            ESP_LOGW(TAG, "Timestamp queue (%u) is full, dropping timestamp", timestamp_queue_.size());
        }
        timestamp_queue_.pop_front();
    }

    if (audio_encode_queue_.size() >= MAX_ENCODE_TASKS_IN_QUEUE) {
        if (wait) {
            audio_queue_cv_.wait(lock, [this]() {
                return service_stopped_ || audio_encode_queue_.size() < MAX_ENCODE_TASKS_IN_QUEUE;
            });
            if (service_stopped_) {
                return;
            }
        } else {
            audio_encode_queue_.pop_front();
            static int drop_log_count = 0;
            if ((++drop_log_count % 50) == 1) {
                ESP_LOGW(TAG, "Encode queue full, drop oldest PCM frame (encode=%u send=%u)",
                         (unsigned)audio_encode_queue_.size(),
                         (unsigned)audio_send_queue_.size());
            }
        }
    }
    audio_encode_queue_.push_back(std::move(task));
    audio_queue_cv_.notify_all();
}

bool AudioService::PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket> packet, bool wait) {
    if (packet == nullptr ||
        packet->payload.empty() ||
        packet->payload.size() > kMaxOpusPacketBytes ||
        !IsSupportedOpusSampleRate(packet->sample_rate) ||
        !IsSupportedOpusFrameDuration(packet->frame_duration)) {
        ESP_LOGW(TAG, "Reject invalid decode packet: bytes=%u rate=%d duration=%d",
                 packet == nullptr ? 0U : static_cast<unsigned>(packet->payload.size()),
                 packet == nullptr ? 0 : packet->sample_rate,
                 packet == nullptr ? 0 : packet->frame_duration);
        return false;
    }
    std::unique_lock<std::mutex> lock(audio_queue_mutex_);
    if (audio_decode_queue_.size() >= MAX_DECODE_PACKETS_IN_QUEUE) {
        if (wait) {
            audio_queue_cv_.wait(lock, [this]() { return audio_decode_queue_.size() < MAX_DECODE_PACKETS_IN_QUEUE; });
        } else {
            /* Prefer dropping the oldest frame over rejecting the newest — live
             * singing/reorder flushes otherwise skip ahead with holes. */
            audio_decode_queue_.pop_front();
            static uint32_t drop_oldest_log = 0;
            drop_oldest_log++;
            if (drop_oldest_log <= 3 || (drop_oldest_log % 25) == 0) {
                ESP_LOGW(TAG, "Decode queue full, drop oldest (count=%lu pending=%u)",
                         static_cast<unsigned long>(drop_oldest_log),
                         static_cast<unsigned>(audio_decode_queue_.size()));
            }
        }
    }
    audio_decode_queue_.push_back(std::move(packet));
    audio_queue_cv_.notify_all();
    return true;
}

std::unique_ptr<AudioStreamPacket> AudioService::PopPacketFromSendQueue() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (audio_send_queue_.empty()) {
        return nullptr;
    }
    auto packet = std::move(audio_send_queue_.front());
    audio_send_queue_.pop_front();
    audio_queue_cv_.notify_all();
    return packet;
}

size_t AudioService::GetUplinkQueuePacketCount() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return audio_send_queue_.size() + audio_encode_queue_.size();
}

void AudioService::BeginTtsStream()
{
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    ++decode_stream_generation_;
    transient_playback_volume_.store(-1);
    audio_decode_queue_.clear();
    audio_playback_queue_.clear();
    sound_effect_prebuffer_pending_ = false;
    if (opus_decoder_ != nullptr) {
        std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
        esp_opus_dec_reset(opus_decoder_);
    }
    if (codec_ != nullptr) {
        codec_->FadeOutOutputQueue(kTtsFadeOutMs);
    }
    tts_prebuffer_pending_ = true;
    tts_fade_in_total_samples_ = 0;
    tts_fade_in_samples_remaining_ = 0;
    tts_fade_in_next_frame_ = true;
    sound_effect_prebuffer_pending_ = false;
    audio_queue_cv_.notify_all();
}

void AudioService::EncodeWakeWord() {
    if (wake_word_) {
        wake_word_->EncodeWakeWordData();
    }
}

const std::string& AudioService::GetLastWakeWord() const {
    return wake_word_->GetLastDetectedWakeWord();
}

std::unique_ptr<AudioStreamPacket> AudioService::PopWakeWordPacket() {
    auto packet = std::make_unique<AudioStreamPacket>();
    std::vector<uint8_t> opus;
    if (wake_word_->GetWakeWordOpus(opus)) {
        packet->payload.assign(opus.begin(), opus.end());
        return packet;
    }
    return nullptr;
}

void AudioService::EnableWakeWordDetection(bool enable) {
    if (!wake_word_) {
        return;
    }

    if (enable && Board::GetInstance().IsPowerOffInProgress()) {
        ESP_LOGW(TAG, "Skip enabling wake word: power-off in progress");
        return;
    }

    ESP_LOGD(TAG, "%s wake word detection", enable ? "Enabling" : "Disabling");
    if (enable) {
#if CONFIG_USE_AUDIO_PROCESSOR
        if (auto* afe_processor = dynamic_cast<AfeAudioProcessor*>(audio_processor_.get());
            afe_processor != nullptr && afe_processor->IsDeinitializePending() &&
            !afe_processor->Deinitialize()) {
            ESP_LOGW(TAG, "WakeNet start deferred: voice-processing AFE is still draining");
            return;
        }
#endif
        if (!wake_word_initialized_) {
            if (!wake_word_->Initialize(codec_, models_list_)) {
                ESP_LOGE(TAG, "Failed to initialize wake word");
                return;
            }
            wake_word_initialized_ = true;
        }
        // Reset input resampler to clear cached data from previous mode (e.g. AudioProcessor)
        // This prevents buffer overflow when switching between different feed sizes
        {
            std::lock_guard<std::mutex> lock(input_resampler_mutex_);
            if (input_resampler_ != nullptr) {
                esp_ae_rate_cvt_reset(input_resampler_);
            }
        }
        if (!codec_->input_enabled()) {
            codec_->EnableInput(true);
        }
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
        if (auto* box_codec = dynamic_cast<BoxAudioCodec*>(codec_); box_codec != nullptr) {
            const int probe_samples = wake_word_ != nullptr ? wake_word_->GetFeedSize() : 3072;
            if (!box_codec->EnsureInputStreamReady(probe_samples)) {
                ESP_LOGE(TAG, "Wake word not started: input stream is unavailable");
                return;
            }
        }
#endif
        audio_input_need_warmup_ = true;
        wake_word_->Start();
        xEventGroupSetBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
    } else {
        // Stop the producer first so no new Feed() can race AFE shutdown.
        xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
        /* Destroy AFE so wake + VC never keep two instances resident. */
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4
        if (auto* afe_wake = dynamic_cast<AfeWakeWord*>(wake_word_.get())) {
            if (!afe_wake->Deinitialize()) {
                ESP_LOGW(TAG, "WakeNet AFE release deferred until fetch exits");
            }
        } else {
            wake_word_->Stop();
        }
#else
        wake_word_->Stop();
#endif
        wake_word_initialized_ = false;
    }
}

void AudioService::EnableVoiceProcessing(bool enable) {
    ESP_LOGD(TAG, "%s voice processing", enable ? "Enabling" : "Disabling");
    if (audio_processor_ == nullptr) {
        ESP_LOGW(TAG, "Voice processing unavailable: audio processor not initialized");
        return;
    }
    if (enable) {
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4
        if (auto* afe_wake = dynamic_cast<AfeWakeWord*>(wake_word_.get());
            afe_wake != nullptr && afe_wake->IsDeinitializePending() &&
            !afe_wake->Deinitialize()) {
            ESP_LOGW(TAG, "Voice processing start deferred: WakeNet AFE is still draining");
            return;
        }
#endif
        if (!audio_processor_initialized_) {
            audio_processor_->Initialize(codec_, OPUS_FRAME_DURATION_MS, models_list_);
#if CONFIG_USE_AUDIO_PROCESSOR
            if (auto* afe_processor = dynamic_cast<AfeAudioProcessor*>(audio_processor_.get());
                afe_processor != nullptr && !afe_processor->IsInitialized()) {
                ESP_LOGE(TAG, "Voice processing AFE is not ready after initialization");
                return;
            }
#endif
            audio_processor_initialized_ = true;
        }
        if (!codec_->input_enabled()) {
            codec_->EnableInput(true);
            if (!codec_->input_enabled()) {
                ESP_LOGW(TAG, "Voice processing not started: input device is disabled");
                return;
            }
        }
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
        if (auto* box_codec = dynamic_cast<BoxAudioCodec*>(codec_); box_codec != nullptr) {
            const int probe_samples = audio_processor_ != nullptr ? static_cast<int>(audio_processor_->GetFeedSize()) : 3072;
            if (!box_codec->EnsureInputStreamReady(probe_samples)) {
                ESP_LOGE(TAG, "Voice processing not started: input stream is unavailable");
                return;
            }
        }
#endif

        /* We should make sure no audio is playing */
        ResetDecoder();
        audio_input_need_warmup_ = true;
        // Reset input resampler to clear cached data from previous mode (e.g. WakeWord)
        // This prevents buffer overflow when switching between different feed sizes
        {
            std::lock_guard<std::mutex> lock(input_resampler_mutex_);
            if (input_resampler_ != nullptr) {
                esp_ae_rate_cvt_reset(input_resampler_);
            }
        }
        audio_processor_->Start();
        if (!audio_processor_->IsRunning()) {
            ESP_LOGE(TAG, "Voice processing failed to enter running state");
            return;
        }
        xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_PROCESSOR_RUNNING);
    } else {
        // Stop the producer first so no new Feed() can race AFE shutdown.
        xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_PROCESSOR_RUNNING);
        /* Free VC/AEC AFE while idle/wake so internal SRAM is not dual-resident. */
#if CONFIG_USE_AUDIO_PROCESSOR
        if (auto* afe_processor = dynamic_cast<AfeAudioProcessor*>(audio_processor_.get())) {
            if (!afe_processor->Deinitialize()) {
                ESP_LOGW(TAG, "Voice-processing AFE release deferred until fetch exits");
            }
        } else {
            audio_processor_->Stop();
        }
#else
        audio_processor_->Stop();
#endif
        audio_processor_initialized_ = false;
    }
}

void AudioService::EnableAudioTesting(bool enable) {
    ESP_LOGI(TAG, "%s audio testing", enable ? "Enabling" : "Disabling");
    if (enable) {
        xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING);
    } else {
        xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING);
        /* Copy audio_testing_queue_ to audio_decode_queue_ */
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        audio_decode_queue_ = std::move(audio_testing_queue_);
        audio_queue_cv_.notify_all();
    }
}

void AudioService::EnableDeviceAec(bool enable) {
    ESP_LOGI(TAG, "%s device AEC", enable ? "Enabling" : "Disabling");
    if (audio_processor_ == nullptr) {
        ESP_LOGW(TAG, "EnableDeviceAec skipped: no audio processor");
        return;
    }
    if (!audio_processor_initialized_) {
        audio_processor_->Initialize(codec_, OPUS_FRAME_DURATION_MS, models_list_);
#if CONFIG_USE_AUDIO_PROCESSOR
        if (auto* afe_processor = dynamic_cast<AfeAudioProcessor*>(audio_processor_.get());
            afe_processor != nullptr && !afe_processor->IsInitialized()) {
            ESP_LOGE(TAG, "Device AEC unavailable: voice-processing AFE initialization failed");
            return;
        }
#endif
        audio_processor_initialized_ = true;
    }

    audio_processor_->EnableDeviceAec(enable);
}

#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
bool AudioService::SyncVocatCaptureProfile(bool doa_enabled) {
    if (!IsCapturePipelineReady() || codec_ == nullptr) {
        return false;
    }
    const bool want_reference = !doa_enabled;
    if (codec_->input_reference() == want_reference && codec_->input_channels() == 2) {
        return false;
    }
    ESP_LOGI(TAG, "Sync capture profile: doa=%d (was input_ref=%d)",
             doa_enabled ? 1 : 0, codec_->input_reference() ? 1 : 0);
    ReconfigureCaptureProfile(doa_enabled);
    return true;
}

void AudioService::ForceReinitializeWakeWordIfRunning() {
    if (wake_word_ == nullptr || !IsWakeWordRunning()) {
        return;
    }
    EnableWakeWordDetection(false);
    EnableWakeWordDetection(true);
}

void AudioService::ApplyVocatDeviceAec(bool enable) {
#if CONFIG_USE_DEVICE_AEC
    if (auto* afe_processor = dynamic_cast<AfeAudioProcessor*>(audio_processor_.get())) {
        afe_processor->SetDeviceAecWanted(enable);
    }
    if (!enable) {
        if (audio_processor_initialized_) {
            audio_processor_->EnableDeviceAec(false);
        }
        return;
    }
    if (enable && codec_ != nullptr && !codec_->input_reference()) {
        ESP_LOGW(TAG, "Device AEC requires mic+reference capture profile");
        return;
    }
    if (audio_processor_initialized_) {
        audio_processor_->EnableDeviceAec(true);
    }
    if (!audio_processor_initialized_) {
        ESP_LOGI(TAG, "Deferring device AEC enable until voice processing starts");
    }
#else
    if (enable) {
        ESP_LOGW(TAG, "Device AEC requested but CONFIG_USE_DEVICE_AEC is disabled");
    }
#endif
}
#endif

void AudioService::SetCallbacks(AudioServiceCallbacks& callbacks) {
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    callbacks_ = callbacks;
}

void AudioService::PlaySound(const std::string_view& ogg) {
    PlaySound(ogg, -1);
}

void AudioService::PlaySound(const std::string_view& ogg, int transient_volume) {
    if (ogg.empty()) {
        return;
    }
    if (!codec_->output_enabled()) {
        esp_timer_stop(audio_power_timer_);
        esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
        codec_->EnableOutput(true);
    }

    const bool use_transient_volume = transient_volume >= 0 && transient_volume <= 100;
    if (use_transient_volume) {
        ESP_LOGI(TAG, "Set transient playback volume to %d", transient_volume);
        transient_playback_volume_.store(transient_volume);
        {
            std::lock_guard<std::mutex> lock(audio_queue_mutex_);
            audio_decode_queue_.clear();
            audio_playback_queue_.clear();
            tts_prebuffer_pending_ = false;
            sound_effect_prebuffer_pending_ = true;
            tts_fade_in_total_samples_ = 0;
            tts_fade_in_samples_remaining_ = 0;
            tts_fade_in_next_frame_ = false;
        }
        audio_queue_cv_.notify_all();
    }

    const auto* buf = reinterpret_cast<const uint8_t*>(ogg.data());
    size_t size = ogg.size();

    auto demuxer = std::make_unique<OggDemuxer>();
    demuxer->OnDemuxerFinished([this, use_transient_volume](const uint8_t* data, int sample_rate, size_t size){
        auto packet = std::make_unique<AudioStreamPacket>();
        packet->sample_rate = sample_rate;
        packet->frame_duration = 60;
        packet->sound_effect = use_transient_volume;
        packet->payload.resize(size);
        std::memcpy(packet->payload.data(), data, size);
        PushPacketToDecodeQueue(std::move(packet), true);
    });
    demuxer->Reset();
    demuxer->Process(buf, size);

    if (use_transient_volume) {
        WaitForPlaybackQueueEmpty(6000);
        vTaskDelay(pdMS_TO_TICKS(200));
        transient_playback_volume_.store(-1);
        ESP_LOGI(TAG, "Clear transient playback volume");
    }
}

bool AudioService::IsIdle() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    const bool codec_idle = codec_ == nullptr || codec_->IsOutputQueueIdle();
    return audio_encode_queue_.empty() && audio_decode_queue_.empty() && audio_playback_queue_.empty() &&
           !audio_output_active_ && audio_testing_queue_.empty() && codec_idle;
}

void AudioService::WaitForPlaybackQueueEmpty() {
    std::unique_lock<std::mutex> lock(audio_queue_mutex_);
    while (!service_stopped_) {
        const bool codec_idle = codec_ == nullptr || codec_->IsOutputQueueIdle();
        if (audio_decode_queue_.empty() && audio_playback_queue_.empty() && !audio_output_active_ && codec_idle) {
            break;
        }
        audio_queue_cv_.wait_for(lock, std::chrono::milliseconds(20));
    }
}

bool AudioService::WaitForPlaybackQueueEmpty(uint32_t timeout_ms) {
    std::unique_lock<std::mutex> lock(audio_queue_mutex_);
    return audio_queue_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [this]() {
        const bool codec_idle = codec_ == nullptr || codec_->IsOutputQueueIdle();
        return service_stopped_ || (audio_decode_queue_.empty() && audio_playback_queue_.empty() &&
                                    !audio_output_active_ && codec_idle);
    });
}

void AudioService::ResetDecoder() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    ++decode_stream_generation_;
    std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
    if (opus_decoder_ != nullptr) {
        esp_opus_dec_reset(opus_decoder_);
    }
    decoder_lock.unlock();
    timestamp_queue_.clear();
    audio_decode_queue_.clear();
    audio_playback_queue_.clear();
    audio_testing_queue_.clear();
    decode_enqueue_log_count_ = 0;
    playback_decode_log_count_ = 0;
    playback_output_log_count_ = 0;
    tts_fade_in_total_samples_ = 0;
    tts_fade_in_samples_remaining_ = 0;
    tts_fade_in_next_frame_ = true;
    tts_prebuffer_pending_ = true;
    sound_effect_prebuffer_pending_ = false;
    if (codec_ != nullptr) {
        // Ramp the already-queued PCM down to silence instead of hard-cutting,
        // so the 7018 does not click on an abrupt end-of-stream transition.
        codec_->FadeOutOutputQueue(kTtsFadeOutMs);
    }
    audio_queue_cv_.notify_all();
}

void AudioService::ClearUplinkQueues(bool log) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    audio_encode_queue_.clear();
    audio_send_queue_.clear();
    timestamp_queue_.clear();
    audio_queue_cv_.notify_all();
    if (log) {
        // ESP_LOGI(TAG, "Uplink encode/send queues cleared");
    }
}

void AudioService::CheckAndUpdateAudioPowerState() {
    auto now = std::chrono::steady_clock::now();
    auto input_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_input_time_).count();
    auto output_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_output_time_).count();
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
    // VoCat uses an ES7210 TDM mic path. Powering the input down during the long
    // boot/network phase can leave the codec opened later with no RX samples.
    (void)input_elapsed;
#else
    if (input_elapsed > AUDIO_POWER_TIMEOUT_MS && codec_->input_enabled()) {
        if (!IsWakeWordRunning() && !IsAudioProcessorRunning()) {
            codec_->EnableInput(false);
        }
    }
#endif
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
    // VoCat TDM mic needs I2S TX clock; keep DAC path up across input power-save.
    (void)output_elapsed;
#else
    if (output_elapsed > AUDIO_POWER_TIMEOUT_MS && codec_->output_enabled()) {
        // Keep TX clock when duplex RX is active; otherwise RX may stall on some boards.
        if (!(codec_->duplex() && codec_->input_enabled())) {
            codec_->EnableOutput(false);
        }
    }
#endif
    if (!codec_->input_enabled() && !codec_->output_enabled()) {
        esp_timer_stop(audio_power_timer_);
    }
}

void AudioService::SetModelsList(srmodel_list_t* models_list) {
    models_list_ = models_list;

#if CONFIG_WAKE_WORD_DISABLED
    // Even if WakeNet models exist in srmodels.bin, honor the Kconfig choice and
    // fully disable wake word to avoid running incompatible model code at runtime.
    wake_word_ = nullptr;
#else
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4
    if (esp_srmodel_filter(models_list_, ESP_MN_PREFIX, NULL) != nullptr) {
        wake_word_ = std::make_unique<CustomWakeWord>();
    } else if (esp_srmodel_filter(models_list_, ESP_WN_PREFIX, NULL) != nullptr) {
        wake_word_ = std::make_unique<AfeWakeWord>();
    } else {
        wake_word_ = nullptr;
    }
#else
    if (esp_srmodel_filter(models_list_, ESP_WN_PREFIX, NULL) != nullptr) {
        wake_word_ = std::make_unique<EspWakeWord>();
    } else {
        wake_word_ = nullptr;
    }
#endif
#endif

    if (wake_word_) {
        wake_word_->OnWakeWordDetected([this](const std::string& wake_word) {
            std::function<void(const std::string&)> callback;
            {
                std::lock_guard<std::mutex> lock(callbacks_mutex_);
                callback = callbacks_.on_wake_word_detected;
            }
            if (callback) {
                callback(wake_word);
            }
        });

        Board& board = Board::GetInstance();
        board.SetAfeDataProcessCallback([](const int16_t* audio_data, size_t total_bytes) {
            (void)audio_data;
            (void)total_bytes;
        });
        board.SetVadStateChangeCallback([](bool speaking) {
            (void)speaking;
        });
        board.SetAudioDataProcessedCallback([](const int16_t* audio_data, size_t bytes_per_channel, size_t channels) {
            (void)audio_data;
            (void)bytes_per_channel;
            (void)channels;
        });
    }
}

void AudioService::SetAfeDataProcessedCallback(std::function<void(const int16_t* audio_data, size_t total_bytes)> callback) {
    (void)callback;
    ESP_LOGD(TAG, "AFE data processed callback ignored (not supported by current wake word)");
}

void AudioService::SetVadStateChangeCallback(std::function<void(bool speaking)> callback) {
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4
    if (audio_processor_ != nullptr) {
        AfeAudioProcessor* afe_processor = dynamic_cast<AfeAudioProcessor*>(audio_processor_.get());
        if (afe_processor != nullptr) {
            afe_processor->OnVadStateChange([this, callback](bool speaking) {
                voice_detected_ = speaking;
                if (callback) {
                    callback(speaking);
                }
                std::function<void(bool)> service_callback;
                {
                    std::lock_guard<std::mutex> lock(callbacks_mutex_);
                    service_callback = callbacks_.on_vad_change;
                }
                if (service_callback) {
                    service_callback(speaking);
                }
            });
            // ESP_LOGI(TAG, "VAD state change callback registered in AfeAudioProcessor");
        }
    }
#endif
}

void AudioService::SetAudioDataProcessedCallback(std::function<void(const int16_t* audio_data, size_t bytes_per_channel, size_t channels)> callback) {
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    callbacks_.on_audio_data_processed = callback;
    // ESP_LOGI(TAG, "Audio data processed callback registered");
}

void AudioService::ReleaseResourcesForBlufiProvisioning() {
    EnableWakeWordDetection(false);
    EnableVoiceProcessing(false);
    vTaskDelay(pdMS_TO_TICKS(60));
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4
    if (auto* afe_wake = dynamic_cast<AfeWakeWord*>(wake_word_.get());
        afe_wake != nullptr && afe_wake->IsDeinitializePending() && !afe_wake->Deinitialize()) {
        ESP_LOGW(TAG, "WakeNet AFE is still draining during BLUFI resource release");
    }
#endif
#if CONFIG_USE_AUDIO_PROCESSOR
    if (auto* afe_processor = dynamic_cast<AfeAudioProcessor*>(audio_processor_.get());
        afe_processor != nullptr && afe_processor->IsDeinitializePending() && !afe_processor->Deinitialize()) {
        ESP_LOGW(TAG, "Voice-processing AFE is still draining during BLUFI resource release");
    }
#endif
    wake_word_initialized_ = false;
    audio_processor_initialized_ = false;
    ESP_LOGI(TAG, "Released audio resources for BLUFI provisioning");
}

void AudioService::ReconfigureCaptureProfile(bool doa_capture) {
    if (!IsCapturePipelineReady()) {
        ESP_LOGW(TAG, "ReconfigureCaptureProfile skipped: audio pipeline not ready");
        return;
    }

    const bool wake_was_on = IsWakeWordRunning();
    const bool voice_was_on = IsAudioProcessorRunning();

    EnableWakeWordDetection(false);
    EnableVoiceProcessing(false);
    // AudioInputTask may already be inside ReadAudioData()/codec->Read().
    // Give it a short window to observe the stopped event bits before closing
    // and reopening the codec input device.
    vTaskDelay(pdMS_TO_TICKS(60));

    bool afe_release_ready = true;
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4
    if (auto* afe_wake = dynamic_cast<AfeWakeWord*>(wake_word_.get());
        afe_wake != nullptr && afe_wake->IsDeinitializePending()) {
        afe_release_ready = afe_wake->Deinitialize() && afe_release_ready;
    }
#endif
#if CONFIG_USE_AUDIO_PROCESSOR
    if (auto* afe_processor = dynamic_cast<AfeAudioProcessor*>(audio_processor_.get());
        afe_processor != nullptr && afe_processor->IsDeinitializePending()) {
        afe_release_ready = afe_processor->Deinitialize() && afe_release_ready;
    }
#endif
    if (!afe_release_ready) {
        ESP_LOGE(TAG, "Capture profile switch deferred: an AFE fetch is still active");
        return;
    }

    if (auto* box_codec = dynamic_cast<BoxAudioCodec*>(codec_)) {
        box_codec->SetDoaCaptureMode(doa_capture);
    } else if (codec_ != nullptr) {
        ESP_LOGW(TAG, "ReconfigureCaptureProfile: codec is not BoxAudioCodec");
    }

    wake_word_initialized_ = false;
    audio_processor_initialized_ = false;

    {
        std::lock_guard<std::mutex> lock(input_resampler_mutex_);
        if (input_resampler_ != nullptr) {
            esp_ae_rate_cvt_reset(input_resampler_);
        }
        if (reference_resampler_ != nullptr) {
            esp_ae_rate_cvt_reset(reference_resampler_);
        }
    }

    ESP_LOGI(TAG, "Audio capture profile switched to %s", doa_capture ? "DOA dual-mic" : "AEC mic+ref");

    if (voice_was_on) {
        EnableVoiceProcessing(true);
    }
    if (wake_was_on) {
        EnableWakeWordDetection(true);
    }
}

bool AudioService::IsAfeWakeWord() {
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4
    return wake_word_ != nullptr && dynamic_cast<AfeWakeWord*>(wake_word_.get()) != nullptr;
#else
    return false;
#endif
}

void AudioService::UpdateOutputTimestamp() {
    last_output_time_ = std::chrono::steady_clock::now();
}
