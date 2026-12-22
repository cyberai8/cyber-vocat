#include "emote_display.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>

#include <esp_err.h>
#include <esp_log.h>
#include <esp_timer.h>

#include "board.h"
#include "assets/lang_config.h"
#include "audio/audio_codec.h"
#include "music.h"
#include "boards/common/esp32_music.h"
#include "boards/common/TF_menthod.h"

namespace emote {

namespace {
static const char* TAG = "EmoteMusicPage";
constexpr std::array<const char*, 4> kMusicVolumeIconNames = {
    "volumeCross", "volumeLow", "volumeMiddle", "volumeHigh"
};
constexpr std::array<int, 4> kMusicVolumeLevels = {0, 33, 66, 99};

int MusicVolumeIndexForPercent(int volume)
{
    volume = std::max(0, std::min(100, volume));
    int best_index = 0;
    int best_diff = std::abs(volume - kMusicVolumeLevels[0]);
    for (size_t i = 1; i < kMusicVolumeLevels.size(); ++i) {
        const int diff = std::abs(volume - kMusicVolumeLevels[i]);
        if (diff < best_diff) {
            best_diff = diff;
            best_index = static_cast<int>(i);
        }
    }
    return best_index;
}

// 歌词与音频之间的人工微调（毫秒）。正值=歌词更早出现（适合 K 歌预读），
// 负值=歌词更晚。Esp32Music::GetPlayedTimeMs() 已在内部减去 ~600ms 缓冲
// 延迟，所以这里默认为 0；如果实测仍偏，把这个值±100~300 试试即可。
constexpr int kLyricFineTuneMs = 600;

// 从底层 Music 取真实播放进度（毫秒）；不可用时回退到软件计时器，
// 保证哪怕 Music 没接入也不至于完全停摆。
int64_t QueryAudioProgressMs(int fallback_seconds)
{
    auto* music = Board::GetInstance().GetMusic();
    if (music != nullptr) {
        const int64_t ms = music->GetPlayedTimeMs();
        if (ms >= 0) {
            return ms;
        }
    }
    return static_cast<int64_t>(fallback_seconds) * 1000;
}

// ===== Music playlist overlay layout (centered, scrollable) =====
constexpr int kPlaylistW = 304;
constexpr int kPlaylistH = 214;
constexpr int kPlaylistTitleH = 34;
constexpr int kPlaylistLineH = 28;
constexpr int kPlaylistTopY = -18;
constexpr int kPlaylistPadX = 20;
constexpr int kPlaylistPadY = 12;
constexpr int kPlaylistBackBtnW = 120;
constexpr int kPlaylistBackBtnH = 44;
constexpr int kPlaylistBackBtnBottom = 22;  // 距屏幕底边（视觉）
// 触摸热区比按钮本体更大，避免点在文字边缘无响应
constexpr int kPlaylistBackTouchPadX = 55;
constexpr int kPlaylistBackTouchPadY = 28;
constexpr int kPlaylistBackTouchBottom = 10;  // 热区更贴底边

static bool HitMusicPlaylistBackButton(int tx, int ty, int screen_w, int screen_h)
{
    const int cx = screen_w / 2;
    const int cy = screen_h - kPlaylistBackTouchBottom -
                   (kPlaylistBackBtnH / 2 + kPlaylistBackTouchPadY);
    const int half_w = kPlaylistBackBtnW / 2 + kPlaylistBackTouchPadX;
    const int half_h = kPlaylistBackBtnH / 2 + kPlaylistBackTouchPadY;
    return tx >= (cx - half_w) && tx <= (cx + half_w) &&
           ty >= (cy - half_h) && ty <= (cy + half_h);
}

/** 歌单打开时底部仍可能命中音量/更多幽灵热区，整块吞掉避免误触。 */
static bool HitMusicPlaylistBottomGestureBand(int tx, int ty, int screen_h)
{
    (void)tx;
    return ty >= (screen_h - 88);
}

[[maybe_unused]] static std::string BuildPlaylistText(const std::vector<std::string>& tracks, int scroll, int window, const std::string& current)
{
    if (tracks.empty()) {
        return Lang::Strings::MUSIC_SD_EMPTY_PAREN;
    }
    if (scroll < 0) scroll = 0;
    if (window <= 0) window = 1;
    if (scroll > static_cast<int>(tracks.size()) - 1) scroll = static_cast<int>(tracks.size()) - 1;

    const int end = std::min(static_cast<int>(tracks.size()), scroll + window);
    std::string out;
    out.reserve(512);
    for (int i = scroll; i < end; ++i) {
        const std::string& name = tracks[static_cast<size_t>(i)];
        const bool is_cur = (!current.empty() && name == current);
        // 每一行都居中显示：不加前缀空格，当前曲目用左右箭头包起来（仍然居中）。
        if (is_cur) {
            out += "▶ ";
            out += name;
            out += " ◀";
        } else {
            out += name;
        }
        if (i != end - 1) out += "\n";
    }
    return out;
}

static std::string BuildPlaylistTextV2(const std::vector<std::string>& tracks, int scroll, int window, const std::string& current)
{
    if (tracks.empty()) {
        return Lang::Strings::MUSIC_SD_EMPTY_LIST;
    }
    scroll = std::max(0, std::min(scroll, static_cast<int>(tracks.size()) - 1));
    window = std::max(1, window);
    const int end = std::min(static_cast<int>(tracks.size()), scroll + window);
    std::string out;
    out.reserve(512);
    for (int i = scroll; i < end; ++i) {
        const std::string& name = tracks[static_cast<size_t>(i)];
        const bool is_cur = (!current.empty() && name == current);
        out += is_cur ? "▶  " : "   ";
        out += name;
        if (i != end - 1) {
            out += "\n";
        }
    }
    return out;
}

bool TryLoadMusicIcon(emote_handle_t handle, gfx_obj_t* obj, const char* icon_name,
    void** cache_ptr, gfx_image_dsc_t* dsc)
{
    if (handle == nullptr || obj == nullptr || icon_name == nullptr || cache_ptr == nullptr || dsc == nullptr) {
        return false;
    }
    const esp_err_t ret = emote_set_custom_icon_image(handle, obj, icon_name, cache_ptr, dsc, false);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "TryLoadMusicIcon failed: %s (%s)", icon_name, esp_err_to_name(ret));
        return false;
    }
    return true;
}
} // namespace

void EmoteDisplay::EnsureMusicIconsLoadedUnderLock()
{
    if (!emote_handle_ || !music_ui_built_) {
        return;
    }
    if (!music_icon_last_ready_ && music_icon_last_ != nullptr) {
        music_icon_last_ready_ = TryLoadMusicIcon(emote_handle_, music_icon_last_, "music_last",
                                                  &music_icon_cache_last_, &music_icon_dsc_last_);
    }
    if (!music_icon_next_ready_ && music_icon_next_ != nullptr) {
        music_icon_next_ready_ = TryLoadMusicIcon(emote_handle_, music_icon_next_, "music_next",
                                                  &music_icon_cache_next_, &music_icon_dsc_next_);
    }
    if (!music_icon_start_ready_ && music_icon_start_ != nullptr) {
        music_icon_start_ready_ = TryLoadMusicIcon(emote_handle_, music_icon_start_, "music_start",
                                                   &music_icon_cache_start_, &music_icon_dsc_start_);
    }
    if (!music_icon_stop_ready_ && music_icon_stop_ != nullptr) {
        music_icon_stop_ready_ = TryLoadMusicIcon(emote_handle_, music_icon_stop_, "music_stop",
                                                  &music_icon_cache_stop_, &music_icon_dsc_stop_);
    }
    if (!music_icon_menu_ready_ && music_icon_menu_ != nullptr) {
        music_icon_menu_ready_ = TryLoadMusicIcon(emote_handle_, music_icon_menu_, "music_menu",
                                                 &music_icon_cache_menu_, &music_icon_dsc_menu_);
    }
    if (!music_icon_more_ready_ && music_icon_more_ != nullptr) {
        music_icon_more_ready_ = TryLoadMusicIcon(emote_handle_, music_icon_more_, "music_more",
                                                 &music_icon_cache_more_, &music_icon_dsc_more_);
    }
    for (size_t i = 0; i < kMusicVolumeIconNames.size(); ++i) {
        if (!music_volume_icon_ready_[i] && music_icon_volume_objs_[i] != nullptr) {
            music_volume_icon_ready_[i] = TryLoadMusicIcon(emote_handle_, music_icon_volume_objs_[i],
                                                           kMusicVolumeIconNames[i],
                                                           &music_volume_icon_caches_[i],
                                                           &music_volume_icon_dscs_[i]);
        }
    }
}

void EmoteDisplay::SyncMusicIconVisibilityUnderLock(bool page_visible, bool main_visible)
{
    EnsureMusicIconsLoadedUnderLock();
    const bool controls_visible = page_visible && main_visible;
    if (music_icon_last_) {
        gfx_obj_set_visible(music_icon_last_, controls_visible && music_icon_last_ready_);
    }
    if (music_icon_next_) {
        gfx_obj_set_visible(music_icon_next_, controls_visible && music_icon_next_ready_);
    }
    if (music_icon_start_) {
        gfx_obj_set_visible(music_icon_start_, controls_visible && music_paused_ && music_icon_start_ready_);
    }
    if (music_icon_stop_) {
        gfx_obj_set_visible(music_icon_stop_, controls_visible && !music_paused_ && music_icon_stop_ready_);
    }
    for (size_t i = 0; i < music_icon_volume_objs_.size(); ++i) {
        if (music_icon_volume_objs_[i] != nullptr) {
            gfx_obj_set_visible(music_icon_volume_objs_[i],
                                controls_visible && (static_cast<int>(i) == music_volume_level_index_) &&
                                music_volume_icon_ready_[i]);
        }
    }
    if (music_icon_menu_) {
        gfx_obj_set_visible(music_icon_menu_, controls_visible && !music_download_progress_visible_ &&
                                           music_icon_menu_ready_);
    }
    if (music_icon_more_) {
        gfx_obj_set_visible(music_icon_more_, controls_visible && !music_download_progress_visible_ &&
                                           music_icon_more_ready_);
    }
}

void EmoteDisplay::ApplyMusicIconLayout()
{
    // IMAGE 按资源头里的 w/h 原尺寸绘制；gfx_obj_set_size 对 IMAGE 无效。
    // 底部 menu/more/音量为 32x32 资源，主控为 64x64；此处只重算对齐。
    constexpr int kCtrlIconY = 26;
    constexpr int kBottomIconY = -42;

    if (music_icon_last_) {
        gfx_obj_align(music_icon_last_, GFX_ALIGN_CENTER, -110, kCtrlIconY);
    }
    if (music_icon_start_) {
        gfx_obj_align(music_icon_start_, GFX_ALIGN_CENTER, 0, kCtrlIconY);
    }
    if (music_icon_stop_) {
        gfx_obj_align(music_icon_stop_, GFX_ALIGN_CENTER, 0, kCtrlIconY);
    }
    if (music_icon_next_) {
        gfx_obj_align(music_icon_next_, GFX_ALIGN_CENTER, 110, kCtrlIconY);
    }
    for (auto* vol_icon : music_icon_volume_objs_) {
        if (vol_icon != nullptr) {
            gfx_obj_align(vol_icon, GFX_ALIGN_BOTTOM_MID, -80, kBottomIconY);
        }
    }
    if (music_icon_menu_) {
        gfx_obj_align(music_icon_menu_, GFX_ALIGN_BOTTOM_MID, 0, kBottomIconY);
    }
    if (music_icon_more_) {
        gfx_obj_align(music_icon_more_, GFX_ALIGN_BOTTOM_MID, 80, kBottomIconY);
    }
}

void EmoteDisplay::DeferredBuildMusicUiCallback(void* user_data)
{
    auto* self = static_cast<EmoteDisplay*>(user_data);
    if (!self || !self->gfx_core_handle_) {
        return;
    }
    self->BuildMusicUi();
    self->ShowMusicPage(false);
    if (self->music_ui_defer_timer_) {
        gfx_timer_pause(self->music_ui_defer_timer_);
        gfx_timer_set_repeat_count(self->music_ui_defer_timer_, 0);
    }
}

namespace {
constexpr int kMusicBackMenuW = 156;
constexpr int kMusicBackMenuH = 34;
constexpr int kMusicBackMenuBottom = 6;
} // namespace

void EmoteDisplay::BuildMusicUi()
{
    if (music_ui_built_ || !emote_handle_) {
        return;
    }

    music_back_menu_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_back_menu");
    music_title_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_title");
    music_time_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_time");
    music_ctrl_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_ctrl");
    music_bottom_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_bottom");
    music_lyric_prev_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_lyric_prev");
    music_lyric_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_lyric");
    music_lyric_next_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_lyric_next");
    // 歌单弹层（默认隐藏，点击底部中间按钮展开/收起）
    music_playlist_mask_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_playlist_mask");
    music_playlist_bg_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_playlist_bg");
    music_playlist_title_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_playlist_title");
    music_playlist_list_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_playlist_list");
    music_playlist_back_btn_ =
        emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_playlist_back");
    music_icon_last_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_IMAGE, "xiaozhi_music_icon_last");
    music_icon_next_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_IMAGE, "xiaozhi_music_icon_next");
    music_icon_start_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_IMAGE, "xiaozhi_music_icon_start");
    music_icon_stop_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_IMAGE, "xiaozhi_music_icon_stop");
    music_icon_menu_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_IMAGE, "xiaozhi_music_icon_menu");
    music_icon_more_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_IMAGE, "xiaozhi_music_icon_more");
    music_icon_volume_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_IMAGE, "xiaozhi_music_icon_volume");
    // More menu is created after the playback controls so its opaque card covers
    // only the right-side area it occupies, without hiding the rest of the controls.
    music_more_bg_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_more_bg");
    music_more_download_btn_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_more_download");
    music_more_progress_btn_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_more_progress");
    music_download_mask_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_download_mask");
    music_download_bg_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_download_bg");
    music_download_title_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_download_title");
    music_download_progress_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_download_progress");
    music_download_hint_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_download_hint");
    music_download_cancel_btn_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_download_cancel");
    music_download_exit_btn_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_download_exit");
    music_notice_bg_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_notice_bg");
    music_notice_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_music_notice_label");
    if (music_back_menu_label_ == nullptr ||
        music_title_label_ == nullptr || music_time_label_ == nullptr ||
        music_ctrl_label_ == nullptr || music_bottom_label_ == nullptr ||
        music_lyric_prev_label_ == nullptr || music_lyric_label_ == nullptr || music_lyric_next_label_ == nullptr ||
        music_playlist_mask_ == nullptr || music_playlist_bg_ == nullptr ||
        music_playlist_title_ == nullptr || music_playlist_list_ == nullptr ||
        music_playlist_back_btn_ == nullptr ||
        music_more_bg_ == nullptr || music_more_download_btn_ == nullptr || music_more_progress_btn_ == nullptr ||
        music_download_mask_ == nullptr || music_download_bg_ == nullptr || music_download_title_ == nullptr ||
        music_download_progress_ == nullptr || music_download_hint_ == nullptr ||
        music_download_cancel_btn_ == nullptr || music_download_exit_btn_ == nullptr ||
        music_notice_bg_ == nullptr || music_notice_label_ == nullptr ||
        music_icon_last_ == nullptr || music_icon_next_ == nullptr || music_icon_start_ == nullptr ||
        music_icon_stop_ == nullptr || music_icon_menu_ == nullptr || music_icon_more_ == nullptr ||
        music_icon_volume_ == nullptr) {
        ESP_LOGE(TAG, "BuildMusicUi: failed to create music ui objects");
        return;
    }

    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }
    gfx_obj_set_visible(music_icon_volume_, false); // 占位对象

    // 字体在这里 *先不* set —— BuildMusicUi 可能比 emote_apply_fonts 还早，
    // 此时 emote_get_text_font 返回 NULL，会被 GetClockCjkFont 回退成
    // basic 子集字体，导致"毛/易/名/人"等汉字渲染为空。
    // 真正 apply 字体在 ShowMusicPage(show=true) 中、由
    // music_label_font_applied_ 标志位控制，确保每次进音乐页都尝试拉一次
    // 真字体直到成功为止。

    gfx_obj_align(music_back_menu_label_, GFX_ALIGN_BOTTOM_MID, 0, -kMusicBackMenuBottom);
    gfx_obj_set_size(music_back_menu_label_, kMusicBackMenuW, kMusicBackMenuH);
    gfx_label_set_long_mode(music_back_menu_label_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(music_back_menu_label_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_vertical_align(music_back_menu_label_, 1);
    gfx_label_set_color(music_back_menu_label_, GFX_COLOR_HEX(0xDCE4F0));
    gfx_label_set_text(music_back_menu_label_, Lang::Strings::UI_BACK_MENU);
    gfx_obj_set_visible(music_back_menu_label_, false);

    const uint16_t w = static_cast<uint16_t>(width_ > 16 ? width_ - 16 : width_);
    gfx_obj_align(music_title_label_, GFX_ALIGN_TOP_MID, 0, 18);
    gfx_obj_set_size(music_title_label_, w, 44);
    gfx_label_set_long_mode(music_title_label_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(music_title_label_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_color(music_title_label_, GFX_COLOR_HEX(0xF1F3F7));
    gfx_label_set_text(music_title_label_, "");
    gfx_obj_set_visible(music_title_label_, false);

    gfx_obj_align(music_ctrl_label_, GFX_ALIGN_CENTER, 0, -2);
    gfx_obj_set_size(music_ctrl_label_, w, 90);
    gfx_label_set_long_mode(music_ctrl_label_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(music_ctrl_label_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_color(music_ctrl_label_, GFX_COLOR_HEX(0xE8EBF2));
    gfx_label_set_text(music_ctrl_label_, "");
    gfx_obj_set_visible(music_ctrl_label_, false);

    gfx_obj_align(music_time_label_, GFX_ALIGN_CENTER, 0, 76);
    gfx_obj_set_size(music_time_label_, w, 28);
    gfx_label_set_long_mode(music_time_label_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(music_time_label_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_color(music_time_label_, GFX_COLOR_HEX(0xC0C7D1));
    gfx_label_set_text(music_time_label_, "");
    gfx_obj_set_visible(music_time_label_, false);

    gfx_obj_align(music_bottom_label_, GFX_ALIGN_BOTTOM_MID, 0, -26);
    gfx_obj_set_size(music_bottom_label_, w, 34);
    gfx_label_set_long_mode(music_bottom_label_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(music_bottom_label_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_color(music_bottom_label_, GFX_COLOR_HEX(0xD0D5DF));
    gfx_label_set_text(music_bottom_label_, "");
    gfx_obj_set_visible(music_bottom_label_, false);

    // 三行歌词展示：放在控制图标上方。中间行高亮为当前行，上下行为预览。
    // 设计目标：不遮挡顶部标题、不与三键控制区重叠。
    constexpr int kLyricLineH = 28;
    // 歌词三行整体上移一点，避免和下移后的控制区/时间重叠
    constexpr int kLyricCenterY = -74;  // 三行的中间行相对屏幕中心的位置
    gfx_obj_align(music_lyric_prev_label_, GFX_ALIGN_CENTER, 0, kLyricCenterY - kLyricLineH);
    gfx_obj_set_size(music_lyric_prev_label_, w, kLyricLineH);
    gfx_label_set_long_mode(music_lyric_prev_label_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(music_lyric_prev_label_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_color(music_lyric_prev_label_, GFX_COLOR_HEX(0x7E8794));
    gfx_label_set_text(music_lyric_prev_label_, "");
    gfx_obj_set_visible(music_lyric_prev_label_, false);

    gfx_obj_align(music_lyric_label_, GFX_ALIGN_CENTER, 0, kLyricCenterY);
    gfx_obj_set_size(music_lyric_label_, w, kLyricLineH);
    // 当前行歌词过长时横向滚动显示（跑马灯）
    gfx_label_set_long_mode(music_lyric_label_, GFX_LABEL_LONG_SCROLL);
    gfx_label_set_text_align(music_lyric_label_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_color(music_lyric_label_, GFX_COLOR_HEX(0xF1F3F7));  // 当前行高亮
    gfx_label_set_text(music_lyric_label_, "");
    gfx_obj_set_visible(music_lyric_label_, false);

    gfx_obj_align(music_lyric_next_label_, GFX_ALIGN_CENTER, 0, kLyricCenterY + kLyricLineH);
    gfx_obj_set_size(music_lyric_next_label_, w, kLyricLineH);
    gfx_label_set_long_mode(music_lyric_next_label_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(music_lyric_next_label_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_color(music_lyric_next_label_, GFX_COLOR_HEX(0x7E8794));
    gfx_label_set_text(music_lyric_next_label_, "");
    gfx_obj_set_visible(music_lyric_next_label_, false);

    // ===== Playlist overlay (centered) =====
    // Full-screen mask to hide the playing UI under the playlist.
    gfx_obj_align(music_playlist_mask_, GFX_ALIGN_CENTER, 0, 0);
    gfx_obj_set_size(music_playlist_mask_, width_, height_);
    gfx_label_set_long_mode(music_playlist_mask_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(music_playlist_mask_, GFX_TEXT_ALIGN_CENTER);
    // 纯黑遮罩（无 alpha 能力时只能用实色遮住）
    gfx_label_set_color(music_playlist_mask_, GFX_COLOR_HEX(0x000000));
    gfx_label_set_bg_color(music_playlist_mask_, GFX_COLOR_HEX(0x000000));
    gfx_label_set_bg_enable(music_playlist_mask_, true);
    gfx_label_set_text(music_playlist_mask_, " ");
    gfx_obj_set_visible(music_playlist_mask_, false);

    // Background card: use a label as a solid rectangle (text is a single space).
    gfx_obj_align(music_playlist_bg_, GFX_ALIGN_CENTER, 0, kPlaylistTopY);
    gfx_obj_set_size(music_playlist_bg_, kPlaylistW, kPlaylistH);
    gfx_label_set_long_mode(music_playlist_bg_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(music_playlist_bg_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_color(music_playlist_bg_, GFX_COLOR_HEX(0x101318));
    gfx_label_set_bg_color(music_playlist_bg_, GFX_COLOR_HEX(0x101318));
    gfx_label_set_bg_enable(music_playlist_bg_, true);
    gfx_label_set_text(music_playlist_bg_, " ");
    gfx_obj_set_visible(music_playlist_bg_, false);

    gfx_obj_align(music_playlist_title_, GFX_ALIGN_CENTER, 0,
                  kPlaylistTopY - (kPlaylistH / 2) + (kPlaylistTitleH / 2) + kPlaylistPadY);
    gfx_obj_set_size(music_playlist_title_, kPlaylistW - 2 * kPlaylistPadX, kPlaylistTitleH);
    gfx_label_set_long_mode(music_playlist_title_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(music_playlist_title_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_color(music_playlist_title_, GFX_COLOR_HEX(0xF2F4F8));
    gfx_label_set_text(music_playlist_title_, Lang::Strings::MUSIC_PLAYLIST_TITLE);
    gfx_obj_set_visible(music_playlist_title_, false);

    // 列表区域居中到卡片内部（而不是直接用 titleH/2），否则看起来会偏上
    {
        const int list_h = kPlaylistH - kPlaylistTitleH - 2 * kPlaylistPadY;
        const int list_center_y = kPlaylistTopY - (kPlaylistH / 2) + kPlaylistPadY + kPlaylistTitleH + (list_h / 2);
        gfx_obj_align(music_playlist_list_, GFX_ALIGN_CENTER, 0, list_center_y);
    }
    gfx_obj_set_size(music_playlist_list_, kPlaylistW - 2 * kPlaylistPadX, kPlaylistH - kPlaylistTitleH - 2 * kPlaylistPadY);
    gfx_label_set_long_mode(music_playlist_list_, GFX_LABEL_LONG_CLIP);
    // 每一行都放在屏幕正中间
    gfx_label_set_text_align(music_playlist_list_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_text_align(music_playlist_list_, GFX_TEXT_ALIGN_LEFT);
    gfx_label_set_color(music_playlist_list_, GFX_COLOR_HEX(0xD7DCE6));
    gfx_label_set_text(music_playlist_list_, " ");
    gfx_obj_set_visible(music_playlist_list_, false);

    gfx_obj_align(music_playlist_back_btn_, GFX_ALIGN_BOTTOM_MID, 0, -kPlaylistBackBtnBottom);
    gfx_obj_set_size(music_playlist_back_btn_, kPlaylistBackBtnW, kPlaylistBackBtnH);
    gfx_label_set_long_mode(music_playlist_back_btn_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(music_playlist_back_btn_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_color(music_playlist_back_btn_, GFX_COLOR_HEX(0xE8EBF2));
    gfx_label_set_bg_color(music_playlist_back_btn_, GFX_COLOR_HEX(0x2A3140));
    gfx_label_set_bg_opa(music_playlist_back_btn_, 255);
    gfx_label_set_bg_enable(music_playlist_back_btn_, true);
    gfx_label_set_vertical_align(music_playlist_back_btn_, 1);
    gfx_label_set_text(music_playlist_back_btn_, Lang::Strings::UI_BACK);
    gfx_obj_set_visible(music_playlist_back_btn_, false);

    // ===== More menu (bottom-left small window, no overlay) =====
    constexpr int kMoreCardW = 140;
    constexpr int kMoreCardH = 92;
    gfx_obj_align(music_more_bg_, GFX_ALIGN_BOTTOM_RIGHT, -10, -70);
    gfx_obj_set_size(music_more_bg_, kMoreCardW, kMoreCardH);
    gfx_label_set_long_mode(music_more_bg_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(music_more_bg_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_color(music_more_bg_, GFX_COLOR_HEX(0x121417));
    gfx_label_set_bg_color(music_more_bg_, GFX_COLOR_HEX(0x121417));
    gfx_label_set_bg_opa(music_more_bg_, 255);
    gfx_label_set_bg_enable(music_more_bg_, true);
    gfx_label_set_text(music_more_bg_, " ");
    gfx_obj_set_visible(music_more_bg_, false);

    gfx_obj_align(music_more_download_btn_, GFX_ALIGN_BOTTOM_RIGHT, -10, -116);
    gfx_obj_set_size(music_more_download_btn_, kMoreCardW, 46);
    gfx_label_set_long_mode(music_more_download_btn_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(music_more_download_btn_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_color(music_more_download_btn_, GFX_COLOR_HEX(0xE8EBF2));
    gfx_label_set_bg_color(music_more_download_btn_, GFX_COLOR_HEX(0x1E2228));
    gfx_label_set_bg_opa(music_more_download_btn_, 255);
    gfx_label_set_bg_enable(music_more_download_btn_, true);
    gfx_label_set_vertical_align(music_more_download_btn_, 1);
    gfx_label_set_text(music_more_download_btn_, Lang::Strings::MUSIC_DOWNLOAD_LYRICS);
    gfx_obj_set_visible(music_more_download_btn_, false);

    gfx_label_set_text(music_more_download_btn_, Lang::Strings::MUSIC_DOWNLOAD);

    gfx_obj_align(music_more_progress_btn_, GFX_ALIGN_BOTTOM_RIGHT, -10, -70);
    gfx_obj_set_size(music_more_progress_btn_, kMoreCardW, 46);
    gfx_label_set_long_mode(music_more_progress_btn_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(music_more_progress_btn_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_color(music_more_progress_btn_, GFX_COLOR_HEX(0xE8EBF2));
    gfx_label_set_bg_color(music_more_progress_btn_, GFX_COLOR_HEX(0x1E2228));
    gfx_label_set_bg_opa(music_more_progress_btn_, 255);
    gfx_label_set_bg_enable(music_more_progress_btn_, true);
    gfx_label_set_vertical_align(music_more_progress_btn_, 1);
    gfx_label_set_text(music_more_progress_btn_, Lang::Strings::MUSIC_VIEW_PROGRESS);
    gfx_obj_set_visible(music_more_progress_btn_, false);

    gfx_obj_align(music_download_mask_, GFX_ALIGN_CENTER, 0, 0);
    gfx_obj_set_size(music_download_mask_, width_, height_);
    gfx_label_set_long_mode(music_download_mask_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(music_download_mask_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_color(music_download_mask_, GFX_COLOR_HEX(0x000000));
    gfx_label_set_bg_color(music_download_mask_, GFX_COLOR_HEX(0x000000));
    gfx_label_set_bg_enable(music_download_mask_, true);
    gfx_label_set_text(music_download_mask_, " ");
    gfx_obj_set_visible(music_download_mask_, false);

    gfx_obj_align(music_download_bg_, GFX_ALIGN_CENTER, 0, 0);
    gfx_obj_set_size(music_download_bg_, 320, 220);
    gfx_label_set_long_mode(music_download_bg_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(music_download_bg_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_color(music_download_bg_, GFX_COLOR_HEX(0x141922));
    gfx_label_set_bg_color(music_download_bg_, GFX_COLOR_HEX(0x141922));
    gfx_label_set_bg_enable(music_download_bg_, true);
    gfx_label_set_text(music_download_bg_, " ");
    gfx_obj_set_visible(music_download_bg_, false);

    gfx_obj_align(music_download_title_, GFX_ALIGN_CENTER, 0, -70);
    gfx_obj_set_size(music_download_title_, 280, 44);
    gfx_label_set_long_mode(music_download_title_, GFX_LABEL_LONG_SCROLL);
    gfx_label_set_text_align(music_download_title_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_vertical_align(music_download_title_, 1);
    gfx_label_set_color(music_download_title_, GFX_COLOR_HEX(0xF1F3F7));
    gfx_label_set_text(music_download_title_, Lang::Strings::MUSIC_DOWNLOAD);
    gfx_obj_set_visible(music_download_title_, false);

    gfx_obj_align(music_download_progress_, GFX_ALIGN_CENTER, 0, -12);
    gfx_obj_set_size(music_download_progress_, 280, 54);
    gfx_label_set_long_mode(music_download_progress_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(music_download_progress_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_vertical_align(music_download_progress_, 1);
    gfx_label_set_color(music_download_progress_, GFX_COLOR_HEX(0xE8EBF2));
    gfx_label_set_text(music_download_progress_, "0%");
    gfx_obj_set_visible(music_download_progress_, false);

    gfx_obj_align(music_download_hint_, GFX_ALIGN_CENTER, 0, 36);
    gfx_obj_set_size(music_download_hint_, 280, 34);
    gfx_label_set_long_mode(music_download_hint_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(music_download_hint_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_vertical_align(music_download_hint_, 1);
    gfx_label_set_color(music_download_hint_, GFX_COLOR_HEX(0xAAB2C0));
    gfx_label_set_text(music_download_hint_, Lang::Strings::MUSIC_DOWNLOADING);
    gfx_obj_set_visible(music_download_hint_, false);

    gfx_obj_align(music_download_cancel_btn_, GFX_ALIGN_CENTER, -70, 82);
    gfx_obj_set_size(music_download_cancel_btn_, 110, 38);
    gfx_label_set_long_mode(music_download_cancel_btn_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(music_download_cancel_btn_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_vertical_align(music_download_cancel_btn_, 1);
    gfx_label_set_color(music_download_cancel_btn_, GFX_COLOR_HEX(0xF08080));
    gfx_label_set_bg_color(music_download_cancel_btn_, GFX_COLOR_HEX(0x1E2633));
    gfx_label_set_bg_enable(music_download_cancel_btn_, true);
    gfx_label_set_text(music_download_cancel_btn_, Lang::Strings::UI_CANCEL);
    gfx_obj_set_visible(music_download_cancel_btn_, false);

    gfx_obj_align(music_download_exit_btn_, GFX_ALIGN_CENTER, 70, 82);
    gfx_obj_set_size(music_download_exit_btn_, 110, 38);
    gfx_label_set_long_mode(music_download_exit_btn_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(music_download_exit_btn_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_vertical_align(music_download_exit_btn_, 1);
    gfx_label_set_color(music_download_exit_btn_, GFX_COLOR_HEX(0xD0D5DF));
    gfx_label_set_bg_color(music_download_exit_btn_, GFX_COLOR_HEX(0x1E2633));
    gfx_label_set_bg_enable(music_download_exit_btn_, true);
    gfx_label_set_text(music_download_exit_btn_, Lang::Strings::UI_EXIT);
    gfx_obj_set_visible(music_download_exit_btn_, false);

    gfx_obj_align(music_notice_bg_, GFX_ALIGN_CENTER, 0, 20);
    gfx_obj_set_size(music_notice_bg_, 330, 92);
    gfx_label_set_long_mode(music_notice_bg_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(music_notice_bg_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_color(music_notice_bg_, GFX_COLOR_HEX(0x4A4A4A));
    gfx_label_set_bg_color(music_notice_bg_, GFX_COLOR_HEX(0x4A4A4A));
    gfx_label_set_bg_enable(music_notice_bg_, true);
    gfx_label_set_text(music_notice_bg_, " ");
    gfx_obj_set_visible(music_notice_bg_, false);

    gfx_obj_align(music_notice_label_, GFX_ALIGN_CENTER, 0, 20);
    gfx_obj_set_size(music_notice_label_, 310, 80);
    gfx_label_set_long_mode(music_notice_label_, GFX_LABEL_LONG_WRAP);
    gfx_label_set_text_align(music_notice_label_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_vertical_align(music_notice_label_, 1);
    gfx_label_set_color(music_notice_label_, GFX_COLOR_HEX(0xF2F4F8));
    gfx_label_set_text(music_notice_label_, "");
    gfx_obj_set_visible(music_notice_label_, false);

    music_icon_last_ready_ = TryLoadMusicIcon(emote_handle_, music_icon_last_, "music_last", &music_icon_cache_last_, &music_icon_dsc_last_);
    music_icon_next_ready_ = TryLoadMusicIcon(emote_handle_, music_icon_next_, "music_next", &music_icon_cache_next_, &music_icon_dsc_next_);
    music_icon_start_ready_ = TryLoadMusicIcon(emote_handle_, music_icon_start_, "music_start", &music_icon_cache_start_, &music_icon_dsc_start_);
    music_icon_stop_ready_ = TryLoadMusicIcon(emote_handle_, music_icon_stop_, "music_stop", &music_icon_cache_stop_, &music_icon_dsc_stop_);
    music_icon_menu_ready_ = TryLoadMusicIcon(emote_handle_, music_icon_menu_, "music_menu", &music_icon_cache_menu_, &music_icon_dsc_menu_);
    music_icon_more_ready_ = TryLoadMusicIcon(emote_handle_, music_icon_more_, "music_more", &music_icon_cache_more_, &music_icon_dsc_more_);
    for (size_t i = 0; i < kMusicVolumeIconNames.size(); ++i) {
        char icon_obj_name[32];
        snprintf(icon_obj_name, sizeof(icon_obj_name), "music_volume_%u", static_cast<unsigned>(i));
        if (music_icon_volume_objs_[i] == nullptr) {
            music_icon_volume_objs_[i] = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_IMAGE, icon_obj_name);
        }
        if (music_icon_volume_objs_[i] != nullptr) {
            music_volume_icon_ready_[i] = TryLoadMusicIcon(emote_handle_, music_icon_volume_objs_[i], kMusicVolumeIconNames[i],
                             &music_volume_icon_caches_[i], &music_volume_icon_dscs_[i]);
        }
    }
    music_icon_volume_ = music_icon_volume_objs_[music_volume_level_index_];
    ApplyMusicIconLayout();

    UpdateMusicUi();
    music_ui_built_ = true;
    emote_unlock(emote_handle_);
}

void EmoteDisplay::DismissMusicPageLayerInternal()
{
    if (!emote_handle_ || !music_ui_built_) {
        return;
    }
    music_page_visible_ = false;
    music_playlist_visible_ = false;
    music_more_menu_visible_ = false;
    music_download_progress_visible_ = false;
    ClearDefaultEmoteUiTransientText();
    if (music_back_menu_label_) gfx_obj_set_visible(music_back_menu_label_, false);
    gfx_obj_set_visible(music_title_label_, false);
    gfx_obj_set_visible(music_time_label_, false);
    gfx_obj_set_visible(music_ctrl_label_, false);
    gfx_obj_set_visible(music_bottom_label_, false);
    if (music_lyric_prev_label_) gfx_obj_set_visible(music_lyric_prev_label_, false);
    if (music_lyric_label_) gfx_obj_set_visible(music_lyric_label_, false);
    if (music_lyric_next_label_) gfx_obj_set_visible(music_lyric_next_label_, false);
    if (music_playlist_mask_) gfx_obj_set_visible(music_playlist_mask_, false);
    if (music_playlist_bg_) gfx_obj_set_visible(music_playlist_bg_, false);
    if (music_playlist_title_) gfx_obj_set_visible(music_playlist_title_, false);
    if (music_playlist_list_) gfx_obj_set_visible(music_playlist_list_, false);
    if (music_playlist_back_btn_) gfx_obj_set_visible(music_playlist_back_btn_, false);
    if (music_more_bg_) gfx_obj_set_visible(music_more_bg_, false);
    if (music_more_download_btn_) gfx_obj_set_visible(music_more_download_btn_, false);
    if (music_more_progress_btn_) gfx_obj_set_visible(music_more_progress_btn_, false);
    if (music_download_mask_) gfx_obj_set_visible(music_download_mask_, false);
    if (music_download_bg_) gfx_obj_set_visible(music_download_bg_, false);
    if (music_download_title_) gfx_obj_set_visible(music_download_title_, false);
    if (music_download_progress_) gfx_obj_set_visible(music_download_progress_, false);
    if (music_download_hint_) gfx_obj_set_visible(music_download_hint_, false);
    if (music_download_cancel_btn_) gfx_obj_set_visible(music_download_cancel_btn_, false);
    if (music_download_exit_btn_) gfx_obj_set_visible(music_download_exit_btn_, false);
    if (music_notice_bg_) gfx_obj_set_visible(music_notice_bg_, false);
    if (music_notice_label_) gfx_obj_set_visible(music_notice_label_, false);
    if (music_icon_last_) gfx_obj_set_visible(music_icon_last_, false);
    if (music_icon_next_) gfx_obj_set_visible(music_icon_next_, false);
    for (size_t i = 0; i < music_icon_volume_objs_.size(); ++i) {
        if (music_icon_volume_objs_[i] != nullptr) {
            gfx_obj_set_visible(music_icon_volume_objs_[i], false);
        }
    }
    if (music_icon_menu_) gfx_obj_set_visible(music_icon_menu_, false);
    if (music_icon_more_) gfx_obj_set_visible(music_icon_more_, false);
    if (music_icon_start_) gfx_obj_set_visible(music_icon_start_, false);
    if (music_icon_stop_) gfx_obj_set_visible(music_icon_stop_, false);
    if (music_tick_timer_) {
        esp_timer_stop(music_tick_timer_);
    }
    if (music_ui_guard_timer_ != nullptr) {
        esp_timer_stop(music_ui_guard_timer_);
    }
    if (music_notice_timer_) {
        esp_timer_stop(music_notice_timer_);
    }
}

void EmoteDisplay::ShowMusicPage(bool show)
{
    if (!show && music_page_visible_) {
        auto* music = Board::GetInstance().GetMusic();
        if (music != nullptr && (music->MusicPlaying() || music->IsPaused())) {
            ESP_LOGI(TAG, "ShowMusicPage(false): stop music playback");
            music->StopStreaming();
        }
    }

    if (show) {
        if (hourglass_page_visible_) {
            ShowHourglassPage(false);
        }
        if (picture_page_visible_) {
            ShowPicturePage(false);
        }
    }

    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }
    if (!music_ui_built_) {
        BuildMusicUi();
    }
    if (!music_ui_built_) {
        ESP_LOGW(TAG, "ShowMusicPage: music UI failed to build; restoring default emote layer");
        SetDefaultEmoteUiVisible(true);
        UpdateStatusBar(true);
        emote_notify_all_refresh(emote_handle_);
        emote_unlock(emote_handle_);
        return;
    }
    music_page_visible_ = show;

    if (show) {
        home_chat_visible_ = false;
        suppress_idle_emote_restore_ = true;
        HideDefaultEmoteForMusicPageUnderLock();
        ClearDefaultEmoteUiTransientText();
        RefreshMusicTracksFromSd();
        // 字体只 apply 一次（emote_apply_fonts 之后才有效）。BuildMusicUi 早于
        // 字体加载时这里第一次进来仍可能拿到 NULL —— 那就保持 false，下次进
        // 音乐页再试，直到 emote_get_text_font 返回非空为止，避免歌名/歌词
        // 退到 basic 子集后"毛/易/名/人/词"等字符消失。
        if (!music_label_font_applied_) {
            void* loaded_font = emote_get_text_font(emote_handle_);
            if (loaded_font) {
                if (music_back_menu_label_) {
                    gfx_label_set_font(music_back_menu_label_, loaded_font);
                }
                if (music_title_label_) {
                    gfx_label_set_font(music_title_label_, loaded_font);
                }
                if (music_lyric_prev_label_) {
                    gfx_label_set_font(music_lyric_prev_label_, loaded_font);
                }
                if (music_lyric_label_) {
                    gfx_label_set_font(music_lyric_label_, loaded_font);
                }
                if (music_lyric_next_label_) {
                    gfx_label_set_font(music_lyric_next_label_, loaded_font);
                }
                if (music_playlist_title_) {
                    gfx_label_set_font(music_playlist_title_, loaded_font);
                }
                if (music_playlist_list_) {
                    gfx_label_set_font(music_playlist_list_, loaded_font);
                }
                if (music_playlist_back_btn_) {
                    gfx_label_set_font(music_playlist_back_btn_, loaded_font);
                }
                if (music_more_download_btn_) {
                    gfx_label_set_font(music_more_download_btn_, loaded_font);
                }
                if (music_more_progress_btn_) {
                    gfx_label_set_font(music_more_progress_btn_, loaded_font);
                }
                if (music_download_title_) {
                    gfx_label_set_font(music_download_title_, loaded_font);
                }
                if (music_download_progress_) {
                    gfx_label_set_font(music_download_progress_, loaded_font);
                }
                if (music_download_hint_) {
                    gfx_label_set_font(music_download_hint_, loaded_font);
                }
                if (music_download_cancel_btn_) {
                    gfx_label_set_font(music_download_cancel_btn_, loaded_font);
                }
                if (music_download_exit_btn_) {
                    gfx_label_set_font(music_download_exit_btn_, loaded_font);
                }
                if (music_notice_label_) {
                    gfx_label_set_font(music_notice_label_, loaded_font);
                }
                music_label_font_applied_ = true;
            } else {
                ESP_LOGW(TAG,
                         "ShowMusicPage: SPIFFS text_font not ready yet, "
                         "music labels will retry next time the page opens");
            }
        }
        DismissClockPageLayerInternal();
        DismissIntimacyPageInternal(false);
        if (IsRingMenuVisible()) {
            HideRingMenuImmediateUnderLock();
        }
        if (auto* codec = Board::GetInstance().GetAudioCodec(); codec != nullptr) {
            music_volume_level_index_ = MusicVolumeIndexForPercent(codec->output_volume());
        }
        ApplyMusicIconLayout();
    }
    const bool main_visible = show && !music_playlist_visible_ && !music_download_progress_visible_;
    if (music_back_menu_label_) gfx_obj_set_visible(music_back_menu_label_, main_visible);
    gfx_obj_set_visible(music_title_label_, main_visible);
    gfx_obj_set_visible(music_time_label_, main_visible);
    if (music_ctrl_label_) gfx_obj_set_visible(music_ctrl_label_, false);
    gfx_obj_set_visible(music_bottom_label_, main_visible);
    if (music_lyric_prev_label_) gfx_obj_set_visible(music_lyric_prev_label_, main_visible);
    if (music_lyric_label_) gfx_obj_set_visible(music_lyric_label_, main_visible);
    if (music_lyric_next_label_) gfx_obj_set_visible(music_lyric_next_label_, main_visible);
    // 歌单弹层默认随音乐页一起显示/隐藏，但具体可见性由 music_playlist_visible_ 控制
    if (music_playlist_mask_) gfx_obj_set_visible(music_playlist_mask_, show && music_playlist_visible_);
    if (music_playlist_bg_) gfx_obj_set_visible(music_playlist_bg_, show && music_playlist_visible_);
    if (music_playlist_title_) gfx_obj_set_visible(music_playlist_title_, show && music_playlist_visible_);
    if (music_playlist_list_) gfx_obj_set_visible(music_playlist_list_, show && music_playlist_visible_);
    if (music_playlist_back_btn_) {
        gfx_obj_set_visible(music_playlist_back_btn_, show && music_playlist_visible_);
    }
    if (music_download_mask_) gfx_obj_set_visible(music_download_mask_, show && music_download_progress_visible_);
    if (music_download_bg_) gfx_obj_set_visible(music_download_bg_, show && music_download_progress_visible_);
    if (music_download_title_) gfx_obj_set_visible(music_download_title_, show && music_download_progress_visible_);
    if (music_download_progress_) gfx_obj_set_visible(music_download_progress_, show && music_download_progress_visible_);
    if (music_download_hint_) gfx_obj_set_visible(music_download_hint_, show && music_download_progress_visible_);
    if (music_download_cancel_btn_) gfx_obj_set_visible(music_download_cancel_btn_, show && music_download_progress_visible_);
    if (music_download_exit_btn_) gfx_obj_set_visible(music_download_exit_btn_, show && music_download_progress_visible_);
    if (!show) {
        if (music_notice_timer_) {
            esp_timer_stop(music_notice_timer_);
        }
        if (music_notice_bg_) gfx_obj_set_visible(music_notice_bg_, false);
        if (music_notice_label_) gfx_obj_set_visible(music_notice_label_, false);
    }
    SyncMusicIconVisibilityUnderLock(show, main_visible);
    if (show) {
        auto* music = Board::GetInstance().GetMusic();
        if (music == nullptr || !music->MusicPlaying()) {
            ClearMusicLyrics();
        }
        UpdateMusicUi();
        esp_timer_start_periodic(music_tick_timer_, 1000000);
        if (music_ui_guard_timer_ != nullptr) {
            esp_timer_start_periodic(music_ui_guard_timer_, 120000);
        }
    } else {
        suppress_idle_emote_restore_ = false;
        DismissMusicPageLayerInternal();
        if (home_chat_visible_) {
            SetDefaultEmoteUiVisible(true);
        }
        UpdateStatusBar(true);
    }

    emote_notify_all_refresh(emote_handle_);
    emote_unlock(emote_handle_);
}

void EmoteDisplay::RefreshMusicTracksFromSd()
{
    std::string current_track;
    if (!music_tracks_.empty() && music_track_index_ < music_tracks_.size()) {
        current_track = music_tracks_[music_track_index_];
    }

    std::vector<std::string> tracks;
    bool scan_ok = false;
    if (TF_IsSdCardMounted()) {
        tracks = TF_GetMp3TrackNames();
        scan_ok = true;
    }

    if (!scan_ok) {
        if (!TF_IsSdCardMounted()) {
            music_tracks_.clear();
            music_track_index_ = 0;
        } else {
            ESP_LOGW(TAG, "RefreshMusicTracksFromSd: scan failed, keep existing %u track(s)",
                     static_cast<unsigned>(music_tracks_.size()));
        }
        return;
    }

    if (tracks.empty() && !music_tracks_.empty()) {
        auto* music = Board::GetInstance().GetMusic();
        if (music != nullptr && music->MusicPlaying()) {
            ESP_LOGW(TAG, "RefreshMusicTracksFromSd: transient empty scan while playing, keep existing list");
            return;
        }
    }

    music_tracks_ = std::move(tracks);
    music_track_index_ = 0;
    if (!current_track.empty()) {
        for (size_t i = 0; i < music_tracks_.size(); ++i) {
            if (music_tracks_[i] == current_track) {
                music_track_index_ = i;
                break;
            }
        }
    }
}

bool EmoteDisplay::TryStartLocalMusicPlayback()
{
    if (!TF_IsSdCardMounted()) {
        ShowMusicNotice(Lang::Strings::MUSIC_NO_SD_NOTIFY, 2500);
        return false;
    }
    RefreshMusicTracksFromSd();
    if (music_tracks_.empty()) {
        ShowMusicNotice(Lang::Strings::MUSIC_NO_SD_MUSIC_NOTIFY, 2500);
        if (music_page_visible_ && emote_handle_ != nullptr &&
            emote_lock(emote_handle_) == ESP_OK) {
            UpdateMusicUi();
            emote_notify_all_refresh(emote_handle_);
            emote_unlock(emote_handle_);
        }
        return false;
    }
    const std::string track = GetCurrentMusicTrackName();
    if (track.empty()) {
        ShowMusicNotice(Lang::Strings::MUSIC_NO_SD_MUSIC_NOTIFY, 2500);
        return false;
    }
    SyncMusicPlayback(track, -1, true);
    return TF_Music_play_async(track);
}

void EmoteDisplay::SetMusicTracks(const std::vector<std::string>& tracks)
{
    music_tracks_ = tracks;
    music_track_index_ = 0;
    music_progress_seconds_ = 0;
    music_duration_seconds_ = 0;
    music_paused_ = true;
    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }
    UpdateMusicUi();
    emote_unlock(emote_handle_);
}

std::string EmoteDisplay::GetCurrentMusicTrackName() const
{
    if (emote_lock(emote_handle_) != ESP_OK) {
        return {};
    }
    if (music_tracks_.empty() || music_track_index_ >= music_tracks_.size()) {
        emote_unlock(emote_handle_);
        return {};
    }
    std::string name = music_tracks_[music_track_index_];
    emote_unlock(emote_handle_);
    return name;
}

void EmoteDisplay::SyncMusicPlayback(const std::string& song_name, int duration_seconds, bool is_playing)
{
    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }
    if (!song_name.empty()) {
        if (!music_tracks_.empty()) {
            size_t found_index = 0;
            bool found = false;
            for (size_t i = 0; i < music_tracks_.size(); ++i) {
                if (music_tracks_[i] == song_name) {
                    found_index = i;
                    found = true;
                    break;
                }
            }
            if (found) {
                if (music_track_index_ != found_index) {
                    music_progress_seconds_ = 0;
                }
                music_track_index_ = found_index;
            } else {
                music_tracks_.clear();
                music_tracks_.push_back(song_name);
                music_track_index_ = 0;
                music_progress_seconds_ = 0;
            }
        } else {
            music_tracks_.push_back(song_name);
            music_track_index_ = 0;
            music_progress_seconds_ = 0;
        }
    }
    // 约定：duration_seconds > 0 表示准确总时长；duration_seconds < 0 表示未知，
    // 需要清掉旧总时长，避免本地音乐显示一个看起来准确的假时长。
    if (duration_seconds > 0) {
        music_duration_seconds_ = duration_seconds;
    } else if (duration_seconds < 0) {
        music_duration_seconds_ = 0;
    }
    ESP_LOGI(TAG, "SyncMusicPlayback: song=%s duration_seconds=%d -> music_duration_seconds_=%d",
             song_name.c_str(), duration_seconds, music_duration_seconds_);
    music_paused_ = !is_playing;
    UpdateMusicUi();
    emote_unlock(emote_handle_);
}

void EmoteDisplay::UpdateMusicUi()
{
    if (!music_ui_built_) {
        return;
    }
    if (music_page_visible_ && emote_handle_ != nullptr) {
        HideDefaultEmoteForMusicPageUnderLock();
    }
    const char* title = Lang::Strings::MUSIC_LOCAL;
    if (music_tracks_.empty()) {
        if (!TF_IsSdCardMounted()) {
            title = Lang::Strings::MUSIC_INSERT_SD;
        } else {
            title = Lang::Strings::MUSIC_NO_SD_MUSIC;
        }
    } else {
        title = music_tracks_[music_track_index_].c_str();
    }
    gfx_label_set_text(music_title_label_, title);

    // 进度数字直接用音频真实时基，避免软件 1Hz 计时器和音频解码漂移
    // 后导致"显示 00:05 但实际还在 00:03"。tick 仍以 1Hz 触发刷新，但
    // 不再做时间累加。
    const int64_t played_ms = QueryAudioProgressMs(music_progress_seconds_);
    const int displayed_progress_s = static_cast<int>(played_ms / 1000);
    char time_buf[64];
    int cur_m = displayed_progress_s / 60;
    int cur_s = displayed_progress_s % 60;
    if (music_duration_seconds_ > 0) {
        int dur_m = music_duration_seconds_ / 60;
        int dur_s = music_duration_seconds_ % 60;
        snprintf(time_buf, sizeof(time_buf), "%02d:%02d / %02d:%02d", cur_m, cur_s, dur_m, dur_s);
    } else {
        snprintf(time_buf, sizeof(time_buf), "%02d:%02d / --:--", cur_m, cur_s);
    }
    gfx_label_set_text(music_time_label_, time_buf);
    if (music_ctrl_label_) {
        gfx_label_set_text(music_ctrl_label_, " ");
        gfx_obj_set_visible(music_ctrl_label_, false);
    }
    // 歌单弹层打开时，禁止 UpdateMusicUi 把主界面元素“又显示回来”
    const bool main_visible = music_page_visible_ && !music_playlist_visible_ && !music_download_progress_visible_;
    if (music_back_menu_label_) gfx_obj_set_visible(music_back_menu_label_, main_visible);
    if (music_time_label_) gfx_obj_set_visible(music_time_label_, main_visible);
    SyncMusicIconVisibilityUnderLock(music_page_visible_, main_visible);
    if (music_lyric_prev_label_) gfx_obj_set_visible(music_lyric_prev_label_, main_visible);
    if (music_lyric_label_) gfx_obj_set_visible(music_lyric_label_, main_visible);
    if (music_lyric_next_label_) gfx_obj_set_visible(music_lyric_next_label_, main_visible);
    if (music_title_label_) gfx_obj_set_visible(music_title_label_, main_visible);
    if (music_bottom_label_) gfx_obj_set_visible(music_bottom_label_, main_visible);

    // 同步刷新歌词行：刚切换曲目 / 暂停 / 拖动时也能立即看到对应行或“暂无歌词”。
    UpdateMusicLyricLine();
    UpdateMusicDownloadUi();
}

void EmoteDisplay::MusicPrevious()
{
    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }
    if (!music_tracks_.empty()) {
        music_track_index_ = (music_track_index_ + music_tracks_.size() - 1) % music_tracks_.size();
        music_progress_seconds_ = 0;
    }
    UpdateMusicUi();
    emote_unlock(emote_handle_);
}

void EmoteDisplay::MusicNext()
{
    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }
    if (!music_tracks_.empty()) {
        music_track_index_ = (music_track_index_ + 1) % music_tracks_.size();
        music_progress_seconds_ = 0;
    }
    UpdateMusicUi();
    emote_unlock(emote_handle_);
}

void EmoteDisplay::UpdateMusicPlaylistUi()
{
    if (!music_playlist_visible_ || music_playlist_list_ == nullptr || music_playlist_title_ == nullptr) {
        return;
    }
    // 更新标题（带曲目总数）
    char title_buf[64];
    snprintf(title_buf, sizeof(title_buf), Lang::Strings::MUSIC_PLAYLIST_COUNT_FMT,
             static_cast<unsigned>(music_playlist_tracks_.size()));
    gfx_label_set_text(music_playlist_title_, title_buf);

    const std::string current = GetCurrentMusicTrackName();
    const std::string list_text =
        BuildPlaylistTextV2(music_playlist_tracks_, music_playlist_scroll_, music_playlist_window_, current);
    gfx_label_set_text(music_playlist_list_, list_text.c_str());
}

void EmoteDisplay::ToggleMusicPlaylist()
{
    if (emote_handle_ == nullptr) return;
    const bool opening = !music_playlist_visible_;
    if (opening) {
        RefreshMusicTracksFromSd();
    }
    if (emote_lock(emote_handle_) != ESP_OK) return;

    // 确保 UI 已 build
    if (music_title_label_ == nullptr) {
        BuildMusicUi();
    }

    auto set_main_visible = [&](bool visible) {
        if (music_title_label_) gfx_obj_set_visible(music_title_label_, visible);
        if (music_time_label_) gfx_obj_set_visible(music_time_label_, visible);
        if (music_ctrl_label_) gfx_obj_set_visible(music_ctrl_label_, false);
        if (music_bottom_label_) gfx_obj_set_visible(music_bottom_label_, visible);
        if (music_lyric_prev_label_) gfx_obj_set_visible(music_lyric_prev_label_, visible);
        if (music_lyric_label_) gfx_obj_set_visible(music_lyric_label_, visible);
        if (music_lyric_next_label_) gfx_obj_set_visible(music_lyric_next_label_, visible);
        SyncMusicIconVisibilityUnderLock(music_page_visible_, visible);
    };

    music_playlist_visible_ = !music_playlist_visible_;
    if (music_playlist_visible_) {
        // 打开歌单时隐藏播放主界面（避免叠在一起显得混乱）
        set_main_visible(false);
        music_playlist_tracks_ = music_tracks_;
        music_playlist_scroll_ = 0;
        // 根据容器高度算可显示条目数
        const int list_h = kPlaylistH - kPlaylistTitleH - 2 * kPlaylistPadY;
        music_playlist_window_ = std::max(3, std::min(10, list_h / kPlaylistLineH));

        if (music_playlist_mask_) gfx_obj_set_visible(music_playlist_mask_, true);
        if (music_playlist_bg_) gfx_obj_set_visible(music_playlist_bg_, true);
        if (music_playlist_title_) gfx_obj_set_visible(music_playlist_title_, true);
        if (music_playlist_list_) gfx_obj_set_visible(music_playlist_list_, true);
        if (music_playlist_back_btn_) gfx_obj_set_visible(music_playlist_back_btn_, true);
        UpdateMusicPlaylistUi();
    } else {
        if (music_playlist_mask_) gfx_obj_set_visible(music_playlist_mask_, false);
        if (music_playlist_bg_) gfx_obj_set_visible(music_playlist_bg_, false);
        if (music_playlist_title_) gfx_obj_set_visible(music_playlist_title_, false);
        if (music_playlist_list_) gfx_obj_set_visible(music_playlist_list_, false);
        if (music_playlist_back_btn_) gfx_obj_set_visible(music_playlist_back_btn_, false);
        // 关闭歌单后恢复播放主界面
        set_main_visible(music_page_visible_);
    }

    emote_unlock(emote_handle_);
}

void EmoteDisplay::ToggleMusicMoreMenu()
{
    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }
    music_more_menu_visible_ = !music_more_menu_visible_;
    const bool visible = music_more_menu_visible_;
    auto* esp_music = dynamic_cast<Esp32Music*>(Board::GetInstance().GetMusic());
    const bool downloading = esp_music != nullptr && esp_music->IsMusicFileDownloading();
    if (music_more_bg_) {
        gfx_obj_set_size(music_more_bg_, 140, 92);
        gfx_obj_set_visible(music_more_bg_, visible);
    }
    if (music_more_download_btn_) {
        gfx_obj_align(music_more_download_btn_, GFX_ALIGN_BOTTOM_RIGHT, -10, -116);
        gfx_obj_set_visible(music_more_download_btn_, visible);
    }
    if (music_more_progress_btn_) gfx_obj_set_visible(music_more_progress_btn_, visible && downloading);
    emote_unlock(emote_handle_);
}

void EmoteDisplay::ShowMusicDownloadProgress(bool show)
{
    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }
    music_download_progress_visible_ = show;
    if (show) {
        music_more_menu_visible_ = false;
        if (music_more_bg_) gfx_obj_set_visible(music_more_bg_, false);
        if (music_more_download_btn_) gfx_obj_set_visible(music_more_download_btn_, false);
        if (music_more_progress_btn_) gfx_obj_set_visible(music_more_progress_btn_, false);
    }
    const bool main_visible = music_page_visible_ && !music_playlist_visible_ && !music_download_progress_visible_;
    if (music_title_label_) gfx_obj_set_visible(music_title_label_, main_visible);
    if (music_time_label_) gfx_obj_set_visible(music_time_label_, main_visible);
    if (music_ctrl_label_) gfx_obj_set_visible(music_ctrl_label_, main_visible);
    if (music_bottom_label_) gfx_obj_set_visible(music_bottom_label_, main_visible);
    if (music_lyric_prev_label_) gfx_obj_set_visible(music_lyric_prev_label_, main_visible);
    if (music_lyric_label_) gfx_obj_set_visible(music_lyric_label_, main_visible);
    if (music_lyric_next_label_) gfx_obj_set_visible(music_lyric_next_label_, main_visible);
    SyncMusicIconVisibilityUnderLock(music_page_visible_, main_visible);
    if (music_download_mask_) gfx_obj_set_visible(music_download_mask_, show);
    if (music_download_bg_) gfx_obj_set_visible(music_download_bg_, show);
    if (music_download_title_) gfx_obj_set_visible(music_download_title_, show);
    if (music_download_progress_) gfx_obj_set_visible(music_download_progress_, show);
    if (music_download_hint_) gfx_obj_set_visible(music_download_hint_, show);
    if (music_download_cancel_btn_) gfx_obj_set_visible(music_download_cancel_btn_, show);
    if (music_download_exit_btn_) gfx_obj_set_visible(music_download_exit_btn_, show);
    UpdateMusicDownloadUi();
    emote_unlock(emote_handle_);
}

void EmoteDisplay::UpdateMusicDownloadUi()
{
    if (!music_download_progress_visible_ || music_download_title_ == nullptr || music_download_progress_ == nullptr) {
        return;
    }
    auto* esp_music = dynamic_cast<Esp32Music*>(Board::GetInstance().GetMusic());
    if (esp_music == nullptr) {
        gfx_label_set_text(music_download_title_, Lang::Strings::MUSIC_DOWNLOAD);
        gfx_label_set_text(music_download_progress_, Lang::Strings::UI_UNAVAILABLE);
        if (music_download_hint_) gfx_label_set_text(music_download_hint_, " ");
        return;
    }
    const auto progress = esp_music->GetCurrentMusicDownloadProgress();
    gfx_label_set_text(music_download_title_, progress.title.empty() ? Lang::Strings::MUSIC_DOWNLOAD
                                                                     : progress.title.c_str());
    char progress_buf[96];
    if (progress.total_bytes > 0) {
        snprintf(progress_buf, sizeof(progress_buf), "%d%%  %u/%u KB",
                 progress.percent,
                 static_cast<unsigned>(progress.received_bytes / 1024),
                 static_cast<unsigned>(progress.total_bytes / 1024));
    } else {
        snprintf(progress_buf, sizeof(progress_buf), "%d%%  %u KB",
                 progress.percent,
                 static_cast<unsigned>(progress.received_bytes / 1024));
    }
    gfx_label_set_text(music_download_progress_, progress_buf);
    if (music_download_hint_) {
        gfx_label_set_text(music_download_hint_, progress.message.empty() ? Lang::Strings::MUSIC_DOWNLOADING
                                                                          : progress.message.c_str());
    }
    if (music_download_cancel_btn_) {
        gfx_obj_set_visible(music_download_cancel_btn_, progress.running);
    }
}

bool EmoteDisplay::HandleMusicMoreMenuTouchRelease(int sx, int sy, int ex, int ey)
{
    const int tx = (ex >= 0) ? ex : sx;
    const int ty = (ey >= 0) ? ey : sy;
    if (emote_lock(emote_handle_) != ESP_OK) {
        return false;
    }
    if (!music_more_menu_visible_) {
        emote_unlock(emote_handle_);
        return false;
    }
    // 小窗口：左下角 140x46（BuildMusicUi 同步）
    constexpr int kMoreCardW = 140;
    auto* esp_music = dynamic_cast<Esp32Music*>(Board::GetInstance().GetMusic());
    const bool downloading = esp_music != nullptr && esp_music->IsMusicFileDownloading();
    const int kMoreCardH = 92;
    const int left = width_ - 10 - kMoreCardW;
    const int top = height_ - 70 - kMoreCardH;
    const bool inside = tx >= left && tx <= (left + kMoreCardW) && ty >= top && ty <= (top + kMoreCardH);
    emote_unlock(emote_handle_);
    if (!inside) {
        ToggleMusicMoreMenu(); // 点外面就关闭
        return true;
    }
    // 触发“下载歌词”（后台任务，避免触摸任务栈溢出/卡顿）
    if (downloading && ty >= height_ - 70 - 46) {
        ToggleMusicMoreMenu();
        ShowMusicDownloadProgress(true);
        return true;
    }
    if (esp_music != nullptr) {
        if (esp_music->StartDownloadCurrentMusicToSdcardAsync()) {
            ShowMusicNotice(Lang::Strings::MUSIC_START_DOWNLOAD, 1500);
            ToggleMusicMoreMenu();
            ShowMusicDownloadProgress(true);
            return true;
        }
        const auto progress = esp_music->GetCurrentMusicDownloadProgress();
        if (progress.message == Lang::Strings::MUSIC_4G_UNAVAILABLE) {
            ToggleMusicMoreMenu();
            return true;
        }
        if (progress.success && progress.message == Lang::Strings::MUSIC_ALREADY_LOCAL) {
            ShowMusicNotice(progress.message.c_str(), 2500);
            ToggleMusicMoreMenu();
            return true;
        }
        {
            const char* hint = progress.message.empty() ? Lang::Strings::MUSIC_CANNOT_DOWNLOAD
                                                        : progress.message.c_str();
            ShowMusicNotice(hint, 3500);
        }
    }
    ToggleMusicMoreMenu();
    return true;
}

bool EmoteDisplay::HandleMusicDownloadProgressTouchRelease(int sx, int sy, int ex, int ey)
{
    if (!music_download_progress_visible_) {
        return false;
    }
    const int tx = (ex >= 0) ? ex : sx;
    const int ty = (ey >= 0) ? ey : sy;
    auto hit_rect = [tx, ty](int cx, int cy, int w, int h) -> bool {
        const int half_w = w / 2;
        const int half_h = h / 2;
        return tx >= (cx - half_w) && tx <= (cx + half_w) &&
               ty >= (cy - half_h) && ty <= (cy + half_h);
    };
    if (hit_rect(width_ / 2 - 70, height_ / 2 + 82, 110, 48)) {
        if (auto* esp_music = dynamic_cast<Esp32Music*>(Board::GetInstance().GetMusic()); esp_music != nullptr) {
            esp_music->CancelCurrentMusicDownload();
        }
        UpdateMusicDownloadUi();
        return true;
    }
    if (hit_rect(width_ / 2 + 70, height_ / 2 + 82, 110, 48)) {
        ShowMusicDownloadProgress(false);
        return true;
    }
    return true;
}

bool EmoteDisplay::HandleMusicPlaylistTouchRelease(int sdy, int sx, int sy, int ex, int ey)
{
    if (!music_playlist_visible_ || music_playlist_list_ == nullptr) {
        return false;
    }
    // 以 release 点为准
    const int tx = (ex >= 0) ? ex : sx;
    const int ty = (ey >= 0) ? ey : sy;

    if (HitMusicPlaylistBackButton(tx, ty, width_, height_)) {
        ToggleMusicPlaylist();
        return true;
    }

    // 歌单弹层区域（屏幕坐标系 0..360）
    const int cx = width_ / 2;
    const int cy = height_ / 2 + kPlaylistTopY;
    const int left = cx - kPlaylistW / 2;
    const int right = cx + kPlaylistW / 2;
    const int top = cy - kPlaylistH / 2;
    const int bottom = cy + kPlaylistH / 2;

    auto inside = [&](int x, int y) -> bool { return x >= left && x <= right && y >= top && y <= bottom; };
    if (!inside(tx, ty)) {
        if (HitMusicPlaylistBottomGestureBand(tx, ty, height_)) {
            return true;
        }
        return false;
    }

    // 有明显上下滑动：滚动列表
    constexpr int kMinScrollSwipe = 35;
    if (sdy <= -kMinScrollSwipe || sdy >= kMinScrollSwipe) {
        const int delta = (sdy <= -kMinScrollSwipe) ? 1 : -1;  // 上滑 => 列表向下（scroll+）
        const int max_scroll = std::max(0, static_cast<int>(music_playlist_tracks_.size()) - music_playlist_window_);
        music_playlist_scroll_ = std::max(0, std::min(max_scroll, music_playlist_scroll_ + delta));
        if (emote_lock(emote_handle_) == ESP_OK) {
            UpdateMusicPlaylistUi();
            emote_unlock(emote_handle_);
        }
        return true;
    }

    // 点击：根据 y 命中行
    const int list_top = top + kPlaylistTitleH + kPlaylistPadY;
    const int y_in_list = ty - list_top;
    if (y_in_list < 0) {
        return true; // 点在标题/边距，吞掉
    }
    const int row = y_in_list / kPlaylistLineH;
    const int idx = music_playlist_scroll_ + row;
    if (idx < 0 || idx >= static_cast<int>(music_playlist_tracks_.size())) {
        return true;
    }

    const std::string& track = music_playlist_tracks_[static_cast<size_t>(idx)];
    if (!track.empty()) {
        SyncMusicPlayback(track, -1, true);
        TF_Music_play_async(track);
        if (emote_lock(emote_handle_) == ESP_OK) {
            UpdateMusicPlaylistUi();
            emote_unlock(emote_handle_);
        }
    }
    return true;
}

void EmoteDisplay::MusicTogglePause()
{
    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }
    // 同步驱动真实音频暂停/继续（而不是只改 UI）
    auto* music = Board::GetInstance().GetMusic();
    if (music != nullptr) {
        if (!music_paused_) {
            (void)music->Pause();
            music_paused_ = true;
        } else {
            (void)music->Resume();
            music_paused_ = false;
        }
    } else {
        music_paused_ = !music_paused_;
    }
    UpdateMusicUi();
    emote_unlock(emote_handle_);
}

int EmoteDisplay::MusicCycleVolumeLevel()
{
    if (emote_lock(emote_handle_) != ESP_OK) {
        return kMusicVolumeLevels[music_volume_level_index_];
    }
    const int previous_index = music_volume_level_index_;
    music_volume_level_index_ = (music_volume_level_index_ + 1) % static_cast<int>(kMusicVolumeLevels.size());
    bool ready = false;
    if (music_icon_volume_objs_[music_volume_level_index_] != nullptr) {
        if (!music_volume_icon_ready_[music_volume_level_index_]) {
            music_volume_icon_ready_[music_volume_level_index_] =
                TryLoadMusicIcon(emote_handle_, music_icon_volume_objs_[music_volume_level_index_],
                                 kMusicVolumeIconNames[music_volume_level_index_],
                                 &music_volume_icon_caches_[music_volume_level_index_],
                                 &music_volume_icon_dscs_[music_volume_level_index_]);
        }
        ready = music_volume_icon_ready_[music_volume_level_index_];
    }
    if (!ready) {
        music_volume_level_index_ = previous_index;
    }
    ApplyMusicIconLayout();
    for (size_t i = 0; i < music_icon_volume_objs_.size(); ++i) {
        if (music_icon_volume_objs_[i] != nullptr) {
            gfx_obj_set_visible(music_icon_volume_objs_[i],
                                music_page_visible_ && (static_cast<int>(i) == music_volume_level_index_) &&
                                music_volume_icon_ready_[i]);
        }
    }
    music_icon_volume_ = music_icon_volume_objs_[music_volume_level_index_];
    UpdateMusicUi();
    emote_notify_all_refresh(emote_handle_);
    emote_unlock(emote_handle_);
    return kMusicVolumeLevels[music_volume_level_index_];
}

void EmoteDisplay::ShowMusicNotice(const char* text, int duration_ms)
{
    if (text == nullptr || std::strlen(text) == 0 || emote_handle_ == nullptr) {
        return;
    }
    if (music_notice_timer_) {
        esp_timer_stop(music_notice_timer_);
    }
    if (music_page_visible_ && !music_ui_built_) {
        BuildMusicUi();
    }
    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }
    if (music_notice_bg_ == nullptr || music_notice_label_ == nullptr) {
        emote_unlock(emote_handle_);
        ESP_LOGW(TAG, "ShowMusicNotice: notice widgets not ready");
        return;
    }
    gfx_label_set_text(music_notice_label_, text);
    gfx_obj_set_visible(music_notice_bg_, true);
    gfx_obj_set_visible(music_notice_label_, true);
    if (gfx_core_handle_) {
        gfx_emote_raise_child(gfx_core_handle_, music_notice_bg_);
        gfx_emote_raise_child(gfx_core_handle_, music_notice_label_);
    }
    emote_unlock(emote_handle_);

    const int hold_ms = duration_ms > 0 ? duration_ms : 2500;
    if (music_notice_timer_) {
        esp_timer_start_once(music_notice_timer_, static_cast<uint64_t>(hold_ms) * 1000ULL);
    }
}

void EmoteDisplay::OnMusicNoticeTimer(void* arg)
{
    auto* self = static_cast<EmoteDisplay*>(arg);
    if (self == nullptr || self->emote_handle_ == nullptr) {
        return;
    }
    if (emote_lock(self->emote_handle_) != ESP_OK) {
        return;
    }
    if (self->music_notice_bg_) {
        gfx_obj_set_visible(self->music_notice_bg_, false);
    }
    if (self->music_notice_label_) {
        gfx_obj_set_visible(self->music_notice_label_, false);
    }
    emote_unlock(self->emote_handle_);
}

void EmoteDisplay::OnMusicTick(void* arg)
{
    auto* self = static_cast<EmoteDisplay*>(arg);
    if (!self || !self->music_page_visible_) {
        return;
    }
    if (self->music_paused_ || self->music_tracks_.empty()) {
        if (emote_lock(self->emote_handle_) == ESP_OK) {
            self->UpdateMusicDownloadUi();
            emote_unlock(self->emote_handle_);
        }
        return;
    }
    if (emote_lock(self->emote_handle_) != ESP_OK) {
        return;
    }
    auto* music = Board::GetInstance().GetMusic();
    if (music == nullptr || !music->MusicPlaying()) {
        self->music_paused_ = true;
        self->UpdateMusicUi();
        if (!self->music_download_progress_visible_) {
            esp_timer_stop(self->music_tick_timer_);
        }
        emote_unlock(self->emote_handle_);
        return;
    }
    self->music_progress_seconds_++;
    if (self->music_duration_seconds_ > 0 && self->music_progress_seconds_ > self->music_duration_seconds_) {
        self->music_progress_seconds_ = self->music_duration_seconds_;
    }
    self->UpdateMusicUi();
    // UpdateMusicUi 内部已经调用过 UpdateMusicLyricLine；这里不再重复。
    emote_unlock(self->emote_handle_);
}

void EmoteDisplay::OnMusicUiGuardTick(void* arg)
{
    auto* self = static_cast<EmoteDisplay*>(arg);
    if (!self || !self->music_page_visible_) {
        return;
    }
    if (emote_lock(self->emote_handle_) != ESP_OK) {
        return;
    }
    self->HideDefaultEmoteForMusicPageUnderLock();
    const bool main_visible = !self->music_playlist_visible_ && !self->music_download_progress_visible_;
    self->SyncMusicIconVisibilityUnderLock(true, main_visible);
    self->UpdateMusicDownloadUi();
    emote_unlock(self->emote_handle_);
}

namespace {
// 解析单行 [mm:ss.xx] / [mm:ss] 时间戳。返回毫秒，解析失败返回 -1。
int ParseLrcTimestamp(const std::string& time_str)
{
    auto colon = time_str.find(':');
    if (colon == std::string::npos) {
        return -1;
    }
    // 元数据行（例如 [ti:xxx] / [ar:xxx]）冒号左边是字母，跳过
    for (size_t i = 0; i < colon; ++i) {
        if (std::isalpha(static_cast<unsigned char>(time_str[i]))) {
            return -1;
        }
    }
    try {
        int minutes = std::stoi(time_str.substr(0, colon));
        float seconds = std::stof(time_str.substr(colon + 1));
        if (minutes < 0 || seconds < 0.0f) {
            return -1;
        }
        return minutes * 60 * 1000 + static_cast<int>(seconds * 1000.0f + 0.5f);
    } catch (...) {
        return -1;
    }
}

// 解析 [length:MM:SS.xx] / [length:MM:SS]，返回毫秒；失败返回 -1。
int ParseLrcLengthMs(const std::string& tag)
{
    // 允许大小写
    if (tag.size() < 7) return -1;
    std::string lower = tag;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower.rfind("length:", 0) != 0) return -1;
    const std::string v = tag.substr(7);
    auto colon = v.find(':');
    if (colon == std::string::npos) return -1;
    try {
        const int minutes = std::stoi(v.substr(0, colon));
        const float seconds = std::stof(v.substr(colon + 1));
        if (minutes < 0 || seconds < 0.0f) return -1;
        return minutes * 60 * 1000 + static_cast<int>(seconds * 1000.0f + 0.5f);
    } catch (...) {
        return -1;
    }
}
} // namespace

bool EmoteDisplay::LoadMusicLyricsFromFile(const std::string& lrc_path)
{
    ClearMusicLyrics();
    if (lrc_path.empty()) {
        return false;
    }
    struct stat st;
    if (stat(lrc_path.c_str(), &st) != 0 || st.st_size <= 0) {
        ESP_LOGW(TAG, "Lyrics file missing: %s", lrc_path.c_str());
        return false;
    }

    std::ifstream ifs(lrc_path);
    if (!ifs.is_open()) {
        ESP_LOGW(TAG, "Lyrics file open failed: %s", lrc_path.c_str());
        return false;
    }

    std::vector<std::pair<int, std::string>> parsed;
    int length_ms = -1;
    int max_stamp_ms = -1;
    std::string line;
    while (std::getline(ifs, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        // 一行可能含多个时间戳：[00:01.00][00:30.00]xxx
        size_t cursor = 0;
        std::vector<int> stamps;
        while (cursor < line.size() && line[cursor] == '[') {
            size_t close_pos = line.find(']', cursor);
            if (close_pos == std::string::npos) {
                break;
            }
            const std::string ts = line.substr(cursor + 1, close_pos - cursor - 1);
            // length 元数据：保存总时长，不进入歌词数组
            const int len = ParseLrcLengthMs(ts);
            if (len > 0) {
                length_ms = len;
                cursor = close_pos + 1;
                // 这一行通常只有一个 tag，后续不再解析时间戳
                stamps.clear();
                break;
            }
            const int ms = ParseLrcTimestamp(ts);
            if (ms < 0) {
                stamps.clear();
                cursor = close_pos + 1;
                break;
            }
            stamps.push_back(ms);
            if (ms > max_stamp_ms) {
                max_stamp_ms = ms;
            }
            cursor = close_pos + 1;
        }
        if (stamps.empty()) {
            continue;
        }
        std::string text = line.substr(cursor);
        // 去除前后空白
        const auto first = text.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) {
            text.clear();
        } else {
            const auto last = text.find_last_not_of(" \t\r\n");
            text = text.substr(first, last - first + 1);
        }
        // 过滤类似 “[01:07.74]” 这种“只有时间戳没有歌词文本”的空行
        if (text.empty()) {
            continue;
        }
        for (int ms : stamps) {
            parsed.emplace_back(ms, text);
        }
    }

    if (parsed.empty()) {
        ESP_LOGW(TAG, "Lyrics parsed empty: %s", lrc_path.c_str());
        return false;
    }

    std::sort(parsed.begin(), parsed.end(),
              [](const std::pair<int, std::string>& a, const std::pair<int, std::string>& b) {
                  return a.first < b.first;
              });

    if (emote_lock(emote_handle_) != ESP_OK) {
        return false;
    }
    music_lyrics_ = std::move(parsed);
    music_lyric_index_ = -1;
    music_lyrics_loaded_ = true;
    // 只有歌词文件明确提供 [length:..] 时，才用于音乐页右侧总时间。
    // 最后一行歌词时间戳不是歌曲总时长，本地音乐拿不到准确时长时显示 --:--。
    if (length_ms > 0) {
        music_duration_seconds_ = length_ms / 1000;
    }
    ESP_LOGI(TAG, "Lyrics duration resolved: length_ms=%d max_stamp_ms=%d duration_s=%d path=%s",
             length_ms, max_stamp_ms, music_duration_seconds_, lrc_path.c_str());
    UpdateMusicLyricLine();
    UpdateMusicUi();
    emote_unlock(emote_handle_);

    ESP_LOGI(TAG, "Loaded %u lyric lines from %s",
             static_cast<unsigned>(music_lyrics_.size()), lrc_path.c_str());
    return true;
}

void EmoteDisplay::SetMusicLyricsFromTimestampedLines(const std::vector<std::pair<int, std::string>>& lines)
{
    // 在线歌词下发：过滤空文本行，按时间排序后写入 music_lyrics_
    std::vector<std::pair<int, std::string>> filtered;
    filtered.reserve(lines.size());
    for (const auto& it : lines) {
        std::string text = it.second;
        const auto first = text.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) {
            continue;
        }
        const auto last = text.find_last_not_of(" \t\r\n");
        text = text.substr(first, last - first + 1);
        if (text.empty()) continue;
        filtered.emplace_back(it.first, std::move(text));
    }
    std::sort(filtered.begin(), filtered.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }
    if (filtered.empty()) {
        // 进入“暂无歌词”
        music_lyrics_.clear();
        music_lyric_index_ = -1;
        music_lyrics_loaded_ = false;
    } else {
        music_lyrics_ = std::move(filtered);
        music_lyric_index_ = -1;
        music_lyrics_loaded_ = true;
    }
    UpdateMusicLyricLine();
    emote_unlock(emote_handle_);
}

void EmoteDisplay::ClearMusicLyrics()
{
    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }
    music_lyrics_.clear();
    music_lyric_index_ = -1;
    music_lyrics_loaded_ = false;
    if (music_lyric_prev_label_) gfx_label_set_text(music_lyric_prev_label_, " ");
    if (music_lyric_label_) gfx_label_set_text(music_lyric_label_, Lang::Strings::MUSIC_NO_LYRIC);
    if (music_lyric_next_label_) gfx_label_set_text(music_lyric_next_label_, " ");
    emote_unlock(emote_handle_);
}

void EmoteDisplay::UpdateMusicLyricLine()
{
    auto hide_lyrics = [&]() {
        if (music_lyric_prev_label_) gfx_obj_set_visible(music_lyric_prev_label_, false);
        if (music_lyric_label_) gfx_obj_set_visible(music_lyric_label_, false);
        if (music_lyric_next_label_) gfx_obj_set_visible(music_lyric_next_label_, false);
    };

    // Lyrics are part of the music page only. Keep them hidden while the
    // expression page is still visible during the short online-play transition.
    if (!music_page_visible_ || music_playlist_visible_ || music_download_progress_visible_) {
        hide_lyrics();
        return;
    }
    if (music_lyric_label_ == nullptr) {
        return;
    }
    if (!music_lyrics_loaded_ || music_lyrics_.empty()) {
        if (music_lyric_prev_label_) {
            gfx_label_set_text(music_lyric_prev_label_, " ");
            gfx_obj_set_visible(music_lyric_prev_label_, false);
        }
        gfx_label_set_text(music_lyric_label_, Lang::Strings::MUSIC_NO_LYRIC);
        gfx_obj_set_visible(music_lyric_label_, true);
        if (music_lyric_next_label_) {
            gfx_label_set_text(music_lyric_next_label_, " ");
            gfx_obj_set_visible(music_lyric_next_label_, false);
        }
        music_lyric_index_ = -1;
        return;
    }
    // 用音频真实进度（含解码-缓冲补偿）+ 微调匹配 LRC 时间戳，
    // 避免软件 1Hz 计时器跟音频帧时基漂移导致的歌词与歌声不同步。
    const int64_t played_ms = QueryAudioProgressMs(music_progress_seconds_);
    const int progress_ms = static_cast<int>(played_ms) + kLyricFineTuneMs;
    int new_index = -1;
    for (size_t i = 0; i < music_lyrics_.size(); ++i) {
        if (music_lyrics_[i].first <= progress_ms) {
            new_index = static_cast<int>(i);
        } else {
            break;
        }
    }
    if (new_index == music_lyric_index_) {
        return;
    }
    music_lyric_index_ = new_index;

    auto trim_inplace = [](std::string& s) {
        size_t start = 0;
        while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) start++;
        size_t end = s.size();
        while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) end--;
        if (start == 0 && end == s.size()) return;
        s = s.substr(start, end - start);
    };

    auto line_at = [&](int idx) -> std::string {
        if (idx < 0 || idx >= static_cast<int>(music_lyrics_.size())) return " ";
        std::string s = music_lyrics_[static_cast<size_t>(idx)].second;
        trim_inplace(s);
        return s.empty() ? std::string() : s;
    };

    const std::string prev = line_at(new_index - 1);
    const std::string cur  = line_at(new_index);
    const std::string next = line_at(new_index + 1);

    if (music_lyric_prev_label_) {
        gfx_label_set_text(music_lyric_prev_label_, prev.empty() ? " " : prev.c_str());
        gfx_obj_set_visible(music_lyric_prev_label_, !prev.empty());
    }
    gfx_label_set_text(music_lyric_label_, cur.empty() ? " " : cur.c_str());
    gfx_obj_set_visible(music_lyric_label_, !cur.empty());
    if (music_lyric_next_label_) {
        gfx_label_set_text(music_lyric_next_label_, next.empty() ? " " : next.c_str());
        gfx_obj_set_visible(music_lyric_next_label_, !next.empty());
    }
}

} // namespace emote
