#include "vocat_eaf_player.h"

#include <cstring>

#include <esp_log.h>
#include <lvgl.h>

extern "C" {
#include "gfx_eaf_dec.h"
}

#define TAG "VocatEafPlayer"

namespace vocat {

namespace {

bool NamesEqual(const char* a, const char* b)
{
    return a != nullptr && b != nullptr && std::strcmp(a, b) == 0;
}

}  // namespace

VocatEafPlayback VocatEafPlaybackForFile(const char* eaf_file)
{
    VocatEafPlayback meta;
    if (eaf_file == nullptr) {
        return meta;
    }
    if (NamesEqual(eaf_file, "boot.eaf")) {
        meta.loop = true;
        meta.fps = 10;
        return meta;
    }
    if (NamesEqual(eaf_file, "winking.eaf") || NamesEqual(eaf_file, "neutral.eaf")) {
        meta.loop = false;
        meta.fps = 20;
        return meta;
    }
    meta.loop = true;
    meta.fps = 20;
    return meta;
}

VocatEafPlayer::~VocatEafPlayer()
{
    Close();
}

bool VocatEafPlayer::Open(const uint8_t* mmap_data, size_t data_size, bool swap_bytes)
{
    Close();
    if (mmap_data == nullptr || data_size == 0) {
        return false;
    }

    eaf_format_handle_t handle = nullptr;
    if (eaf_init(mmap_data, data_size, &handle) != ESP_OK || handle == nullptr) {
        ESP_LOGE(TAG, "eaf_init failed");
        return false;
    }

    const int frames = eaf_get_total_frames(handle);
    if (frames <= 0) {
        ESP_LOGE(TAG, "EAF has no frames");
        eaf_deinit(handle);
        return false;
    }

    eaf_header_t header{};
    if (eaf_get_frame_info(handle, 0, &header) != EAF_FORMAT_VALID || header.width == 0 || header.height == 0) {
        ESP_LOGE(TAG, "Failed to read EAF frame header");
        eaf_free_header(&header);
        eaf_deinit(handle);
        return false;
    }

    handle_ = handle;
    total_frames_ = frames;
    last_sprite_frame_ = 0;
    for (int i = 0; i < frames; ++i) {
        if (eaf_probe_frame_info(handle, i) == EAF_FORMAT_VALID) {
            last_sprite_frame_ = i;
        }
    }
    current_frame_ = 0;
    frame_width_ = header.width;
    frame_height_ = header.height;
    swap_bytes_ = swap_bytes;
    eaf_free_header(&header);

    // ESP_LOGI(TAG, "Opened EAF %dx%d, %d frames", frame_width_, frame_height_, total_frames_);
    return true;
}

void VocatEafPlayer::Close()
{
    Stop();
    if (handle_ != nullptr) {
        eaf_deinit(static_cast<eaf_format_handle_t>(handle_));
        handle_ = nullptr;
    }
    total_frames_ = 0;
    last_sprite_frame_ = 0;
    current_frame_ = 0;
    frame_width_ = 0;
    frame_height_ = 0;
}

void VocatEafPlayer::ConfigurePlayback(bool loop, int fps)
{
    loop_ = loop;
    period_ms_ = (fps > 0) ? (1000 / fps) : 50;
    if (period_ms_ < 33) {
        period_ms_ = 33;
    }
    if (timer_ != nullptr) {
        lv_timer_set_period(timer_, period_ms_);
    }
}

bool VocatEafPlayer::GetFrameSize(int& width, int& height) const
{
    if (!IsOpen() || frame_width_ <= 0 || frame_height_ <= 0) {
        return false;
    }
    width = frame_width_;
    height = frame_height_;
    return true;
}

bool VocatEafPlayer::DecodeCurrentFrame(uint16_t* rgb565, size_t bytes) const
{
    if (!IsOpen() || rgb565 == nullptr) {
        return false;
    }
    if (eaf_probe_frame_info(static_cast<eaf_format_handle_t>(handle_), current_frame_) != EAF_FORMAT_VALID) {
        ESP_LOGD(TAG, "Skip non-sprite EAF frame %d/%d", current_frame_, total_frames_);
        return false;
    }
    const size_t needed = static_cast<size_t>(frame_width_) * static_cast<size_t>(frame_height_) * 2;
    if (bytes < needed) {
        ESP_LOGE(TAG, "RGB565 buffer too small: need %u, got %u", static_cast<unsigned>(needed),
                 static_cast<unsigned>(bytes));
        return false;
    }

    const esp_err_t err =
        eaf_frame_decode(static_cast<eaf_format_handle_t>(handle_), current_frame_,
                         reinterpret_cast<uint8_t*>(rgb565), needed, swap_bytes_);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "eaf_frame_decode failed on frame %d/%d", current_frame_, total_frames_);
        return false;
    }
    return true;
}

bool VocatEafPlayer::IsSpriteFrame(int frame_index) const
{
    if (!IsOpen() || frame_index < 0 || frame_index >= total_frames_) {
        return false;
    }
    return eaf_probe_frame_info(static_cast<eaf_format_handle_t>(handle_), frame_index) == EAF_FORMAT_VALID;
}

int VocatEafPlayer::FindNextSpriteFrame(int from_exclusive) const
{
    if (!IsOpen() || last_sprite_frame_ < 0) {
        return -1;
    }
    for (int i = from_exclusive + 1; i <= last_sprite_frame_; ++i) {
        if (IsSpriteFrame(i)) {
            return i;
        }
    }
    return -1;
}

int VocatEafPlayer::FindFirstSpriteFrame() const
{
    return FindNextSpriteFrame(-1);
}

void VocatEafPlayer::AdvanceFrame()
{
    if (!IsOpen() || total_frames_ <= 0) {
        return;
    }
    if (last_sprite_frame_ <= 0) {
        current_frame_ = 0;
        return;
    }

    /* Skip _C / invalid slots — spending a tick on them feels like a hitch. */
    const int next = FindNextSpriteFrame(current_frame_);
    if (next >= 0) {
        current_frame_ = next;
        return;
    }

    if (loop_) {
        const int first = FindFirstSpriteFrame();
        current_frame_ = first >= 0 ? first : 0;
    } else {
        const int last = last_sprite_frame_;
        for (int i = last; i >= 0; --i) {
            if (IsSpriteFrame(i)) {
                current_frame_ = i;
                break;
            }
        }
        Stop();
    }
}

void VocatEafPlayer::SetFrameCallback(FrameReadyCallback callback)
{
    frame_callback_ = std::move(callback);
}

void VocatEafPlayer::Start()
{
    if (!IsOpen()) {
        return;
    }
    if (timer_ == nullptr) {
        timer_ = lv_timer_create(&VocatEafPlayer::OnTimer, period_ms_, this);
    }
    if (timer_ == nullptr) {
        return;
    }
    playing_ = true;
    lv_timer_set_period(timer_, period_ms_);
    lv_timer_resume(timer_);
    lv_timer_reset(timer_);
}

void VocatEafPlayer::Stop()
{
    playing_ = false;
    if (timer_ != nullptr) {
        lv_timer_pause(timer_);
    }
}

void VocatEafPlayer::OnTimer(lv_timer_t* timer)
{
    auto* self = static_cast<VocatEafPlayer*>(lv_timer_get_user_data(timer));
    if (self != nullptr) {
        self->OnTimerLocked();
    }
}

void VocatEafPlayer::OnTimerLocked()
{
    if (!playing_ || !frame_callback_) {
        return;
    }
    frame_callback_();
}

}  // namespace vocat
