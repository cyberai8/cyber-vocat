#include "alarm_pcm_player.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

#include <esp_log.h>

#include "audio_codec.h"
#include "board.h"

namespace emote {
namespace {

extern const uint8_t clock_16k_pcm_start[] asm("_binary_clock_16k_s16le_pcm_start");
extern const uint8_t clock_16k_pcm_end[] asm("_binary_clock_16k_s16le_pcm_end");
extern const uint8_t clock_24k_pcm_start[] asm("_binary_clock_24k_s16le_pcm_start");
extern const uint8_t clock_24k_pcm_end[] asm("_binary_clock_24k_s16le_pcm_end");

struct AlarmPcmClip {
    const int16_t* samples = nullptr;
    size_t frames = 0;
    int sample_rate = 0;
};

AlarmPcmClip SelectAlarmPcmClip(int output_sample_rate)
{
    const size_t frames_16k = static_cast<size_t>(clock_16k_pcm_end - clock_16k_pcm_start) / sizeof(int16_t);
    const size_t frames_24k = static_cast<size_t>(clock_24k_pcm_end - clock_24k_pcm_start) / sizeof(int16_t);
    if (std::abs(output_sample_rate - 24000) < std::abs(output_sample_rate - 16000)) {
        return {reinterpret_cast<const int16_t*>(clock_24k_pcm_start), frames_24k, 24000};
    }
    return {reinterpret_cast<const int16_t*>(clock_16k_pcm_start), frames_16k, 16000};
}

}  // namespace

void PlayAlarmClipDirect(const char* log_tag)
{
    if (log_tag == nullptr) {
        log_tag = "AlarmPcm";
    }

    auto* codec = Board::GetInstance().GetAudioCodec();
    if (codec == nullptr) {
        return;
    }
    if (!codec->output_enabled()) {
        codec->EnableOutput(true);
    }

    const int channels = std::max(1, codec->output_channels());
    const int output_sample_rate = std::max(8000, codec->output_sample_rate());
    const AlarmPcmClip clip = SelectAlarmPcmClip(output_sample_rate);
    if (clip.samples == nullptr || clip.frames == 0) {
        ESP_LOGW(log_tag, "Alarm PCM clip is empty");
        return;
    }
    if (clip.sample_rate != output_sample_rate) {
        ESP_LOGW(log_tag, "Alarm PCM sample rate mismatch: clip=%d codec=%d",
                 clip.sample_rate, output_sample_rate);
    }

    std::array<int16_t, 1024> pcm{};
    const int max_frames_per_chunk = static_cast<int>(pcm.size()) / channels;
    const int chunk_frames = std::max(1, std::min(output_sample_rate * 40 / 1000, max_frames_per_chunk));
    size_t frame = 0;
    while (frame < clip.frames) {
        const int frames = static_cast<int>(
            std::min({static_cast<size_t>(chunk_frames), clip.frames - frame,
                      static_cast<size_t>(max_frames_per_chunk)}));
        if (frames <= 0) {
            break;
        }
        if (channels == 1) {
            codec->OutputData(clip.samples + frame, frames);
        } else {
            for (int i = 0; i < frames; ++i) {
                const int16_t sample = clip.samples[frame + static_cast<size_t>(i)];
                for (int ch = 0; ch < channels; ++ch) {
                    pcm[static_cast<size_t>(i * channels + ch)] = sample;
                }
            }
            codec->OutputData(pcm.data(), frames * channels);
        }
        frame += static_cast<size_t>(frames);
    }
}

}  // namespace emote
