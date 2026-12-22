#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

struct _lv_timer_t;
typedef struct _lv_timer_t lv_timer_t;

namespace vocat {

struct VocatEafPlayback {
    bool loop = true;
    int fps = 20;
};

/** Playback metadata aligned with 360_360/emote.json. */
VocatEafPlayback VocatEafPlaybackForFile(const char* eaf_file);

/** Decode EAF animation frames from mmap assets for LVGL RGB565 display. */
class VocatEafPlayer {
public:
    using FrameReadyCallback = std::function<void()>;

    VocatEafPlayer() = default;
    ~VocatEafPlayer();

    VocatEafPlayer(const VocatEafPlayer&) = delete;
    VocatEafPlayer& operator=(const VocatEafPlayer&) = delete;

    bool Open(const uint8_t* mmap_data, size_t data_size, bool swap_bytes = false);
    void Close();
    bool IsOpen() const { return handle_ != nullptr; }

    void ConfigurePlayback(bool loop, int fps);
    bool GetFrameSize(int& width, int& height) const;

    bool DecodeCurrentFrame(uint16_t* rgb565, size_t bytes) const;
    void AdvanceFrame();
    bool IsSpriteFrame(int frame_index) const;

    void SetFrameCallback(FrameReadyCallback callback);
    void Start();
    void Stop();
    bool IsPlaying() const { return playing_; }

    int CurrentFrame() const { return current_frame_; }
    int TotalFrames() const { return total_frames_; }
    int LastSpriteFrame() const { return last_sprite_frame_; }

private:
    static void OnTimer(lv_timer_t* timer);
    void OnTimerLocked();
    int FindNextSpriteFrame(int from_exclusive) const;
    int FindFirstSpriteFrame() const;

    void* handle_ = nullptr;
    int total_frames_ = 0;
    int last_sprite_frame_ = 0;
    int current_frame_ = 0;
    int frame_width_ = 0;
    int frame_height_ = 0;
    bool loop_ = true;
    bool swap_bytes_ = false;
    int period_ms_ = 50;
    bool playing_ = false;
    lv_timer_t* timer_ = nullptr;
    FrameReadyCallback frame_callback_;
};

}  // namespace vocat
