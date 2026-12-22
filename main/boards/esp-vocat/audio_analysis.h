#ifndef AUDIO_ANALYSIS_H
#define AUDIO_ANALYSIS_H

#include "audio_doa_app.h"
#include "device_state.h"
#include "vocat_doa_types.h"

#include <mutex>

class AudioAnalysis {
public:
    AudioAnalysis();
    ~AudioAnalysis();

    bool Initialize();
    /** Destroy DOA app (task + buffers) to reclaim SRAM for BLUFI. */
    void ReleaseResources();

    void SetAfeDataProcessCallback();
    void SetVadStateChangeCallback();
    void SetAudioDataProcessedCallback();
    void ClearCallbacks();

    void SetMode(AudioAnalysisMode mode);
    AudioAnalysisMode GetMode() const;

private:
    AudioAnalysisMode mode_ = AudioAnalysisMode::DISABLED;
    audio_doa_app_handle_t doa_app_handle_ = nullptr;
    mutable std::mutex mutex_;

    static void DoaTrackerResultCallback(float angle, void *ctx);

    bool InitializeLocked();
    void ResetTrackingLocked();
    bool TakeFinalAngleLocked(float& angle);
    void OnDoaTrackerResult(float angle);
    void OnAfeDataProcessed(const int16_t* audio_data, size_t total_bytes);
    void OnVadStateChange(bool speaking);
    void OnAudioDataProcessed(const int16_t* audio_data, size_t bytes_per_channel, size_t channels);

    bool has_sent_angle_ = false;
    bool is_speaking_ = false;
    float angle_sum_ = 0.0f;
    int angle_count_ = 0;
    int64_t speaking_start_time_ = 0;
    float pending_angle_ = 0.0f;
    bool has_pending_angle_ = false;
};

#endif // AUDIO_ANALYSIS_H
