#include "brookesia_subpages.h"

#include "brookesia_display.h"
#include "brookesia_page_common.h"
#include "music_cover_default.h"

#include "assets/lang_config.h"
#include "application.h"
#include "audio/audio_codec.h"
#include "board.h"
#include "boards/common/TF_menthod.h"
#include "boards/common/esp32_music.h"
#include "http.h"
#include "jpg/jpeg_to_image.h"
#include "music.h"
#include "network_interface.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <thread>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_pthread.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "draw/lv_draw_buf.h"

#define LODEPNG_NO_COMPILE_CPP
#define LODEPNG_NO_COMPILE_DISK
#define LODEPNG_NO_COMPILE_ALLOCATORS
#include "libs/lodepng/lodepng.h"

namespace vocat {

using namespace brookesia_ui;

namespace {
constexpr std::array<const char*, 4> kMusicVolumeIconNames = {
    "volumeCross", "volumeLow", "volumeMiddle", "volumeHigh",
};
/** Always show the loudest volume glyph as the entry icon. */
constexpr int kMusicVolumeEntryIconIndex = 3;

/** Transport controls (prev / play-pause / next): circle + icon scale together. */
constexpr int kMusicCtrlCircleSize = 44;
constexpr int16_t kMusicCtrlIconScale = 144; /* 256=100%, 144≈56% — icon only, circle stays 44 */
constexpr int16_t kMusicUtilIconScale = 164; /* flank volume/more — slightly larger, still below full size */
constexpr int kMusicCtrlXPrev = -78;
constexpr int kMusicCtrlXNext = 78;
/** Bottom: transport only; volume/more flank prev/next (upper-outside). */
constexpr int kMusicCtrlBottomY = -42;
constexpr int kMusicUtilFlankX = -6; /* OUT_LEFT / OUT_RIGHT gap */
constexpr int kMusicUtilFlankY = -16; /* slightly above circle mid */
/** Cover sits below title (back button is at top). */
constexpr int kMusicCoverTopY = 78;
constexpr int kMusicBackBtnY = 8;

constexpr int kVolPopupCardW = 300;
constexpr int kVolPopupCardH = 188;
constexpr int kVolPopupTrackW = 236;
constexpr int kVolPopupTrackH = 12;
constexpr int kVolPopupFillH = 12;
constexpr int kVolPopupBackBtnW = 140;
constexpr int kVolPopupBackBtnH = 40;

constexpr int kPlaylistW = 304;
constexpr int kPlaylistH = 214;
constexpr int kPlaylistTitleH = 34;
constexpr int kPlaylistLineH = 28;
constexpr int kPlaylistTopY = -18;
constexpr int kPlaylistPadX = 20;
constexpr int kPlaylistPadY = 12;
constexpr int kPlaylistBackBtnW = 120;
constexpr int kPlaylistBackBtnH = 44;
constexpr int kPlaylistBackTouchPadX = 55;
constexpr int kPlaylistBackTouchPadY = 28;
constexpr int kPlaylistBackTouchBottom = 10;

constexpr int kMoreBtnH = 44;
constexpr int kMoreCardW = 148;
constexpr int kMoreCardH = kMoreBtnH * 3; /* playlist / download / progress */
constexpr int kMorePanelX = 42;
constexpr int kMorePanelBottomY = -100;

bool HitMusicPlaylistBackButton(int tx, int ty, int screen_w, int screen_h)
{
    (void)screen_w;
    const int cx = screen_w / 2;
    const int cy = screen_h - kPlaylistBackTouchBottom - (kPlaylistBackBtnH / 2 + kPlaylistBackTouchPadY);
    const int half_w = kPlaylistBackBtnW / 2 + kPlaylistBackTouchPadX;
    const int half_h = kPlaylistBackBtnH / 2 + kPlaylistBackTouchPadY;
    return tx >= cx - half_w && tx <= cx + half_w && ty >= cy - half_h && ty <= cy + half_h;
}

bool HitMusicPlaylistBottomGestureBand(int tx, int ty, int screen_h)
{
    (void)tx;
    return ty >= screen_h - 70 && ty <= screen_h;
}

lv_obj_t* CreateMusicIconImg(lv_obj_t* parent)
{
    lv_obj_t* img = lv_image_create(parent);
    lv_obj_add_flag(img, LV_OBJ_FLAG_HIDDEN);
    return img;
}

/** Solid circle behind a transport icon — style only, keeps existing mmap icons. */
lv_obj_t* CreateMusicCtrlCircle(lv_obj_t* parent, uint32_t fill_color, uint32_t ring_color)
{
    lv_obj_t* circle = lv_obj_create(parent);
    lv_obj_remove_style_all(circle);
    lv_obj_set_size(circle, kMusicCtrlCircleSize, kMusicCtrlCircleSize);
    lv_obj_set_style_radius(circle, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(circle, lv_color_hex(fill_color), 0);
    lv_obj_set_style_bg_opa(circle, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(circle, 1, 0);
    lv_obj_set_style_border_color(circle, lv_color_hex(ring_color), 0);
    lv_obj_set_style_border_opa(circle, LV_OPA_70, 0);
    lv_obj_clear_flag(circle, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(circle, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(circle, LV_OBJ_FLAG_HIDDEN);
    return circle;
}

lv_obj_t* CreateMusicPanelButton(lv_obj_t* parent, const char* text, int w, int h)
{
    lv_obj_t* btn = lv_button_create(parent);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x1E2228), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 8, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_t* label = lv_label_create(btn);
    lv_obj_set_width(label, w - 8);
    lv_label_set_long_mode(label, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(label, kColTextPri, 0);
    lv_obj_set_style_text_font(label, TextFont(), 0);
    lv_label_set_text(label, text);
    lv_obj_center(label);
    return btn;
}

enum class MusicCoverImageKind {
    kUnknown,
    kJpeg,
    kPng,
};

struct MusicCoverApplyCtx {
    BrookesiaSubPages* self = nullptr;
    uint32_t generation = 0;
    std::string url;
    uint8_t* frame = nullptr;
    size_t frame_size = 0;
    uint32_t stride = 0;
    bool ok = false;
    uint8_t* spin_frames = nullptr;
    int spin_frame_count = 0;
};

MusicCoverImageKind DetectMusicCoverImageKind(const uint8_t* data, size_t len)
{
    static constexpr uint8_t kPngSignature[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    if (len >= sizeof(kPngSignature) && std::memcmp(data, kPngSignature, sizeof(kPngSignature)) == 0) {
        return MusicCoverImageKind::kPng;
    }
    if (len >= 3 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF) {
        return MusicCoverImageKind::kJpeg;
    }
    return MusicCoverImageKind::kUnknown;
}

void ScaleMusicCoverRgb565(const uint8_t* src, size_t src_w, size_t src_h, size_t src_stride, uint8_t* dst,
                           size_t dst_w, size_t dst_h, size_t dst_stride)
{
    const size_t src_stride_px = src_stride / 2;
    const size_t dst_stride_px = dst_stride / 2;
    const uint16_t* src_px = reinterpret_cast<const uint16_t*>(src);
    uint16_t* dst_px = reinterpret_cast<uint16_t*>(dst);
    const uint64_t scale_x_for_height = static_cast<uint64_t>(dst_h) * src_w;
    const uint64_t scale_y_for_width = static_cast<uint64_t>(dst_w) * src_h;
    const bool crop_x = scale_x_for_height > scale_y_for_width;
    size_t crop_w = src_w;
    size_t crop_h = src_h;
    size_t crop_x0 = 0;
    size_t crop_y0 = 0;
    if (crop_x) {
        crop_w = (src_h * dst_w) / dst_h;
        crop_x0 = (src_w > crop_w) ? (src_w - crop_w) / 2 : 0;
    } else {
        crop_h = (src_w * dst_h) / dst_w;
        crop_y0 = (src_h > crop_h) ? (src_h - crop_h) / 2 : 0;
    }
    crop_w = std::max<size_t>(1, std::min(crop_w, src_w));
    crop_h = std::max<size_t>(1, std::min(crop_h, src_h));

    auto rgb565_to_888 = [](uint16_t c, int& r, int& g, int& b) {
        r = (c >> 11) & 0x1F;
        g = (c >> 5) & 0x3F;
        b = c & 0x1F;
        r = (r << 3) | (r >> 2);
        g = (g << 2) | (g >> 4);
        b = (b << 3) | (b >> 2);
    };
    auto pack_rgb565 = [](int r, int g, int b) -> uint16_t {
        return static_cast<uint16_t>(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
    };
    auto sample = [&](int sx, int sy) -> uint16_t {
        sx = std::clamp(sx, 0, static_cast<int>(src_w) - 1);
        sy = std::clamp(sy, 0, static_cast<int>(src_h) - 1);
        return src_px[static_cast<size_t>(sy) * src_stride_px + static_cast<size_t>(sx)];
    };

    /* Bilinear downsample — sharper than nearest when shrinking CDN covers (e.g. 300→160). */
    for (size_t y = 0; y < dst_h; ++y) {
        const int fy = static_cast<int>(crop_y0 * 256 + ((y * 2 + 1) * crop_h * 256) / (dst_h * 2) - 128);
        const int sy0 = fy >> 8;
        const int fy_w = fy & 0xFF;
        for (size_t x = 0; x < dst_w; ++x) {
            const int fx = static_cast<int>(crop_x0 * 256 + ((x * 2 + 1) * crop_w * 256) / (dst_w * 2) - 128);
            const int sx0 = fx >> 8;
            const int fx_w = fx & 0xFF;
            int r00, g00, b00, r10, g10, b10, r01, g01, b01, r11, g11, b11;
            rgb565_to_888(sample(sx0, sy0), r00, g00, b00);
            rgb565_to_888(sample(sx0 + 1, sy0), r10, g10, b10);
            rgb565_to_888(sample(sx0, sy0 + 1), r01, g01, b01);
            rgb565_to_888(sample(sx0 + 1, sy0 + 1), r11, g11, b11);
            const int r0 = r00 + (((r10 - r00) * fx_w) >> 8);
            const int g0 = g00 + (((g10 - g00) * fx_w) >> 8);
            const int b0 = b00 + (((b10 - b00) * fx_w) >> 8);
            const int r1 = r01 + (((r11 - r01) * fx_w) >> 8);
            const int g1 = g01 + (((g11 - g01) * fx_w) >> 8);
            const int b1 = b01 + (((b11 - b01) * fx_w) >> 8);
            const int r = r0 + (((r1 - r0) * fy_w) >> 8);
            const int g = g0 + (((g1 - g0) * fy_w) >> 8);
            const int b = b0 + (((b1 - b0) * fy_w) >> 8);
            dst_px[y * dst_stride_px + x] = pack_rgb565(r, g, b);
        }
    }
}

void ScaleMusicCoverRgba8888ToRgb565(const uint8_t* src, size_t src_w, size_t src_h, size_t src_stride, uint8_t* dst,
                                     size_t dst_w, size_t dst_h, size_t dst_stride)
{
    const uint64_t scale_x_for_height = static_cast<uint64_t>(dst_h) * src_w;
    const uint64_t scale_y_for_width = static_cast<uint64_t>(dst_w) * src_h;
    const bool crop_x = scale_x_for_height > scale_y_for_width;
    size_t crop_w = src_w;
    size_t crop_h = src_h;
    size_t crop_x0 = 0;
    size_t crop_y0 = 0;
    if (crop_x) {
        crop_w = (src_h * dst_w) / dst_h;
        crop_x0 = (src_w > crop_w) ? (src_w - crop_w) / 2 : 0;
    } else {
        crop_h = (src_w * dst_h) / dst_w;
        crop_y0 = (src_h > crop_h) ? (src_h - crop_h) / 2 : 0;
    }
    crop_w = std::max<size_t>(1, std::min(crop_w, src_w));
    crop_h = std::max<size_t>(1, std::min(crop_h, src_h));
    const size_t dst_stride_px = dst_stride / 2;
    uint16_t* dst_px = reinterpret_cast<uint16_t*>(dst);
    auto sample_rgb = [&](int sx, int sy, int& r, int& g, int& b) {
        sx = std::clamp(sx, 0, static_cast<int>(src_w) - 1);
        sy = std::clamp(sy, 0, static_cast<int>(src_h) - 1);
        const uint8_t* px = src + static_cast<size_t>(sy) * src_stride + static_cast<size_t>(sx) * 4;
        r = px[0];
        g = px[1];
        b = px[2];
    };
    for (size_t y = 0; y < dst_h; ++y) {
        const int fy = static_cast<int>(crop_y0 * 256 + ((y * 2 + 1) * crop_h * 256) / (dst_h * 2) - 128);
        const int sy0 = fy >> 8;
        const int fy_w = fy & 0xFF;
        uint16_t* dst_row = dst_px + y * dst_stride_px;
        for (size_t x = 0; x < dst_w; ++x) {
            const int fx = static_cast<int>(crop_x0 * 256 + ((x * 2 + 1) * crop_w * 256) / (dst_w * 2) - 128);
            const int sx0 = fx >> 8;
            const int fx_w = fx & 0xFF;
            int r00, g00, b00, r10, g10, b10, r01, g01, b01, r11, g11, b11;
            sample_rgb(sx0, sy0, r00, g00, b00);
            sample_rgb(sx0 + 1, sy0, r10, g10, b10);
            sample_rgb(sx0, sy0 + 1, r01, g01, b01);
            sample_rgb(sx0 + 1, sy0 + 1, r11, g11, b11);
            const int r0 = r00 + (((r10 - r00) * fx_w) >> 8);
            const int g0 = g00 + (((g10 - g00) * fx_w) >> 8);
            const int b0 = b00 + (((b10 - b00) * fx_w) >> 8);
            const int r1 = r01 + (((r11 - r01) * fx_w) >> 8);
            const int g1 = g01 + (((g11 - g01) * fx_w) >> 8);
            const int b1 = b01 + (((b11 - b01) * fx_w) >> 8);
            const int r = r0 + (((r1 - r0) * fy_w) >> 8);
            const int g = g0 + (((g1 - g0) * fy_w) >> 8);
            const int b = b0 + (((b1 - b0) * fy_w) >> 8);
            dst_row[x] = static_cast<uint16_t>(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
        }
    }
}

bool DecodeMusicCoverToFrame(const uint8_t* data, size_t len, uint8_t* frame, size_t dst_w, size_t dst_h,
                             size_t dst_stride, const std::string& url)
{
    const MusicCoverImageKind kind = DetectMusicCoverImageKind(data, len);
    if (kind == MusicCoverImageKind::kJpeg) {
        uint8_t* decoded = nullptr;
        size_t decoded_len = 0;
        size_t src_w = 0;
        size_t src_h = 0;
        size_t src_stride = 0;
        const esp_err_t ret = jpeg_to_image(data, len, &decoded, &decoded_len, &src_w, &src_h, &src_stride);
        if (ret != ESP_OK || decoded == nullptr || src_w == 0 || src_h == 0 || src_stride < src_w * 2 ||
            decoded_len < src_stride * src_h) {
            ESP_LOGW("MusicPage", "Cover JPEG decode failed: %s url=%s", esp_err_to_name(ret), url.c_str());
            if (decoded != nullptr) {
                heap_caps_free(decoded);
            }
            return false;
        }
        ScaleMusicCoverRgb565(decoded, src_w, src_h, src_stride, frame, dst_w, dst_h, dst_stride);
        heap_caps_free(decoded);
        return true;
    }
#if LV_USE_LODEPNG
    if (kind == MusicCoverImageKind::kPng) {
        unsigned char* decoded_raw = nullptr;
        unsigned src_w = 0;
        unsigned src_h = 0;
        const unsigned err = lodepng_decode32(&decoded_raw, &src_w, &src_h, data, len);
        lv_draw_buf_t* decoded = reinterpret_cast<lv_draw_buf_t*>(decoded_raw);
        if (err != 0 || decoded == nullptr || decoded->data == nullptr || src_w == 0 || src_h == 0) {
            ESP_LOGW("MusicPage", "Cover PNG decode failed: %u (%s) url=%s", err, lodepng_error_text(err),
                     url.c_str());
            if (decoded != nullptr) {
                lv_draw_buf_destroy(decoded);
            }
            return false;
        }
        const size_t src_stride = decoded->header.stride != 0 ? decoded->header.stride
                                                              : static_cast<size_t>(src_w) * 4;
        ScaleMusicCoverRgba8888ToRgb565(decoded->data, src_w, src_h, src_stride, frame, dst_w, dst_h, dst_stride);
        lv_draw_buf_destroy(decoded);
        return true;
    }
#endif
    ESP_LOGW("MusicPage", "Unsupported cover image data url=%s", url.c_str());
    return false;
}
}  // namespace

void BrookesiaSubPages::ApplyMusicIconLayout()
{
    auto align_bottom = [](lv_obj_t* obj, int x_off) {
        if (obj != nullptr) {
            lv_obj_align(obj, LV_ALIGN_BOTTOM_MID, x_off, kMusicCtrlBottomY);
        }
    };
    /* Icons must center on their circle — shared BOTTOM_MID misaligns when icon > circle. */
    auto center_icon_on_circle = [](lv_obj_t* img, lv_obj_t* circle) {
        if (img == nullptr || circle == nullptr) {
            return;
        }
        const int32_t w = lv_obj_get_width(img);
        const int32_t h = lv_obj_get_height(img);
        if (w > 0 && h > 0) {
            lv_image_set_pivot(img, w / 2, h / 2);
        }
        lv_image_set_scale(img, kMusicCtrlIconScale);
        lv_obj_align_to(img, circle, LV_ALIGN_CENTER, 0, 0);
        lv_obj_move_foreground(img);
    };
    auto scale_util = [](lv_obj_t* img) {
        if (img == nullptr) {
            return;
        }
        const int32_t w = lv_obj_get_width(img);
        const int32_t h = lv_obj_get_height(img);
        if (w > 0 && h > 0) {
            lv_image_set_pivot(img, w / 2, h / 2);
        }
        lv_image_set_scale(img, kMusicUtilIconScale);
    };

    /* Transport + circles on the bottom row. */
    align_bottom(music_ctrl_bg_last_, kMusicCtrlXPrev);
    align_bottom(music_ctrl_bg_play_, 0);
    align_bottom(music_ctrl_bg_next_, kMusicCtrlXNext);

    center_icon_on_circle(music_img_last_, music_ctrl_bg_last_);
    center_icon_on_circle(music_img_start_, music_ctrl_bg_play_);
    center_icon_on_circle(music_img_stop_, music_ctrl_bg_play_);
    center_icon_on_circle(music_img_next_, music_ctrl_bg_next_);

    /* Volume left-outside of prev; more right-outside of next (slightly raised). */
    for (auto* vol : music_img_volume_) {
        if (vol == nullptr || music_ctrl_bg_last_ == nullptr) {
            continue;
        }
        scale_util(vol);
        lv_obj_align_to(vol, music_ctrl_bg_last_, LV_ALIGN_OUT_LEFT_MID, kMusicUtilFlankX, kMusicUtilFlankY);
        lv_obj_move_foreground(vol);
    }
    if (music_img_more_ != nullptr && music_ctrl_bg_next_ != nullptr) {
        scale_util(music_img_more_);
        lv_obj_align_to(music_img_more_, music_ctrl_bg_next_, LV_ALIGN_OUT_RIGHT_MID, -kMusicUtilFlankX,
                        kMusicUtilFlankY);
        lv_obj_move_foreground(music_img_more_);
    }
    /* Menu lives in the more panel — keep icon object but never show on main stage. */
    if (music_img_menu_ != nullptr) {
        lv_obj_add_flag(music_img_menu_, LV_OBJ_FLAG_HIDDEN);
    }
}

void BrookesiaSubPages::ApplyMusicCoverLayout()
{
    if (music_cover_clip_ == nullptr || music_cover_img_ == nullptr) {
        return;
    }
    /* Keep clip == bitmap size so we never combine LVGL scale + rotation (SW transform WDT). */
    lv_obj_set_size(music_cover_clip_, MUSIC_COVER_DEFAULT_W, MUSIC_COVER_DEFAULT_H);
    lv_obj_align(music_cover_clip_, LV_ALIGN_TOP_MID, 0, kMusicCoverTopY);
    lv_obj_set_style_radius(music_cover_clip_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_clip_corner(music_cover_clip_, true, 0);

    lv_obj_set_size(music_cover_img_, MUSIC_COVER_DEFAULT_W, MUSIC_COVER_DEFAULT_H);
    lv_image_set_pivot(music_cover_img_, MUSIC_COVER_DEFAULT_W / 2, MUSIC_COVER_DEFAULT_H / 2);
    lv_image_set_scale(music_cover_img_, LV_SCALE_NONE);
    lv_image_set_rotation(music_cover_img_, 0);
    lv_obj_center(music_cover_img_);
}

void BrookesiaSubPages::FreeMusicCoverSpinBuffers()
{
    if (music_cover_spin_lv_timer_ != nullptr) {
        lv_timer_delete(music_cover_spin_lv_timer_);
        music_cover_spin_lv_timer_ = nullptr;
    }
    if (music_cover_spin_frames_ != nullptr) {
        heap_caps_free(music_cover_spin_frames_);
        music_cover_spin_frames_ = nullptr;
    }
    music_cover_spin_frame_count_ = 0;
    music_cover_spin_index_ = 0;
    music_cover_spinning_ = false;
}

void BrookesiaSubPages::ResetMusicCoverToDefault()
{
    StopMusicCoverSpin();
    music_cover_url_.clear();
    music_cover_loading_url_.clear();
    music_cover_failed_url_.clear();
    music_cover_downloading_ = false;
    music_cover_ready_ = false;
    ++music_cover_generation_;
    FreeMusicCoverSpinBuffers();
    if (music_cover_frame_buf_ != nullptr) {
        heap_caps_free(music_cover_frame_buf_);
        music_cover_frame_buf_ = nullptr;
    }
    music_cover_frame_size_ = 0;
    std::memset(&music_cover_dsc_, 0, sizeof(music_cover_dsc_));
    std::memset(&music_cover_sync_buf_, 0, sizeof(music_cover_sync_buf_));
    if (music_cover_img_ != nullptr) {
        lv_image_set_src(music_cover_img_, &music_cover_default);
        ApplyMusicCoverLayout();
    }
}

void BrookesiaSubPages::MusicCoverSpinLvTimerCb(lv_timer_t* /*timer*/)
{
    /* Cover spin disabled: PSRAM frame flips caused Cache/MMU faults on ESP32-S3. */
}

void BrookesiaSubPages::StartMusicCoverSpin()
{
    /* Disabled — online cover is shown static until a tear-free rotate path exists. */
}

void BrookesiaSubPages::StopMusicCoverSpin()
{
    if (music_cover_spin_lv_timer_ != nullptr) {
        lv_timer_pause(music_cover_spin_lv_timer_);
    }
    music_cover_spinning_ = false;
    music_cover_spin_index_ = 0;
    if (music_cover_img_ != nullptr) {
        lv_image_set_rotation(music_cover_img_, 0);
        lv_image_set_scale(music_cover_img_, LV_SCALE_NONE);
    }
    if (music_cover_ready_ && music_cover_frame_buf_ != nullptr) {
        music_cover_dsc_.data = music_cover_frame_buf_;
        if (music_cover_img_ != nullptr) {
            lv_obj_invalidate(music_cover_img_);
        }
    }
}

void BrookesiaSubPages::UpdateMusicCoverSpinState()
{
    StopMusicCoverSpin();
}

void BrookesiaSubPages::MusicCoverApplyAsyncCb(void* user_data)
{
    std::unique_ptr<MusicCoverApplyCtx> ctx(static_cast<MusicCoverApplyCtx*>(user_data));
    if (ctx == nullptr || ctx->self == nullptr) {
        return;
    }
    BrookesiaSubPages* self = ctx->self;
    auto free_ctx_extras = [&]() {
        if (ctx->frame != nullptr) {
            heap_caps_free(ctx->frame);
            ctx->frame = nullptr;
        }
        if (ctx->spin_frames != nullptr) {
            heap_caps_free(ctx->spin_frames);
            ctx->spin_frames = nullptr;
        }
    };
    if (ctx->generation != self->music_cover_generation_ || ctx->url != self->music_cover_loading_url_) {
        free_ctx_extras();
        return;
    }

    self->music_cover_downloading_ = false;
    self->music_cover_loading_url_.clear();
    if (!ctx->ok || ctx->frame == nullptr || ctx->frame_size == 0 || self->music_cover_img_ == nullptr) {
        ESP_LOGW("MusicPage", "Album cover load failed, keep default");
        free_ctx_extras();
        self->music_cover_url_.clear();
        self->music_cover_failed_url_ = ctx->url;
        self->music_cover_ready_ = false;
        if (self->music_cover_img_ != nullptr) {
            lv_image_set_src(self->music_cover_img_, &music_cover_default);
            self->ApplyMusicCoverLayout();
        }
        self->UpdateMusicCoverSpinState();
        return;
    }

    self->StopMusicCoverSpin();
    self->FreeMusicCoverSpinBuffers();
    if (self->music_cover_frame_buf_ != nullptr) {
        heap_caps_free(self->music_cover_frame_buf_);
    }
    self->music_cover_frame_buf_ = ctx->frame;
    self->music_cover_frame_size_ = ctx->frame_size;
    ctx->frame = nullptr;
    /* Drop any prebuilt spin frames — rotation is disabled for stability. */
    if (ctx->spin_frames != nullptr) {
        heap_caps_free(ctx->spin_frames);
        ctx->spin_frames = nullptr;
    }
    ctx->spin_frame_count = 0;

    std::memset(&self->music_cover_dsc_, 0, sizeof(self->music_cover_dsc_));
    std::memset(&self->music_cover_sync_buf_, 0, sizeof(self->music_cover_sync_buf_));
    const uint32_t w = MUSIC_COVER_DEFAULT_W;
    const uint32_t h = MUSIC_COVER_DEFAULT_H;
    if (lv_draw_buf_init(&self->music_cover_sync_buf_, w, h, LV_COLOR_FORMAT_RGB565, ctx->stride,
                         self->music_cover_frame_buf_, static_cast<uint32_t>(self->music_cover_frame_size_)) !=
        LV_RESULT_OK) {
        ESP_LOGW("MusicPage", "Album cover draw buffer init failed");
    }
    self->music_cover_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
    self->music_cover_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
    self->music_cover_dsc_.header.w = w;
    self->music_cover_dsc_.header.h = h;
    self->music_cover_dsc_.header.stride = ctx->stride;
    self->music_cover_dsc_.data = self->music_cover_frame_buf_;
    self->music_cover_dsc_.data_size = self->music_cover_frame_size_;
    self->music_cover_url_ = ctx->url;
    self->music_cover_failed_url_.clear();
    self->music_cover_ready_ = true;
    lv_image_set_src(self->music_cover_img_, &self->music_cover_dsc_);
    self->ApplyMusicCoverLayout();
    lv_obj_invalidate(self->music_cover_img_);
    self->UpdateMusicCoverSpinState();
    ESP_LOGI("MusicPage", "Album cover applied: %s", self->music_cover_url_.c_str());
}

void BrookesiaSubPages::ScheduleMusicCoverDownload(const std::string& url)
{
    if (url.empty()) {
        ResetMusicCoverToDefault();
        return;
    }
    // Allow retry after a transient fail (TLS timeout while streaming is common).
    if (url == music_cover_url_ || url == music_cover_loading_url_) {
        return;
    }
    music_cover_failed_url_.clear();
    music_cover_loading_url_ = url;
    music_cover_downloading_ = true;
    const uint32_t generation = ++music_cover_generation_;
    esp_pthread_cfg_t previous_cfg{};
    if (esp_pthread_get_cfg(&previous_cfg) != ESP_OK) {
        previous_cfg = esp_pthread_get_default_config();
    }
    esp_pthread_cfg_t cover_cfg = previous_cfg;
    cover_cfg.stack_size = std::max<size_t>(cover_cfg.stack_size, 16384);
    cover_cfg.inherit_cfg = false;
    cover_cfg.thread_name = "music_cover";
    cover_cfg.stack_alloc_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    esp_pthread_set_cfg(&cover_cfg);

    std::thread cover_thread([this, url, generation]() {
        auto* ctx = new MusicCoverApplyCtx();
        ctx->self = this;
        ctx->generation = generation;
        ctx->url = url;

        auto still_valid = [this, generation]() {
            return generation == music_cover_generation_;
        };

        // Wait until the audio stream has headroom so TLS/HTTP cover fetch does not starve playback.
        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        for (int i = 0; i < 40 && still_valid(); ++i) {
            auto* music = Board::GetInstance().GetMusic();
            if (music != nullptr && music->MusicPlaying() && !music->IsPaused() &&
                music->GetBufferSize() >= 48000) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(250));
        }
        if (!still_valid()) {
            delete ctx;
            return;
        }

        std::string current_url = url;
        if (current_url.rfind("//", 0) == 0) {
            current_url = "http:" + current_url;
        }
        // Prefer HTTP: HTTPS to y.gtimg.cn often times out while QQ audio is streaming.
        if (current_url.rfind("https://", 0) == 0) {
            current_url.replace(0, 8, "http://");
        }
        // UI shows 160px; request 300x300 then bilinear-downsample for sharper crop.
        static constexpr const char* kQqSizes[] = {"R800x800", "R500x500", "R150x150"};
        for (const char* size_token : kQqSizes) {
            const size_t pos = current_url.find(size_token);
            if (pos != std::string::npos) {
                current_url.replace(pos, std::strlen(size_token), "R300x300");
                break;
            }
        }

        constexpr int kMaxRedirects = 5;
        constexpr int kMaxAttempts = 3;
        for (int attempt = 0; attempt < kMaxAttempts && still_valid() && !ctx->ok; ++attempt) {
            if (attempt > 0) {
                ESP_LOGI("MusicPage", "Album cover retry %d/%d", attempt + 1, kMaxAttempts);
                Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
                vTaskDelay(pdMS_TO_TICKS(1500 * attempt));
                if (!still_valid()) {
                    break;
                }
            }
            for (int redirect = 0; redirect <= kMaxRedirects && still_valid(); ++redirect) {
                auto network = Board::GetInstance().GetNetwork();
                auto http = network != nullptr ? network->CreateHttp(0) : nullptr;
                if (!http) {
                    break;
                }
                http->SetTimeout(20000);
                http->SetHeader("User-Agent", "ESP32-Music-Player/1.0");
                http->SetHeader("Accept", "image/png,image/jpeg,image/*;q=0.8,*/*;q=0.5");
                http->SetHeader("Connection", "close");
                if (!http->Open("GET", current_url)) {
                    ESP_LOGW("MusicPage", "Album cover connect failed (attempt %d): %s", attempt + 1,
                             current_url.c_str());
                    break;
                }
                const int status = http->GetStatusCode();
                if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
                    std::string location = http->GetResponseHeader("Location");
                    http->Close();
                    if (location.empty()) {
                        break;
                    }
                    if (location.rfind("https://", 0) == 0) {
                        location.replace(0, 8, "http://");
                    }
                    current_url = location;
                    continue;
                }
                if (status != 200) {
                    ESP_LOGW("MusicPage", "Album cover HTTP status=%d", status);
                    http->Close();
                    break;
                }
                std::string body = http->ReadAll();
                http->Close();
                if (body.empty()) {
                    break;
                }
                constexpr size_t kCoverW = MUSIC_COVER_DEFAULT_W;
                constexpr size_t kCoverH = MUSIC_COVER_DEFAULT_H;
                constexpr size_t kCoverStride = kCoverW * 2;
                constexpr size_t kCoverFrameBytes = kCoverStride * kCoverH;
                ctx->frame = static_cast<uint8_t*>(
                    heap_caps_aligned_alloc(64, kCoverFrameBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                if (ctx->frame == nullptr) {
                    ESP_LOGW("MusicPage", "Album cover frame alloc failed");
                    break;
                }
                ctx->frame_size = kCoverFrameBytes;
                ctx->stride = kCoverStride;
                ctx->ok = DecodeMusicCoverToFrame(reinterpret_cast<const uint8_t*>(body.data()), body.size(),
                                                  ctx->frame, kCoverW, kCoverH, kCoverStride, current_url);
                if (!ctx->ok) {
                    heap_caps_free(ctx->frame);
                    ctx->frame = nullptr;
                    ctx->frame_size = 0;
                }
                break;
            }
        }

        if (!still_valid()) {
            if (ctx->frame != nullptr) {
                heap_caps_free(ctx->frame);
            }
            if (ctx->spin_frames != nullptr) {
                heap_caps_free(ctx->spin_frames);
            }
            delete ctx;
            return;
        }

        /* Cover worker thread must not lv_async_call without LVGL lock — use Schedule. */
        Application::GetInstance().Schedule([ctx]() {
            auto* self = ctx->self;
            if (self == nullptr || self->owner_ == nullptr) {
                if (ctx->frame != nullptr) {
                    heap_caps_free(ctx->frame);
                }
                if (ctx->spin_frames != nullptr) {
                    heap_caps_free(ctx->spin_frames);
                }
                delete ctx;
                return;
            }
            if (!self->owner_->Lock(500)) {
                if (ctx->frame != nullptr) {
                    heap_caps_free(ctx->frame);
                }
                if (ctx->spin_frames != nullptr) {
                    heap_caps_free(ctx->spin_frames);
                }
                delete ctx;
                return;
            }
            BrookesiaSubPages::MusicCoverApplyAsyncCb(ctx);
            self->owner_->Unlock();
        });
    });
    cover_thread.detach();
    esp_pthread_set_cfg(&previous_cfg);
    ESP_LOGI("MusicPage", "Album cover download scheduled: %s", url.c_str());
}

void BrookesiaSubPages::RefreshMusicCoverFromPlayer()
{
    auto* music = Board::GetInstance().GetMusic();
    if (music == nullptr || music->IsLocalPlayback()) {
        if (!music_show_cover_) {
            music_show_cover_ = true;
            SetMusicMainContentVisible(music_visible_ && !music_playlist_visible_ && !music_download_visible_);
        }
        if (!music_cover_url_.empty() || !music_cover_loading_url_.empty() || music_cover_ready_ ||
            music_cover_frame_buf_ != nullptr) {
            ResetMusicCoverToDefault();
        }
        return;
    }
    if (!music->IsOnlinePlayback()) {
        return;
    }
    ScheduleMusicCoverDownload(music->GetCoverUrl());
}

void BrookesiaSubPages::RefreshMusicControlIcons(bool allow_icon_load)
{
    const bool controls_visible =
        music_visible_ && !music_playlist_visible_ && !music_download_visible_;

    /*
     * allow_icon_load is legacy; decoding must go through ScheduleNextMusicIconLoad
     * (batch decode unlocked, then one set_src under brief lock). Never convert here.
     */
    (void)allow_icon_load;

    auto set_visible = [](lv_obj_t* obj, bool vis) {
        if (obj == nullptr) {
            return;
        }
        if (vis) {
            lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
        }
    };

    set_visible(music_img_last_, controls_visible && music_icon_last_ready_);
    set_visible(music_img_next_, controls_visible && music_icon_next_ready_);
    set_visible(music_img_start_, controls_visible && music_paused_ && music_icon_start_ready_);
    set_visible(music_img_stop_, controls_visible && !music_paused_ && music_icon_stop_ready_);
    set_visible(music_img_menu_, false); /* playlist entry is in the more panel */
    set_visible(music_img_more_, controls_visible && music_icon_more_ready_ && !music_volume_popup_visible_);
    set_visible(music_ctrl_bg_last_, controls_visible && music_icon_last_ready_);
    set_visible(music_ctrl_bg_next_, controls_visible && music_icon_next_ready_);
    set_visible(music_ctrl_bg_play_,
                controls_visible && ((music_paused_ && music_icon_start_ready_) ||
                                     (!music_paused_ && music_icon_stop_ready_)));
    for (size_t i = 0; i < music_img_volume_.size(); ++i) {
        const bool show = controls_visible && !music_volume_popup_visible_ &&
                          static_cast<int>(i) == kMusicVolumeEntryIconIndex &&
                          music_volume_icon_ready_[i];
        set_visible(music_img_volume_[i], show);
    }
    ApplyMusicIconLayout();
}

void BrookesiaSubPages::SetMusicMainContentVisible(bool visible, bool allow_icon_load)
{
    auto set_visible = [](lv_obj_t* obj, bool vis) {
        if (obj == nullptr) {
            return;
        }
        if (vis) {
            lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
        }
    };
    set_visible(music_title_label_, visible);
    set_visible(music_time_label_, visible);
    const bool show_cover = visible && music_show_cover_;
    const bool show_lyrics = visible && !music_show_cover_;
    set_visible(music_cover_clip_, show_cover);
    for (auto* label : music_lyric_labels_) {
        set_visible(label, show_lyrics);
    }
    set_visible(music_back_btn_, visible);
    RefreshMusicControlIcons(allow_icon_load);
    UpdateMusicCoverSpinState();
}

void BrookesiaSubPages::BuildMusicUi()
{
    if (music_page_ != nullptr) {
        return;
    }
    music_page_ = CreatePageRoot(parent_, width_, height_);

    music_back_btn_ = CreateBackButton(music_page_, Lang::Strings::UI_BACK, kMusicBackBtnY);
    lv_obj_set_size(music_back_btn_, 184, 36);
    lv_obj_align(music_back_btn_, LV_ALIGN_TOP_MID, 0, kMusicBackBtnY);

    // Layout: back on top; title / cover-lyrics; bottom = time + flanks + transport.
    constexpr int kHInset = 48;
    constexpr int kTitleY = 50;
    // Time sits between cover and transport.
    constexpr int kTimeBottomY = -100;
    constexpr int kLyricStartY = 78;
    constexpr int kLyricLineGap = 20;

    music_title_label_ = lv_label_create(music_page_);
    StyleBodyLabel(music_title_label_, width_ - 48);
    lv_obj_set_width(music_title_label_, width_ - 2 * kHInset);
    lv_obj_set_style_text_align(music_title_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(music_title_label_, LV_LABEL_LONG_CLIP);
    lv_obj_align(music_title_label_, LV_ALIGN_TOP_MID, 0, kTitleY);

    music_time_label_ = lv_label_create(music_page_);
    lv_obj_set_style_text_color(music_time_label_, kColTextDim, 0);
    lv_obj_set_style_text_font(music_time_label_, TextFont(), 0);
    lv_obj_set_width(music_time_label_, width_ - 2 * kHInset);
    lv_obj_set_style_text_align(music_time_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(music_time_label_, LV_LABEL_LONG_CLIP);
    lv_obj_align(music_time_label_, LV_ALIGN_BOTTOM_MID, 0, kTimeBottomY);

    for (int i = 0; i < 7; ++i) {
        music_lyric_labels_[i] = lv_label_create(music_page_);
        StyleBodyLabel(music_lyric_labels_[i], width_ - 56, i == 3 ? kColTextPri : kColTextDim);
        lv_obj_set_width(music_lyric_labels_[i], width_ - 2 * kHInset);
        lv_obj_set_style_text_align(music_lyric_labels_[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_long_mode(music_lyric_labels_[i], LV_LABEL_LONG_CLIP);
        lv_obj_align(music_lyric_labels_[i], LV_ALIGN_TOP_MID, 0, kLyricStartY + i * kLyricLineGap);
    }

    /* Default cover from app/OTA partition (EMBED_FILES), not assets mmap. */
    music_cover_clip_ = lv_obj_create(music_page_);
    lv_obj_remove_style_all(music_cover_clip_);
    lv_obj_clear_flag(music_cover_clip_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(music_cover_clip_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(music_cover_clip_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(music_cover_clip_, 0, 0);
    music_cover_img_ = lv_image_create(music_cover_clip_);
    lv_obj_clear_flag(music_cover_img_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(music_cover_img_, LV_OBJ_FLAG_SCROLLABLE);
    const size_t embed_bytes = MusicCoverDefaultEmbeddedBytes();
    const size_t expect_bytes =
        static_cast<size_t>(MUSIC_COVER_DEFAULT_W) * MUSIC_COVER_DEFAULT_H * 2;
    if (embed_bytes == expect_bytes) {
        lv_image_set_src(music_cover_img_, &music_cover_default);
    } else {
        ESP_LOGE("MusicPage", "music_cover_default embed size %u != %u (OTA blob corrupt?)",
                 static_cast<unsigned>(embed_bytes), static_cast<unsigned>(expect_bytes));
        lv_obj_add_flag(music_cover_clip_, LV_OBJ_FLAG_HIDDEN);
        music_show_cover_ = false;
    }
    ApplyMusicCoverLayout();
    if (music_show_cover_) {
        lv_obj_clear_flag(music_cover_clip_, LV_OBJ_FLAG_HIDDEN);
        for (auto* label : music_lyric_labels_) {
            if (label != nullptr) {
                lv_obj_add_flag(label, LV_OBJ_FLAG_HIDDEN);
            }
        }
    } else {
        lv_obj_add_flag(music_cover_clip_, LV_OBJ_FLAG_HIDDEN);
    }

    music_ctrl_bg_last_ = CreateMusicCtrlCircle(music_page_, 0x2A3A52, 0x5A6E8A);
    music_ctrl_bg_next_ = CreateMusicCtrlCircle(music_page_, 0x2A3A52, 0x5A6E8A);
    /* Warm amber play CTA — stands out against cool blue-gray prev/next. */
    music_ctrl_bg_play_ = CreateMusicCtrlCircle(music_page_, 0xA85A18, 0xE8A050);

    music_img_last_ = CreateMusicIconImg(music_page_);
    music_img_next_ = CreateMusicIconImg(music_page_);
    music_img_start_ = CreateMusicIconImg(music_page_);
    music_img_stop_ = CreateMusicIconImg(music_page_);
    music_img_menu_ = CreateMusicIconImg(music_page_);
    music_img_more_ = CreateMusicIconImg(music_page_);
    for (auto*& vol : music_img_volume_) {
        vol = CreateMusicIconImg(music_page_);
    }
    ApplyMusicIconLayout();

    music_playlist_panel_ = lv_obj_create(music_page_);
    lv_obj_remove_style_all(music_playlist_panel_);
    lv_obj_set_size(music_playlist_panel_, width_, height_);
    lv_obj_set_style_bg_color(music_playlist_panel_, lv_color_hex(0x101820), 0);
    lv_obj_set_style_bg_opa(music_playlist_panel_, LV_OPA_90, 0);
    lv_obj_add_flag(music_playlist_panel_, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t* playlist_bg = lv_obj_create(music_playlist_panel_);
    lv_obj_remove_style_all(playlist_bg);
    lv_obj_set_size(playlist_bg, kPlaylistW, kPlaylistH);
    lv_obj_set_style_bg_color(playlist_bg, kColPanel, 0);
    lv_obj_set_style_bg_opa(playlist_bg, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(playlist_bg, 12, 0);
    lv_obj_align(playlist_bg, LV_ALIGN_CENTER, 0, kPlaylistTopY);

    music_playlist_title_ = lv_label_create(playlist_bg);
    StyleBodyLabel(music_playlist_title_, kPlaylistW - 2 * kPlaylistPadX);
    lv_obj_align(music_playlist_title_, LV_ALIGN_TOP_MID, 0, kPlaylistPadY);

    music_playlist_list_ = lv_label_create(playlist_bg);
    StyleBodyLabel(music_playlist_list_, kPlaylistW - 2 * kPlaylistPadX);
    lv_obj_align(music_playlist_list_, LV_ALIGN_TOP_MID, 0, kPlaylistTitleH + kPlaylistPadY);

    music_playlist_back_btn_ = CreateBackButton(music_playlist_panel_, Lang::Strings::UI_BACK, 58);
    lv_obj_set_size(music_playlist_back_btn_, kPlaylistBackBtnW, kPlaylistBackBtnH);
    lv_obj_align(music_playlist_back_btn_, LV_ALIGN_BOTTOM_MID, 0, -22);

    music_more_panel_ = lv_obj_create(music_page_);
    lv_obj_remove_style_all(music_more_panel_);
    lv_obj_set_size(music_more_panel_, kMoreCardW, kMoreCardH);
    lv_obj_set_style_bg_color(music_more_panel_, lv_color_hex(0x121417), 0);
    lv_obj_set_style_bg_opa(music_more_panel_, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(music_more_panel_, 10, 0);
    lv_obj_align(music_more_panel_, LV_ALIGN_BOTTOM_MID, kMorePanelX, kMorePanelBottomY);
    lv_obj_add_flag(music_more_panel_, LV_OBJ_FLAG_HIDDEN);

    music_more_playlist_btn_ = CreateMusicPanelButton(music_more_panel_, Lang::Strings::MUSIC_PLAYLIST_TITLE,
                                                      kMoreCardW, kMoreBtnH);
    lv_obj_align(music_more_playlist_btn_, LV_ALIGN_TOP_MID, 0, 0);

    music_more_download_btn_ = CreateMusicPanelButton(music_more_panel_, Lang::Strings::MUSIC_DOWNLOAD, kMoreCardW,
                                                      kMoreBtnH);
    lv_obj_align(music_more_download_btn_, LV_ALIGN_TOP_MID, 0, kMoreBtnH);

    music_more_progress_btn_ = CreateMusicPanelButton(music_more_panel_, Lang::Strings::MUSIC_VIEW_PROGRESS,
                                                      kMoreCardW, kMoreBtnH);
    lv_obj_align(music_more_progress_btn_, LV_ALIGN_TOP_MID, 0, kMoreBtnH * 2);

    music_volume_panel_ = lv_obj_create(music_page_);
    lv_obj_remove_style_all(music_volume_panel_);
    lv_obj_set_size(music_volume_panel_, width_, height_);
    lv_obj_set_style_bg_color(music_volume_panel_, lv_color_hex(0x101820), 0);
    lv_obj_set_style_bg_opa(music_volume_panel_, LV_OPA_70, 0);
    lv_obj_add_flag(music_volume_panel_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(music_volume_panel_, LV_OBJ_FLAG_SCROLLABLE);

    music_volume_card_ = lv_obj_create(music_volume_panel_);
    lv_obj_remove_style_all(music_volume_card_);
    lv_obj_set_size(music_volume_card_, kVolPopupCardW, kVolPopupCardH);
    lv_obj_set_style_bg_color(music_volume_card_, lv_color_hex(0x141922), 0);
    lv_obj_set_style_bg_opa(music_volume_card_, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(music_volume_card_, 14, 0);
    lv_obj_center(music_volume_card_);
    lv_obj_clear_flag(music_volume_card_, LV_OBJ_FLAG_SCROLLABLE);

    music_volume_title_label_ = lv_label_create(music_volume_card_);
    StyleBodyLabel(music_volume_title_label_, kVolPopupCardW - 32, kColTextDim);
    lv_label_set_text(music_volume_title_label_, Lang::Strings::VOLUME);
    lv_obj_set_style_text_align(music_volume_title_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(music_volume_title_label_, LV_ALIGN_TOP_MID, 0, 14);

    music_volume_value_label_ = lv_label_create(music_volume_card_);
    StyleBodyLabel(music_volume_value_label_, kVolPopupCardW - 32, kColTextPri);
    lv_obj_set_style_text_align(music_volume_value_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(music_volume_value_label_, "66");
    lv_obj_align(music_volume_value_label_, LV_ALIGN_TOP_MID, 0, 42);

    music_volume_track_ = lv_obj_create(music_volume_card_);
    lv_obj_remove_style_all(music_volume_track_);
    lv_obj_set_size(music_volume_track_, kVolPopupTrackW, kVolPopupTrackH);
    lv_obj_set_style_bg_color(music_volume_track_, lv_color_hex(0x2A3344), 0);
    lv_obj_set_style_bg_opa(music_volume_track_, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(music_volume_track_, 6, 0);
    lv_obj_align(music_volume_track_, LV_ALIGN_TOP_MID, 0, 88);
    lv_obj_clear_flag(music_volume_track_, LV_OBJ_FLAG_SCROLLABLE);

    music_volume_fill_ = lv_obj_create(music_volume_track_);
    lv_obj_remove_style_all(music_volume_fill_);
    lv_obj_set_size(music_volume_fill_, kVolPopupTrackW / 2, kVolPopupFillH);
    lv_obj_set_style_bg_color(music_volume_fill_, lv_color_hex(0x45E6FF), 0);
    lv_obj_set_style_bg_opa(music_volume_fill_, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(music_volume_fill_, 6, 0);
    lv_obj_align(music_volume_fill_, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_clear_flag(music_volume_fill_, LV_OBJ_FLAG_SCROLLABLE);

    music_volume_back_btn_ = CreateMusicPanelButton(music_volume_card_, Lang::Strings::UI_BACK, kVolPopupBackBtnW,
                                                    kVolPopupBackBtnH);
    lv_obj_align(music_volume_back_btn_, LV_ALIGN_BOTTOM_MID, 0, -14);

    music_download_panel_ = lv_obj_create(music_page_);
    lv_obj_remove_style_all(music_download_panel_);
    lv_obj_set_size(music_download_panel_, width_, height_);
    lv_obj_set_style_bg_color(music_download_panel_, lv_color_hex(0x101820), 0);
    lv_obj_set_style_bg_opa(music_download_panel_, LV_OPA_90, 0);
    lv_obj_add_flag(music_download_panel_, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t* download_card = lv_obj_create(music_download_panel_);
    lv_obj_remove_style_all(download_card);
    lv_obj_set_size(download_card, 320, 220);
    lv_obj_set_style_bg_color(download_card, lv_color_hex(0x141922), 0);
    lv_obj_set_style_bg_opa(download_card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(download_card, 12, 0);
    lv_obj_center(download_card);

    music_download_title_label_ = lv_label_create(download_card);
    StyleBodyLabel(music_download_title_label_, 280);
    lv_label_set_text(music_download_title_label_, Lang::Strings::MUSIC_DOWNLOAD);
    lv_obj_align(music_download_title_label_, LV_ALIGN_TOP_MID, 0, 16);

    music_download_progress_label_ = lv_label_create(download_card);
    StyleBodyLabel(music_download_progress_label_, 280);
    lv_label_set_text(music_download_progress_label_, "0%");
    lv_obj_align(music_download_progress_label_, LV_ALIGN_CENTER, 0, -12);

    music_download_hint_label_ = lv_label_create(download_card);
    StyleBodyLabel(music_download_hint_label_, 280, kColTextDim);
    lv_label_set_text(music_download_hint_label_, Lang::Strings::MUSIC_DOWNLOADING);
    lv_obj_align(music_download_hint_label_, LV_ALIGN_CENTER, 0, 24);

    music_download_cancel_btn_ = CreateMusicPanelButton(download_card, Lang::Strings::UI_CANCEL, 110, 38);
    lv_obj_set_style_bg_color(music_download_cancel_btn_, lv_color_hex(0x1E2633), 0);
    lv_obj_align(music_download_cancel_btn_, LV_ALIGN_BOTTOM_LEFT, 12, -12);

    music_download_exit_btn_ = CreateMusicPanelButton(download_card, Lang::Strings::UI_EXIT, 110, 38);
    lv_obj_align(music_download_exit_btn_, LV_ALIGN_BOTTOM_RIGHT, -12, -12);

    const int list_h = kPlaylistH - kPlaylistTitleH - 2 * kPlaylistPadY;
    music_playlist_window_ = std::max(3, std::min(10, list_h / kPlaylistLineH));

    auto codec = Board::GetInstance().GetAudioCodec();
    if (codec != nullptr) {
        music_volume_percent_ = std::clamp(codec->output_volume(), 0, 100);
        music_volume_index_ = kMusicVolumeEntryIconIndex;
    }

    const esp_timer_create_args_t args = {
        .callback = &BrookesiaSubPages::OnMusicTick,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "music_ui",
        .skip_unhandled_events = true,
    };
    esp_timer_create(&args, &music_tick_timer_);
}

void BrookesiaSubPages::RefreshMusicMainUi()
{
    if (!music_page_) {
        return;
    }
    lv_label_set_text(music_title_label_, music_current_track_.empty() ? Lang::Strings::MUSIC_LOCAL
                                                                       : music_current_track_.c_str());
    int played_sec = 0;
    auto* music = Board::GetInstance().GetMusic();
    if (music != nullptr) {
        const int64_t played_ms = music->GetPlayedTimeMs();
        if (played_ms > 0) {
            played_sec = static_cast<int>(played_ms / 1000);
        }
        const int total_ms = music->GetTotalDuration();
        if (total_ms > 0) {
            music_duration_sec_ = total_ms / 1000;
        }
    }
    char buf[32];
    if (music_duration_sec_ > 0) {
        std::snprintf(buf, sizeof(buf), "%02d:%02d / %02d:%02d", played_sec / 60, played_sec % 60,
                      music_duration_sec_ / 60, music_duration_sec_ % 60);
    } else if (played_sec > 0) {
        std::snprintf(buf, sizeof(buf), "%02d:%02d", played_sec / 60, played_sec % 60);
    } else {
        std::snprintf(buf, sizeof(buf), "--:--");
    }
    lv_label_set_text(music_time_label_, buf);
    RefreshMusicCoverFromPlayer();

    for (int i = 0; i < 7; ++i) {
        const int idx = music_lyric_index_ + i - 3;
        if (idx >= 0 && idx < static_cast<int>(music_lyrics_.size())) {
            lv_label_set_text(music_lyric_labels_[i], music_lyrics_[static_cast<size_t>(idx)].second.c_str());
        } else {
            lv_label_set_text(music_lyric_labels_[i], "");
        }
        lv_obj_set_style_text_color(music_lyric_labels_[i], i == 3 ? kColTextPri : kColTextDim, 0);
    }
    /* Visibility only — never decode icons on LVGL/PSRAM stack (see ScheduleNextMusicIconLoad). */
    RefreshMusicControlIcons(false);
    UpdateMusicCoverSpinState();
}

void BrookesiaSubPages::ScheduleNextMusicIconLoad()
{
    if (music_icon_load_pending_ || music_icons_warmed_ || !music_visible_ || owner_ == nullptr) {
        return;
    }
    music_icon_load_pending_ = true;
    Application::GetInstance().Schedule([this]() {
        music_icon_load_pending_ = false;
        if (!music_visible_ || owner_ == nullptr) {
            return;
        }

        struct Slot {
            const char* name;
            lv_obj_t* img;
            lv_image_dsc_t* dsc;
            std::vector<uint8_t>* buf;
            bool* ready;
        };
        const Slot slots[] = {
            {"music_last", music_img_last_, &music_dsc_last_, &music_buf_last_, &music_icon_last_ready_},
            {"music_next", music_img_next_, &music_dsc_next_, &music_buf_next_, &music_icon_next_ready_},
            {"music_start", music_img_start_, &music_dsc_start_, &music_buf_start_, &music_icon_start_ready_},
            {"music_stop", music_img_stop_, &music_dsc_stop_, &music_buf_stop_, &music_icon_stop_ready_},
            {"music_menu", music_img_menu_, &music_dsc_menu_, &music_buf_menu_, &music_icon_menu_ready_},
            {"music_more", music_img_more_, &music_dsc_more_, &music_buf_more_, &music_icon_more_ready_},
            {kMusicVolumeIconNames[kMusicVolumeEntryIconIndex],
             music_img_volume_[kMusicVolumeEntryIconIndex],
             &music_volume_dscs_[kMusicVolumeEntryIconIndex],
             &music_volume_bufs_[kMusicVolumeEntryIconIndex],
             &music_volume_icon_ready_[kMusicVolumeEntryIconIndex]},
        };

        /* Decode all missing icons off the LVGL lock, then reveal them together. */
        bool any_decoded = false;
        for (const auto& slot : slots) {
            if (slot.ready == nullptr || *slot.ready || slot.img == nullptr) {
                continue;
            }
            if (owner_->LoadMmapIcon(slot.name, slot.dsc, slot.buf)) {
                any_decoded = true;
            }
        }

        if (!owner_->Lock(300)) {
            return;
        }
        if (!music_visible_) {
            owner_->Unlock();
            return;
        }
        for (const auto& slot : slots) {
            if (slot.ready == nullptr || *slot.ready || slot.img == nullptr) {
                continue;
            }
            if (slot.dsc != nullptr && slot.dsc->data != nullptr) {
                lv_image_set_src(slot.img, slot.dsc);
                *slot.ready = true;
            }
        }
        RefreshMusicControlIcons(false);
        const bool icons_ready =
            music_icon_last_ready_ && music_icon_next_ready_ &&
            (music_icon_start_ready_ || music_icon_stop_ready_) && music_icon_more_ready_ &&
            music_volume_icon_ready_[kMusicVolumeEntryIconIndex];
        if (icons_ready) {
            music_icons_warmed_ = true;
            if (music_tick_timer_ != nullptr) {
                esp_timer_stop(music_tick_timer_);
                esp_timer_start_periodic(music_tick_timer_, 500000);
            }
        }
        owner_->Unlock();
        (void)any_decoded;
    });
}

void BrookesiaSubPages::RefreshMusicPlaylistUi()
{
    if (!music_playlist_list_) {
        return;
    }
    if (music_tracks_.empty()) {
        if (music_playlist_title_) {
            lv_label_set_text(music_playlist_title_, Lang::Strings::MUSIC_SD_EMPTY_LIST);
        }
        lv_label_set_text(music_playlist_list_, "");
        return;
    }
    if (music_playlist_title_) {
        char title_buf[64];
        std::snprintf(title_buf, sizeof(title_buf), Lang::Strings::MUSIC_PLAYLIST_COUNT_FMT,
                      static_cast<unsigned>(music_tracks_.size()));
        lv_label_set_text(music_playlist_title_, title_buf);
    }
    std::string text;
    const int end = std::min(static_cast<int>(music_tracks_.size()), music_playlist_scroll_ + music_playlist_window_);
    for (int i = music_playlist_scroll_; i < end; ++i) {
        if (i > music_playlist_scroll_) {
            text += '\n';
        }
        if (music_tracks_[static_cast<size_t>(i)] == music_current_track_) {
            text += "▶  ";
        } else {
            text += "   ";
        }
        text += music_tracks_[static_cast<size_t>(i)];
    }
    lv_label_set_text(music_playlist_list_, text.c_str());
}

void BrookesiaSubPages::UpdateMusicDownloadUi()
{
    if (!music_download_visible_ || music_download_progress_label_ == nullptr) {
        return;
    }
    auto* esp_music = dynamic_cast<Esp32Music*>(Board::GetInstance().GetMusic());
    if (esp_music == nullptr) {
        lv_label_set_text(music_download_title_label_, Lang::Strings::MUSIC_DOWNLOAD);
        lv_label_set_text(music_download_progress_label_, Lang::Strings::UI_UNAVAILABLE);
        if (music_download_hint_label_) {
            lv_label_set_text(music_download_hint_label_, " ");
        }
        return;
    }
    const auto progress = esp_music->GetCurrentMusicDownloadProgress();
    lv_label_set_text(music_download_title_label_,
                      progress.title.empty() ? Lang::Strings::MUSIC_DOWNLOAD : progress.title.c_str());
    char progress_buf[96];
    if (progress.total_bytes > 0) {
        std::snprintf(progress_buf, sizeof(progress_buf), "%d%%  %u/%u KB", progress.percent,
                      static_cast<unsigned>(progress.received_bytes / 1024),
                      static_cast<unsigned>(progress.total_bytes / 1024));
    } else {
        std::snprintf(progress_buf, sizeof(progress_buf), "%d%%  %u KB", progress.percent,
                      static_cast<unsigned>(progress.received_bytes / 1024));
    }
    lv_label_set_text(music_download_progress_label_, progress_buf);
    if (music_download_hint_label_) {
        lv_label_set_text(music_download_hint_label_, progress.message.empty() ? Lang::Strings::MUSIC_DOWNLOADING
                                                                               : progress.message.c_str());
    }
    if (music_download_cancel_btn_) {
        if (progress.running) {
            lv_obj_remove_flag(music_download_cancel_btn_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(music_download_cancel_btn_, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void BrookesiaSubPages::ShowMusicDownloadProgress(bool show)
{
    music_download_visible_ = show;
    if (show) {
        music_more_visible_ = false;
        if (music_more_panel_) {
            lv_obj_add_flag(music_more_panel_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    ShowPage(music_download_panel_, show);
    SetMusicMainContentVisible(music_visible_ && !music_playlist_visible_ && !music_download_visible_);
    UpdateMusicDownloadUi();
}

void BrookesiaSubPages::OnMusicTick(void* arg)
{
    auto* self = static_cast<BrookesiaSubPages*>(arg);
    if (self == nullptr || !self->music_visible_) {
        return;
    }
    /*
     * Never call lv_async_call from esp_timer without the LVGL lock — that races the
     * LVGL worker's timer list and can permanently freeze UI (no redraw / touch / clock).
     * Route through Application::Schedule, then brief-lock for LVGL updates.
     */
    Application::GetInstance().Schedule([self]() {
        if (self == nullptr || !self->music_visible_ || self->owner_ == nullptr) {
            return;
        }
        if (self->owner_->Lock(100)) {
            self->UpdateMusicUi();
            self->owner_->Unlock();
        }
        if (!self->music_icons_warmed_) {
            self->ScheduleNextMusicIconLoad();
        }
    });
}

void BrookesiaSubPages::UpdateMusicUi()
{
    auto* music = Board::GetInstance().GetMusic();
    if (music != nullptr && music->MusicPlaying()) {
        const int64_t ms = music->GetPlayedTimeMs();
        if (ms >= 0 && !music_lyrics_.empty()) {
            for (size_t i = 0; i < music_lyrics_.size(); ++i) {
                if (music_lyrics_[i].first > static_cast<int>(ms)) {
                    music_lyric_index_ = static_cast<int>(i > 0 ? i - 1 : 0);
                    break;
                }
            }
        }
        music_paused_ = music->IsPaused();
    }
    if (music_download_visible_) {
        UpdateMusicDownloadUi();
    }
    RefreshMusicMainUi();
}

void BrookesiaSubPages::ShowMusic(bool show)
{
    if (show) {
        BuildMusicUi();
        DismissOthersExcept(music_page_);
        music_visible_ = true;
        music_playlist_visible_ = false;
        music_more_visible_ = false;
        music_download_visible_ = false;
        music_volume_popup_visible_ = false;
        music_volume_dragging_ = false;
        ShowPage(music_page_, true);
        ShowPage(music_playlist_panel_, false);
        ShowPage(music_more_panel_, false);
        ShowPage(music_download_panel_, false);
        ShowPage(music_volume_panel_, false);
        auto* music = Board::GetInstance().GetMusic();
        /* Online streaming does not need SD playlist scan (and TF_* uses stack). */
        if (music == nullptr || !music->IsOnlinePlayback()) {
            if (TF_IsSdCardMounted()) {
                RefreshMusicTracksFromSd();
            } else {
                SetMusicTracks({});
            }
        }
        if (music != nullptr) {
            music_paused_ = !music->MusicPlaying() || music->IsPaused();
        }
        if (auto* codec = Board::GetInstance().GetAudioCodec(); codec != nullptr) {
            music_volume_percent_ = std::clamp(codec->output_volume(), 0, 100);
        }
        music_show_cover_ = true;
        music_icons_warmed_ = false;
        music_icon_load_pending_ = false;
        /* First paint: shell only; control icons stay hidden until the batch load finishes. */
        SetMusicMainContentVisible(true, false);
        RefreshMusicCoverFromPlayer();
        if (music_title_label_ != nullptr) {
            lv_label_set_text(music_title_label_,
                              music_current_track_.empty() ? Lang::Strings::MUSIC_LOCAL
                                                           : music_current_track_.c_str());
        }
        if (music_time_label_ != nullptr) {
            lv_label_set_text(music_time_label_, "--:--");
        }
        if (music_tick_timer_) {
            esp_timer_start_periodic(music_tick_timer_, 500000);
        }
        const bool icons_already_ready =
            music_icon_last_ready_ && music_icon_next_ready_ &&
            (music_icon_start_ready_ || music_icon_stop_ready_) && music_icon_more_ready_ &&
            music_volume_icon_ready_[kMusicVolumeEntryIconIndex];
        if (icons_already_ready) {
            music_icons_warmed_ = true;
            RefreshMusicControlIcons(false);
        } else {
            /* Batch-decode all control icons on Application stack, then reveal together. */
            ScheduleNextMusicIconLoad();
        }
    } else {
        music_visible_ = false;
        music_playlist_visible_ = false;
        music_more_visible_ = false;
        music_download_visible_ = false;
        music_volume_popup_visible_ = false;
        music_volume_dragging_ = false;
        StopMusicCoverSpin();
        if (music_tick_timer_) {
            esp_timer_stop(music_tick_timer_);
        }
        /* Hide UI first — never join streaming threads under DisplayLock (blocks ring refresh). */
        ShowPage(music_page_, false);
        ShowPage(music_playlist_panel_, false);
        ShowPage(music_more_panel_, false);
        ShowPage(music_download_panel_, false);
        ShowPage(music_volume_panel_, false);
        music_cover_generation_++; /* cancel in-flight cover apply */
        auto* music = Board::GetInstance().GetMusic();
        if (music != nullptr && (music->MusicPlaying() || music->IsPaused())) {
            Application::GetInstance().Schedule([music]() {
                music->StopStreaming();
            });
        }
    }
}

void BrookesiaSubPages::SetMusicTracks(const std::vector<std::string>& tracks)
{
    music_tracks_ = tracks;
    if (music_track_index_ >= static_cast<int>(music_tracks_.size())) {
        music_track_index_ = 0;
    }
    RefreshMusicPlaylistUi();
}

void BrookesiaSubPages::RefreshMusicTracksFromSd()
{
    SetMusicTracks(TF_GetMp3TrackNames());
}

bool BrookesiaSubPages::TryStartLocalMusicPlayback()
{
    if (!TF_IsSdCardMounted()) {
        if (owner_ != nullptr) {
            owner_->ShowNotification(Lang::Strings::MUSIC_NO_SD_NOTIFY, 2500);
        }
        return false;
    }
    RefreshMusicTracksFromSd();
    if (music_tracks_.empty()) {
        if (owner_ != nullptr) {
            owner_->ShowNotification(Lang::Strings::MUSIC_NO_SD_MUSIC_NOTIFY, 2500);
        }
        return false;
    }
    if (music_track_index_ < 0 || static_cast<size_t>(music_track_index_) >= music_tracks_.size()) {
        music_track_index_ = 0;
    }
    music_current_track_ = music_tracks_[static_cast<size_t>(music_track_index_)];
    if (music_current_track_.empty()) {
        if (owner_ != nullptr) {
            owner_->ShowNotification(Lang::Strings::MUSIC_NO_SD_MUSIC_NOTIFY, 2500);
        }
        return false;
    }
    SyncMusicPlayback(music_current_track_, -1, true);
    ResetMusicCoverToDefault();
    return TF_Music_play_async(music_current_track_);
}

std::string BrookesiaSubPages::GetCurrentMusicTrackName() const
{
    if (music_tracks_.empty() || music_track_index_ < 0 ||
        static_cast<size_t>(music_track_index_) >= music_tracks_.size()) {
        return music_current_track_;
    }
    return music_tracks_[static_cast<size_t>(music_track_index_)];
}

void BrookesiaSubPages::SyncMusicPlayback(const std::string& song_name, int duration_seconds, bool is_playing)
{
    if (!song_name.empty()) {
        music_current_track_ = song_name;
        music_show_cover_ = true;
        for (size_t i = 0; i < music_tracks_.size(); ++i) {
            if (music_tracks_[i] == song_name) {
                music_track_index_ = static_cast<int>(i);
                break;
            }
        }
    }
    if (duration_seconds >= 0) {
        music_duration_sec_ = duration_seconds;
    }
    music_paused_ = !is_playing;
    RefreshMusicCoverFromPlayer();
    RefreshMusicMainUi();
}

bool BrookesiaSubPages::HandleMusicCoverLyricsSwipe(int sdx)
{
    auto* music = Board::GetInstance().GetMusic();
    if (music == nullptr || !music->IsOnlinePlayback()) {
        if (!music_show_cover_) {
            music_show_cover_ = true;
            SetMusicMainContentVisible(music_visible_ && !music_playlist_visible_ && !music_download_visible_);
        }
        return false;
    }
    const bool want_cover = sdx > 0;
    if (music_show_cover_ != want_cover) {
        /* Stop spin before flipping visibility — avoids Cache fault while LVGL redraws. */
        if (!want_cover) {
            StopMusicCoverSpin();
        }
        music_show_cover_ = want_cover;
        SetMusicMainContentVisible(music_visible_ && !music_playlist_visible_ && !music_download_visible_);
    }
    ESP_LOGI("MusicPage", "Online music view: %s", music_show_cover_ ? "cover" : "lyrics");
    return true;
}

void BrookesiaSubPages::MusicPrevious()
{
    if (music_tracks_.empty()) {
        return;
    }
    music_track_index_ = (music_track_index_ + static_cast<int>(music_tracks_.size()) - 1) %
                         static_cast<int>(music_tracks_.size());
    TryStartLocalMusicPlayback();
}

void BrookesiaSubPages::MusicNext()
{
    if (music_tracks_.empty()) {
        return;
    }
    music_track_index_ = (music_track_index_ + 1) % static_cast<int>(music_tracks_.size());
    TryStartLocalMusicPlayback();
}

void BrookesiaSubPages::MusicTogglePause()
{
    auto* music = Board::GetInstance().GetMusic();
    if (music == nullptr) {
        return;
    }
    if (music->MusicPlaying() && !music->IsPaused()) {
        music->Pause();
        music_paused_ = true;
    } else if (music->IsPaused()) {
        music->Resume();
        music_paused_ = false;
    } else {
        TryStartLocalMusicPlayback();
    }
    RefreshMusicControlIcons(false);
    UpdateMusicCoverSpinState();
}

int BrookesiaSubPages::MusicCycleVolumeLevel()
{
    /* Legacy API: open the volume popup instead of cycling icon levels. */
    ShowMusicVolumePopup(!music_volume_popup_visible_);
    return music_volume_percent_;
}

void BrookesiaSubPages::ApplyMusicVolumePopupUi(int percent, bool apply_codec)
{
    music_volume_percent_ = std::clamp(percent, 0, 100);
    if (apply_codec) {
        if (auto* codec = Board::GetInstance().GetAudioCodec(); codec != nullptr) {
            /* Transient: hardware only. NVS persist must not run on LVGL/PSRAM stack. */
            codec->SetOutputVolumeTransient(music_volume_percent_);
        }
    }
    if (music_volume_value_label_ != nullptr) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d", music_volume_percent_);
        lv_label_set_text(music_volume_value_label_, buf);
    }
    if (music_volume_fill_ != nullptr) {
        const int fill_w =
            std::max(0, (kVolPopupTrackW * music_volume_percent_ + 50) / 100);
        lv_obj_set_width(music_volume_fill_, fill_w);
        lv_obj_align(music_volume_fill_, LV_ALIGN_LEFT_MID, 0, 0);
    }
}

void BrookesiaSubPages::PersistMusicVolumeFromPopup()
{
    const int vol = music_volume_percent_;
    Application::GetInstance().Schedule([vol]() {
        if (auto* codec = Board::GetInstance().GetAudioCodec(); codec != nullptr) {
            codec->SetOutputVolume(vol);
        }
    });
}

int BrookesiaSubPages::MusicVolumePercentFromTouchX(int x) const
{
    if (music_volume_track_ == nullptr) {
        return music_volume_percent_;
    }
    const int track_left = (width_ - kVolPopupTrackW) / 2;
    const int rel = x - track_left;
    if (rel <= 0) {
        return 0;
    }
    if (rel >= kVolPopupTrackW) {
        return 100;
    }
    return (rel * 100 + kVolPopupTrackW / 2) / kVolPopupTrackW;
}

bool BrookesiaSubPages::HitMusicVolumeCard(int x, int y) const
{
    const int card_left = (width_ - kVolPopupCardW) / 2;
    const int card_right = card_left + kVolPopupCardW;
    const int card_top = (height_ - kVolPopupCardH) / 2;
    const int card_bottom = card_top + kVolPopupCardH;
    return x >= card_left && x <= card_right && y >= card_top && y <= card_bottom;
}

bool BrookesiaSubPages::HitMusicVolumeTrack(int x, int y) const
{
    /* Generous hit pad around the thin slider for finger drag. */
    const int track_left = (width_ - kVolPopupTrackW) / 2 - 12;
    const int track_right = track_left + kVolPopupTrackW + 24;
    const int card_top = (height_ - kVolPopupCardH) / 2;
    const int track_cy = card_top + 88 + kVolPopupTrackH / 2;
    return x >= track_left && x <= track_right && y >= track_cy - 28 && y <= track_cy + 28;
}

bool BrookesiaSubPages::HitMusicVolumeBackButton(int x, int y) const
{
    const int card_bottom = (height_ + kVolPopupCardH) / 2;
    const int btn_cx = width_ / 2;
    const int btn_cy = card_bottom - 14 - kVolPopupBackBtnH / 2;
    const int half_w = kVolPopupBackBtnW / 2 + 16;
    const int half_h = kVolPopupBackBtnH / 2 + 12;
    return x >= btn_cx - half_w && x <= btn_cx + half_w && y >= btn_cy - half_h && y <= btn_cy + half_h;
}

void BrookesiaSubPages::ShowMusicVolumePopup(bool show)
{
    if (music_page_ == nullptr) {
        return;
    }
    if (show) {
        if (music_more_visible_) {
            music_more_visible_ = false;
            ShowPage(music_more_panel_, false);
        }
        if (music_playlist_visible_) {
            music_playlist_visible_ = false;
            ShowPage(music_playlist_panel_, false);
        }
        if (auto* codec = Board::GetInstance().GetAudioCodec(); codec != nullptr) {
            music_volume_percent_ = std::clamp(codec->output_volume(), 0, 100);
        }
        music_volume_popup_visible_ = true;
        music_volume_dragging_ = false;
        ApplyMusicVolumePopupUi(music_volume_percent_, false);
        ShowPage(music_volume_panel_, true);
        if (music_volume_panel_ != nullptr) {
            lv_obj_move_foreground(music_volume_panel_);
        }
        SetMusicMainContentVisible(true, false);
        RefreshMusicControlIcons(false);
    } else {
        music_volume_popup_visible_ = false;
        music_volume_dragging_ = false;
        ShowPage(music_volume_panel_, false);
        RefreshMusicControlIcons(false);
        if (!music_icons_warmed_) {
            ScheduleNextMusicIconLoad();
        }
    }
}

bool BrookesiaSubPages::HandleMusicVolumeTouchPress(int x, int y)
{
    if (!music_volume_popup_visible_) {
        return false;
    }
    music_volume_dragging_ = false;
    if (HitMusicVolumeBackButton(x, y)) {
        return true;
    }
    if (HitMusicVolumeTrack(x, y)) {
        music_volume_dragging_ = true;
        ApplyMusicVolumePopupUi(MusicVolumePercentFromTouchX(x), true);
        return true;
    }
    return true;
}

bool BrookesiaSubPages::HandleMusicVolumeTouchMove(int x, int y)
{
    if (!music_volume_popup_visible_ || !music_volume_dragging_) {
        return false;
    }
    (void)y;
    ApplyMusicVolumePopupUi(MusicVolumePercentFromTouchX(x), true);
    return true;
}

bool BrookesiaSubPages::HandleMusicVolumeTouchRelease(int sx, int sy, int ex, int ey, int sdx, int sdy)
{
    if (!music_volume_popup_visible_) {
        return false;
    }
    const int tx = (ex >= 0) ? ex : sx;
    const int ty = (ey >= 0) ? ey : sy;
    const int adx = sdx >= 0 ? sdx : -sdx;
    const int ady = sdy >= 0 ? sdy : -sdy;
    constexpr int kTapSlop = 22;
    const bool tap = adx <= kTapSlop && ady <= kTapSlop;

    if (music_volume_dragging_) {
        ApplyMusicVolumePopupUi(MusicVolumePercentFromTouchX(tx), true);
        music_volume_dragging_ = false;
        PersistMusicVolumeFromPopup();
        return true;
    }

    /* Explicit back button — primary way to leave the popup. */
    if (tap && (HitMusicVolumeBackButton(tx, ty) || HitMusicVolumeBackButton(sx, sy))) {
        PersistMusicVolumeFromPopup();
        ShowMusicVolumePopup(false);
        return true;
    }

    /* Tap outside the card also closes. */
    if (tap && !HitMusicVolumeCard(tx, ty)) {
        PersistMusicVolumeFromPopup();
        ShowMusicVolumePopup(false);
        return true;
    }

    if (HitMusicVolumeTrack(tx, ty)) {
        ApplyMusicVolumePopupUi(MusicVolumePercentFromTouchX(tx), true);
        PersistMusicVolumeFromPopup();
    }
    return true;
}

void BrookesiaSubPages::ToggleMusicPlaylist()
{
    if (music_volume_popup_visible_) {
        ShowMusicVolumePopup(false);
    }
    const bool opening = !music_playlist_visible_;
    if (opening) {
        RefreshMusicTracksFromSd();
        music_playlist_scroll_ = 0;
    }
    music_playlist_visible_ = !music_playlist_visible_;
    ShowPage(music_playlist_panel_, music_playlist_visible_);
    SetMusicMainContentVisible(music_visible_ && !music_playlist_visible_ && !music_download_visible_);
    if (music_playlist_visible_) {
        RefreshMusicPlaylistUi();
    }
}

void BrookesiaSubPages::ToggleMusicMoreMenu()
{
    if (music_volume_popup_visible_) {
        ShowMusicVolumePopup(false);
    }
    music_more_visible_ = !music_more_visible_;
    if (music_more_panel_) {
        ShowPage(music_more_panel_, music_more_visible_);
    }
    auto* esp_music = dynamic_cast<Esp32Music*>(Board::GetInstance().GetMusic());
    const bool downloading = esp_music != nullptr && esp_music->IsMusicFileDownloading();
    if (music_more_progress_btn_) {
        if (downloading) {
            lv_obj_remove_flag(music_more_progress_btn_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(music_more_progress_btn_, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

bool BrookesiaSubPages::HandleMusicPlaylistTouch(int sdy, int sx, int sy, int ex, int ey)
{
    if (!music_playlist_visible_) {
        return false;
    }
    const int tx = (ex >= 0) ? ex : sx;
    const int ty = (ey >= 0) ? ey : sy;

    if (HitMusicPlaylistBackButton(tx, ty, width_, height_)) {
        ToggleMusicPlaylist();
        return true;
    }

    const int cx = width_ / 2;
    const int cy = height_ / 2 + kPlaylistTopY;
    const int left = cx - kPlaylistW / 2;
    const int right = cx + kPlaylistW / 2;
    const int top = cy - kPlaylistH / 2;
    const int bottom = cy + kPlaylistH / 2;
    const bool inside = tx >= left && tx <= right && ty >= top && ty <= bottom;
    if (!inside) {
        if (HitMusicPlaylistBottomGestureBand(tx, ty, height_)) {
            return true;
        }
        return false;
    }

    constexpr int kMinScrollSwipe = 35;
    if (sdy <= -kMinScrollSwipe || sdy >= kMinScrollSwipe) {
        const int delta = (sdy <= -kMinScrollSwipe) ? 1 : -1;
        const int max_scroll =
            std::max(0, static_cast<int>(music_tracks_.size()) - music_playlist_window_);
        music_playlist_scroll_ = std::max(0, std::min(max_scroll, music_playlist_scroll_ + delta));
        RefreshMusicPlaylistUi();
        return true;
    }

    const int list_top = top + kPlaylistTitleH + kPlaylistPadY;
    const int y_in_list = ty - list_top;
    if (y_in_list < 0) {
        return true;
    }
    const int row = y_in_list / kPlaylistLineH;
    const int idx = music_playlist_scroll_ + row;
    if (idx < 0 || idx >= static_cast<int>(music_tracks_.size())) {
        return true;
    }
    const std::string& track = music_tracks_[static_cast<size_t>(idx)];
    if (!track.empty()) {
        music_track_index_ = idx;
        SyncMusicPlayback(track, -1, true);
        TF_Music_play_async(track);
        RefreshMusicPlaylistUi();
    }
    return true;
}

bool BrookesiaSubPages::HandleMusicMoreMenuTouch(int sx, int sy, int ex, int ey)
{
    const int tx = (ex >= 0) ? ex : sx;
    const int ty = (ey >= 0) ? ey : sy;
    if (!music_more_visible_) {
        return false;
    }
    auto* esp_music = dynamic_cast<Esp32Music*>(Board::GetInstance().GetMusic());
    const bool downloading = esp_music != nullptr && esp_music->IsMusicFileDownloading();
    /* Panel: BOTTOM_MID (kMorePanelX, kMorePanelBottomY), size kMoreCardW x kMoreCardH. */
    const int panel_cx = width_ / 2 + kMorePanelX;
    const int panel_bottom = height_ + kMorePanelBottomY;
    const int left = panel_cx - kMoreCardW / 2;
    const int top = panel_bottom - kMoreCardH;
    const bool inside = tx >= left && tx <= (left + kMoreCardW) && ty >= top && ty <= (top + kMoreCardH);
    if (!inside) {
        ToggleMusicMoreMenu();
        return true;
    }
    const int row = (ty - top) / kMoreBtnH;
    if (row <= 0) {
        ToggleMusicMoreMenu();
        ToggleMusicPlaylist();
        return true;
    }
    if (row == 1) {
        if (esp_music != nullptr) {
            if (esp_music->StartDownloadCurrentMusicToSdcardAsync()) {
                ToggleMusicMoreMenu();
                ShowMusicDownloadProgress(true);
                return true;
            }
            const auto progress = esp_music->GetCurrentMusicDownloadProgress();
            if (progress.message == Lang::Strings::MUSIC_4G_UNAVAILABLE) {
                if (owner_ != nullptr) {
                    owner_->ShowNotification(progress.message.c_str(), 2500);
                }
                ToggleMusicMoreMenu();
                return true;
            }
            if (progress.success && progress.message == Lang::Strings::MUSIC_ALREADY_LOCAL) {
                if (owner_ != nullptr) {
                    owner_->ShowNotification(progress.message.c_str(), 2500);
                }
                ToggleMusicMoreMenu();
                return true;
            }
            if (!progress.message.empty() && owner_ != nullptr) {
                owner_->ShowNotification(progress.message.c_str(), 3500);
            }
        }
        ToggleMusicMoreMenu();
        return true;
    }
    if (downloading) {
        ToggleMusicMoreMenu();
        ShowMusicDownloadProgress(true);
        return true;
    }
    ToggleMusicMoreMenu();
    return true;
}

bool BrookesiaSubPages::HandleMusicDownloadTouch(int sx, int sy, int ex, int ey)
{
    if (!music_download_visible_) {
        return false;
    }
    const int tx = (ex >= 0) ? ex : sx;
    const int ty = (ey >= 0) ? ey : sy;
    if (HitRect(tx, ty, width_ / 2 - 70, height_ / 2 + 82, 110, 48)) {
        if (auto* esp_music = dynamic_cast<Esp32Music*>(Board::GetInstance().GetMusic()); esp_music != nullptr) {
            esp_music->CancelCurrentMusicDownload();
        }
        UpdateMusicDownloadUi();
        return true;
    }
    if (HitRect(tx, ty, width_ / 2 + 70, height_ / 2 + 82, 110, 48)) {
        ShowMusicDownloadProgress(false);
        return true;
    }
    return true;
}

bool BrookesiaSubPages::LoadMusicLyricsFromFile(const std::string& lrc_path)
{
    music_lyrics_.clear();
    music_lyric_index_ = 0;
    std::ifstream in(lrc_path);
    if (!in.is_open()) {
        return false;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (line.size() < 10 || line[0] != '[') {
            continue;
        }
        int min = 0;
        int sec = 0;
        int ms = 0;
        if (std::sscanf(line.c_str(), "[%d:%d.%d]", &min, &sec, &ms) != 3) {
            continue;
        }
        const int t_ms = min * 60000 + sec * 1000 + ms * 10;
        const size_t rb = line.find(']');
        if (rb == std::string::npos || rb + 1 >= line.size()) {
            continue;
        }
        music_lyrics_.emplace_back(t_ms, line.substr(rb + 1));
    }
    RefreshMusicMainUi();
    return !music_lyrics_.empty();
}

void BrookesiaSubPages::SetMusicLyricsFromTimestampedLines(const std::vector<std::pair<int, std::string>>& lines)
{
    music_lyrics_ = lines;
    music_lyric_index_ = 0;
    RefreshMusicMainUi();
}

void BrookesiaSubPages::ClearMusicLyrics()
{
    music_lyrics_.clear();
    music_lyric_index_ = 0;
    RefreshMusicMainUi();
}

}  // namespace vocat
