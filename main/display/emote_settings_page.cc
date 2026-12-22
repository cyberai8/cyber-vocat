#include "emote_display.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cinttypes>
#include <string>

#include <esp_log.h>
#include <esp_app_desc.h>
#include <esp_timer.h>
#include <lvgl.h>

#include "application.h"
#include "audio_codec.h"
#include "board.h"
#include "dual_network_board.h"
#include "settings.h"
#include "system_info.h"
#include "wifi_board.h"
#include <wifi_manager.h>
#include <ssid_manager.h>

#include "boards/esp-vocat/esp_vocat_settings.h"
#include "assets/lang_config.h"

LV_FONT_DECLARE(font_puhui_basic_20_4);

namespace emote {

namespace {

constexpr const char* TAG = "EmoteSettingsPage";

// Settings UI styling (kept distinct from clock page constants).
constexpr uint32_t kSetColBg = 0x000000;
constexpr uint32_t kSetColTextPri = 0xFFFFFF;
constexpr uint32_t kSetColTextDim = 0x8896A8;
constexpr uint32_t kSetColAccent = 0x3DC9F0;
constexpr uint32_t kSetColRowBg = 0x2A2F3A;
constexpr uint32_t kSetColBackBg = 0x12161E;

constexpr int kFont20LineH = 38;

constexpr int kSetTitleTopY = 16;
constexpr int kSetTitleHeight = kFont20LineH + 9;
constexpr int kSetBackTopY = kSetTitleTopY + kSetTitleHeight + 4;
constexpr int kSetBackH = 36;
constexpr int kSetBackW = 200;
constexpr int kSetBackHitY = kSetBackTopY + kSetBackH / 2;
constexpr int kSetBackHitW = kSetBackW + 40;
constexpr int kSetBackHitH = kSetBackH + 12;
constexpr int kSetRowClipMinTopY = kSetBackTopY + kSetBackH + 10;

constexpr int kSetRowsTopY = kSetRowClipMinTopY + 8;
constexpr int kSetRowStride = 72;
constexpr int kSetRowH = 62;
constexpr int kSetRowW = 280;
constexpr int kSetRowCount = 12;
constexpr int kSetInfoValueTopOfs = 30;
constexpr int kSetInfoValueH = 26;
constexpr int kSetInfoValueW = 260;

constexpr int kVolSliderRow = 3;
constexpr int kVolSliderW = 220;
constexpr int kVolSliderH = 12;
constexpr int kVolKnobSize = 24;
constexpr int kSettingsBluetoothRow = 9;
constexpr int kSettingsAboutRow = 10;
constexpr int64_t kSettingsBtScanDurationUs = 8 * 1000 * 1000;
constexpr int64_t kSettingsBtScanRefreshUs = 500 * 1000;

const void* GetSettingsCjkFont(emote_handle_t handle)
{
    void* loaded = emote_get_text_font(handle);
    if (loaded) return loaded;
    return &font_puhui_basic_20_4;
}

bool HitRect(int x, int y, int cx, int cy, int w, int h)
{
    const int hw = w / 2;
    const int hh = h / 2;
    return x >= cx - hw && x <= cx + hw && y >= cy - hh && y <= cy + hh;
}

void StyleLabel(gfx_obj_t* obj, int w, int h, uint32_t color,
                gfx_text_align_t align, const void* font,
                bool fill_bg, uint32_t bg_color, int bg_radius = -1)
{
    if (!obj) return;
    gfx_obj_set_size(obj, static_cast<uint16_t>(w), static_cast<uint16_t>(h));
    gfx_label_set_long_mode(obj, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(obj, align);
    gfx_label_set_vertical_align(obj, 1);
    gfx_label_set_color(obj, GFX_COLOR_HEX(color));
    gfx_label_set_font(obj, const_cast<void*>(font));
    if (fill_bg) {
        gfx_label_set_bg_color(obj, GFX_COLOR_HEX(bg_color));
        gfx_label_set_bg_enable(obj, true);
        const int radius = (bg_radius >= 0) ? bg_radius : (std::min(w, h) / 2);
        gfx_label_set_bg_radius(obj, static_cast<uint16_t>(std::max(0, radius)));
    } else {
        gfx_label_set_bg_enable(obj, false);
        gfx_label_set_bg_radius(obj, 0);
    }
}

void SafeSetText(gfx_obj_t* obj, const char* text)
{
    if (!obj) return;
    gfx_label_set_text(obj, text ? text : "");
}

std::string SettingsBackText(bool subpage)
{
    if (!subpage) {
        return Lang::Strings::UI_BACK_HOME;
    }
    return std::string("< ") + Lang::Strings::UI_BACK;
}

const char* CurrentLanguageName()
{
    const char* code = Lang::GetCode();
    if (std::strcmp(code, "en-US") == 0) {
        return Lang::Strings::SETTINGS_LANG_EN;
    }
    if (std::strcmp(code, "ru-RU") == 0) {
        return Lang::Strings::SETTINGS_LANG_RU;
    }
    return Lang::Strings::SETTINGS_LANG_ZH;
}

void FormatLanguageRow(char* buf, size_t buf_size)
{
    std::snprintf(buf, buf_size, "%s: %s",
                  Lang::Strings::SETTINGS_LANGUAGE,
                  CurrentLanguageName());
}

static void RestoreSettingsRowTextLayout(gfx_obj_t* row)
{
    if (!row) {
        return;
    }
    gfx_label_set_text_align(row, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_vertical_align(row, 1);
}

static void ApplySettingsAboutRowLayout(gfx_obj_t* name_row, gfx_obj_t* value_row, int top_y)
{
    if (name_row) {
        gfx_obj_align(name_row, GFX_ALIGN_TOP_MID, 0, top_y);
        gfx_label_set_text_align(name_row, GFX_TEXT_ALIGN_CENTER);
        gfx_label_set_vertical_align(name_row, 0);
        gfx_label_set_color(name_row, GFX_COLOR_HEX(kSetColTextPri));
        gfx_label_set_bg_enable(name_row, false);
    }
    if (value_row) {
        gfx_obj_align(value_row, GFX_ALIGN_TOP_MID, 0, top_y + kSetInfoValueTopOfs);
        gfx_label_set_text_align(value_row, GFX_TEXT_ALIGN_CENTER);
        gfx_label_set_vertical_align(value_row, 1);
        gfx_label_set_color(value_row, GFX_COLOR_HEX(0x000000));
        gfx_label_set_bg_color(value_row, GFX_COLOR_HEX(kSetColAccent));
        gfx_label_set_bg_enable(value_row, true);
        gfx_label_set_bg_radius(value_row, static_cast<uint16_t>(kSetInfoValueH / 2));
    }
}

std::string ExtractJsonStringField(const std::string& json, const char* key)
{
    if (key == nullptr || key[0] == '\0') {
        return {};
    }
    const std::string token = std::string("\"") + key + "\":\"";
    const size_t begin = json.find(token);
    if (begin == std::string::npos) {
        return {};
    }
    const size_t value_start = begin + token.size();
    const size_t value_end = json.find('"', value_start);
    if (value_end == std::string::npos || value_end <= value_start) {
        return {};
    }
    return json.substr(value_start, value_end - value_start);
}

int SliderValueFromTouchX(int tx, int row_center_x, int row_w, int min_value, int max_value)
{
    const int row_left = row_center_x - row_w / 2;
    int value = ((tx - row_left) * 100 + row_w / 2) / row_w;
    value = std::max(min_value, std::min(max_value, value));
    return value;
}

int SettingsCompactRowSlot(int row_index, const std::array<bool, kSetRowCount>& enabled)
{
    if (row_index < 0 || row_index >= kSetRowCount || !enabled[row_index]) {
        return -1;
    }
    int slot = 0;
    for (int j = 0; j < row_index; ++j) {
        if (enabled[j]) {
            ++slot;
        }
    }
    return slot;
}

int SettingsRowTopY(int row_index, int scroll_y, const std::array<bool, kSetRowCount>& enabled)
{
    const int slot = SettingsCompactRowSlot(row_index, enabled);
    if (slot < 0) {
        return -1;
    }
    return kSetRowsTopY + slot * kSetRowStride + scroll_y;
}

void UpdateSliderVisual(gfx_obj_t* indicator, gfx_obj_t* knob, int screen_width, int value_percent,
                        int slider_row_index, int scroll_y,
                        const std::array<bool, kSetRowCount>& enabled)
{
    const int slot = SettingsCompactRowSlot(slider_row_index, enabled);
    if (slot < 0) {
        return;
    }
    const int clamped = std::max(0, std::min(100, value_percent));
    const int slider_top_y = kSetRowsTopY + slot * kSetRowStride + scroll_y + (kSetRowH - kVolSliderH) / 2;
    const int slider_left = (screen_width - kVolSliderW) / 2;
    const int fill_w = std::max(1, (clamped * kVolSliderW + 50) / 100);
    const int knob_cx = slider_left + (clamped * kVolSliderW + 50) / 100;
    const int knob_x = std::max(slider_left - kVolKnobSize / 2,
                                std::min(slider_left + kVolSliderW - kVolKnobSize / 2,
                                         knob_cx - kVolKnobSize / 2));
    gfx_obj_set_size(indicator, fill_w, kVolSliderH);
    gfx_obj_set_pos(indicator, slider_left, slider_top_y);
    gfx_obj_set_pos(knob, knob_x, slider_top_y - (kVolKnobSize - kVolSliderH) / 2);
}

int SettingsListMinScrollY(int screen_height, const std::array<bool, kSetRowCount>& enabled,
                         int last_row_center_target_y = -1)
{
    int enabled_count = 0;
    int last_enabled_index = -1;
    for (int i = 0; i < kSetRowCount; ++i) {
        if (enabled[i]) {
            last_enabled_index = i;
            ++enabled_count;
        }
    }
    if (enabled_count == 0) {
        return 0;
    }
    const int last_slot = enabled_count - 1;
    const int content_bottom = kSetRowsTopY + last_slot * kSetRowStride + kSetRowH;
    const int visible_bottom = screen_height - 12;
    int min_scroll = visible_bottom - content_bottom;

    if (last_row_center_target_y >= 0 && last_enabled_index >= 0) {
        const int last_slot_idx = SettingsCompactRowSlot(last_enabled_index, enabled);
        if (last_slot_idx >= 0) {
            const int last_top_at_zero = kSetRowsTopY + last_slot_idx * kSetRowStride;
            const int scroll_for_center =
                last_row_center_target_y - kSetRowH / 2 - last_top_at_zero;
            min_scroll = std::min(min_scroll, scroll_for_center);
        }
    }
    return std::min(0, min_scroll);
}

int SettingsListMinScrollYForPage(int screen_height, bool about_visible,
                                  const std::array<bool, kSetRowCount>& enabled)
{
    if (about_visible) {
        return SettingsListMinScrollY(screen_height, enabled, screen_height / 2);
    }
    return SettingsListMinScrollY(screen_height, enabled);
}

} // namespace

void EmoteDisplay::ApplySettingsListLayout()
{
    gfx_obj_t* const rows[kSetRowCount] = {
        settings_realtime_row_label_,
        settings_doa_row_label_,
        settings_wifi_row_label_,
        settings_mute_row_label_,
        settings_power_save_row_label_,
        settings_brightness_row_label_,
        settings_gyro_row_label_,
        settings_head_touch_row_label_,
        settings_language_row_label_,
        settings_bluetooth_row_label_,
        settings_shutdown_row_label_,
        settings_about_row_label_,
    };

    const bool main_list_clip = !settings_about_visible_ && !settings_wifi_visible_
        && !settings_wifi_detail_visible_ && !settings_volume_visible_
        && !settings_brightness_visible_ && !settings_language_visible_
        && !settings_bluetooth_visible_ && !settings_bluetooth_speaker_visible_
        && !settings_bluetooth_source_visible_ && !settings_bluetooth_source_results_visible_
        && !settings_bluetooth_source_saved_visible_;
    const bool scrollable_subpage =
        settings_about_visible_ || settings_wifi_visible_ || settings_wifi_detail_visible_
        || settings_language_visible_ || settings_bluetooth_source_visible_
        || settings_bluetooth_source_results_visible_ || settings_bluetooth_source_saved_visible_;

    for (int i = 0; i < kSetRowCount; ++i) {
        if (rows[i] == nullptr) {
            continue;
        }
        if (!settings_row_enabled_[i]) {
            gfx_obj_set_visible(rows[i], false);
            continue;
        }

        const int top_y = SettingsRowTopY(i, settings_list_scroll_y_, settings_row_enabled_);
        gfx_obj_align(rows[i], GFX_ALIGN_TOP_MID, 0, top_y);
        bool visible = true;
        if (main_list_clip) {
            visible = top_y >= kSetRowClipMinTopY;
        } else if (scrollable_subpage) {
            const int row_bottom = top_y + kSetRowH;
            visible = row_bottom > kSetRowClipMinTopY && top_y < height_ - 12;
        }
        gfx_obj_set_visible(rows[i], visible);
    }

    // 设备信息页：属性值标签跟随属性名行滚动
    if (settings_about_visible_) {
        gfx_obj_t* const name_rows[7] = {
            settings_realtime_row_label_,
            settings_doa_row_label_,
            settings_wifi_row_label_,
            settings_mute_row_label_,
            settings_power_save_row_label_,
            settings_brightness_row_label_,
            settings_gyro_row_label_,
        };
        gfx_obj_t* const value_rows[7] = {
            settings_info_value_0_,
            settings_info_value_1_,
            settings_info_value_2_,
            settings_info_value_3_,
            settings_info_value_4_,
            settings_info_value_5_,
            settings_info_value_6_,
        };
        for (int i = 0; i < 7; ++i) {
            if (!settings_row_enabled_[i]) {
                if (name_rows[i]) {
                    gfx_obj_set_visible(name_rows[i], false);
                }
                if (value_rows[i]) {
                    gfx_obj_set_visible(value_rows[i], false);
                }
                continue;
            }
            const int top_y = SettingsRowTopY(i, settings_list_scroll_y_, settings_row_enabled_);
            const bool visible = (top_y + kSetInfoValueTopOfs + kSetInfoValueH) > kSetRowClipMinTopY &&
                           top_y < height_ - 12;
            ApplySettingsAboutRowLayout(name_rows[i], value_rows[i], top_y);
            gfx_obj_set_visible(name_rows[i], visible);
            if (value_rows[i]) {
                gfx_obj_set_visible(value_rows[i], visible);
            }
        }
    }
}

void EmoteDisplay::AlignSettingsRows()
{
    ApplySettingsListLayout();
}

bool EmoteDisplay::IsSettingsScrollableList() const
{
    return settings_page_visible_ && !settings_wifi_visible_ && !settings_wifi_detail_visible_
        && !settings_volume_visible_ && !settings_brightness_visible_
        && !settings_language_visible_ && !settings_bluetooth_visible_
        && !settings_bluetooth_speaker_visible_;
}

bool EmoteDisplay::ApplySettingsScrollDeltaUnderLock(int dy)
{
    if (dy == 0 || !IsSettingsScrollableList()) {
        return false;
    }
    const int min_scroll =
        SettingsListMinScrollYForPage(height_, settings_about_visible_, settings_row_enabled_);
    const int old_y = settings_list_scroll_y_;
    settings_list_scroll_y_ = std::max(min_scroll, std::min(0, settings_list_scroll_y_ + dy));
    if (settings_list_scroll_y_ == old_y) {
        return false;
    }
    ApplySettingsListLayout();
    emote_notify_all_refresh(emote_handle_);
    return true;
}

void EmoteDisplay::StopSettingsScrollInertia()
{
    settings_scroll_inertia_active_ = false;
    settings_scroll_velocity_px_s_ = 0.0f;
    if (settings_scroll_timer_) {
        esp_timer_stop(settings_scroll_timer_);
    }
}

void EmoteDisplay::StartSettingsScrollInertia(float velocity_px_s)
{
    if (!settings_scroll_timer_ || !IsSettingsScrollableList()) {
        return;
    }
    constexpr float kMinVelocityPxS = 260.0f;
    constexpr float kMaxVelocityPxS = 2200.0f;
    if (std::fabs(velocity_px_s) < kMinVelocityPxS) {
        StopSettingsScrollInertia();
        return;
    }
    settings_scroll_velocity_px_s_ =
        std::max(-kMaxVelocityPxS, std::min(kMaxVelocityPxS, velocity_px_s));
    settings_scroll_inertia_active_ = true;
    esp_timer_stop(settings_scroll_timer_);
    esp_timer_start_periodic(settings_scroll_timer_, 16000);
}

void EmoteDisplay::OnSettingsScrollInertiaTick(void* arg)
{
    auto* self = static_cast<EmoteDisplay*>(arg);
    if (self == nullptr || !self->settings_scroll_inertia_active_ ||
        self->emote_handle_ == nullptr || !self->IsSettingsScrollableList()) {
        if (self != nullptr) {
            self->StopSettingsScrollInertia();
        }
        return;
    }

    constexpr float kFrameSeconds = 0.016f;
    constexpr float kFriction = 0.90f;
    constexpr float kStopVelocityPxS = 80.0f;

    const int dy = static_cast<int>(std::lround(self->settings_scroll_velocity_px_s_ * kFrameSeconds));
    if (dy == 0 || std::fabs(self->settings_scroll_velocity_px_s_) < kStopVelocityPxS) {
        self->StopSettingsScrollInertia();
        return;
    }

    if (emote_lock(self->emote_handle_) != ESP_OK) {
        return;
    }
    const bool moved = self->ApplySettingsScrollDeltaUnderLock(dy);
    emote_unlock(self->emote_handle_);

    if (!moved) {
        self->StopSettingsScrollInertia();
        return;
    }
    self->settings_scroll_velocity_px_s_ *= kFriction;
}

void EmoteDisplay::OnSettingsBtScanTick(void* arg)
{
    auto* self = static_cast<EmoteDisplay*>(arg);
    if (self == nullptr || self->emote_handle_ == nullptr) {
        return;
    }

    const bool scan_refresh_active =
        self->settings_bluetooth_source_visible_ &&
        self->settings_bluetooth_source_results_visible_ &&
        self->settings_bluetooth_source_scanning_;
    const bool connect_refresh_active = false;

    if (!self->settings_page_visible_ || !self->settings_bluetooth_source_visible_ ||
        (!scan_refresh_active && !connect_refresh_active)) {
        if (self->settings_bluetooth_scan_timer_) {
            esp_timer_stop(self->settings_bluetooth_scan_timer_);
        }
        return;
    }

    const int64_t now_us = esp_timer_get_time();
    if (scan_refresh_active && self->settings_bluetooth_scan_start_us_ > 0 &&
        now_us - self->settings_bluetooth_scan_start_us_ >= kSettingsBtScanDurationUs) {
        self->settings_bluetooth_source_scanning_ = false;
        self->settings_bluetooth_scan_start_us_ = 0;
    }


    if (emote_lock(self->emote_handle_) != ESP_OK) {
        return;
    }
    self->RefreshSettingsUi();
    emote_notify_all_refresh(self->emote_handle_);
    emote_unlock(self->emote_handle_);

    const bool keep_scan_refresh =
        self->settings_bluetooth_source_results_visible_ &&
        self->settings_bluetooth_source_scanning_;
    if (!keep_scan_refresh && !self->settings_bluetooth_source_connect_refresh_ &&
        self->settings_bluetooth_scan_timer_) {
        esp_timer_stop(self->settings_bluetooth_scan_timer_);
    }
}

void EmoteDisplay::BuildSettingsUi()
{
    if (!emote_handle_) return;
    if (settings_title_label_ != nullptr) return;

    settings_page_bg_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_bg");
    settings_title_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_title");
    settings_back_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_back");

    settings_realtime_row_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_row_realtime");
    settings_doa_row_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_row_doa");
    settings_wifi_row_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_row_wifi");
    settings_mute_row_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_row_mute");
    settings_power_save_row_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_row_power");
    settings_brightness_row_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_row_brightness");
    settings_gyro_row_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_row_gyro");
    settings_head_touch_row_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_row_head_touch");
    settings_language_row_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_row_language");
    settings_bluetooth_row_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_row_bluetooth");
    settings_shutdown_row_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_row_shutdown");
    settings_about_row_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_row_about");
    settings_hint_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_hint");
    settings_volume_track_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_vol_track");
    settings_volume_indicator_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_vol_ind");
    settings_volume_knob_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_vol_knob");
    settings_info_value_0_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_info_value_0");
    settings_info_value_1_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_info_value_1");
    settings_info_value_2_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_info_value_2");
    settings_info_value_3_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_info_value_3");
    settings_info_value_4_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_info_value_4");
    settings_info_value_5_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_info_value_5");
    settings_info_value_6_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_set_info_value_6");

    if (!settings_page_bg_ || !settings_title_label_ || !settings_back_label_ ||
        !settings_realtime_row_label_ || !settings_doa_row_label_ || !settings_wifi_row_label_ ||
        !settings_mute_row_label_ || !settings_power_save_row_label_ ||
        !settings_brightness_row_label_ || !settings_gyro_row_label_ ||
        !settings_head_touch_row_label_ || !settings_language_row_label_ ||
        !settings_bluetooth_row_label_ || !settings_shutdown_row_label_ || !settings_about_row_label_ ||
        !settings_volume_track_ ||
        !settings_volume_indicator_ || !settings_volume_knob_ ||
        !settings_info_value_0_ || !settings_info_value_1_ || !settings_info_value_2_ ||
        !settings_info_value_3_ || !settings_info_value_4_ || !settings_info_value_5_ ||
        !settings_info_value_6_) {
        ESP_LOGE(TAG, "BuildSettingsUi: failed to create some objects");
        return;
    }

    const void* cjk_font = GetSettingsCjkFont(emote_handle_);
    const void* ascii_20 = &font_puhui_basic_20_4;

    gfx_obj_align(settings_page_bg_, GFX_ALIGN_CENTER, 0, 0);
    StyleLabel(settings_page_bg_, width_, height_, kSetColBg, GFX_TEXT_ALIGN_CENTER,
               ascii_20, true, kSetColBg, 0);
    gfx_label_set_text(settings_page_bg_, " ");
    gfx_obj_set_visible(settings_page_bg_, false);

    gfx_obj_align(settings_title_label_, GFX_ALIGN_TOP_MID, 0, kSetTitleTopY);
    StyleLabel(settings_title_label_, 260, kSetTitleHeight,
               kSetColTextPri, GFX_TEXT_ALIGN_CENTER, cjk_font, false, 0, 0);
    gfx_label_set_text(settings_title_label_, Lang::Strings::SETTINGS_TITLE);
    gfx_obj_set_visible(settings_title_label_, false);

    gfx_obj_align(settings_back_label_, GFX_ALIGN_TOP_MID, 0, kSetBackTopY);
    StyleLabel(settings_back_label_, kSetBackW, kSetBackH,
               kSetColAccent, GFX_TEXT_ALIGN_CENTER, cjk_font, true, kSetColBackBg, kSetBackH / 2);
    gfx_label_set_text(settings_back_label_, Lang::Strings::UI_BACK_HOME);
    gfx_obj_set_visible(settings_back_label_, false);

    for (int i = 0; i < kSetRowCount; ++i) {
        gfx_obj_t* row = nullptr;
        if (i == 0) row = settings_realtime_row_label_;
        if (i == 1) row = settings_doa_row_label_;
        if (i == 2) row = settings_wifi_row_label_;
        if (i == 3) row = settings_mute_row_label_;
        if (i == 4) row = settings_power_save_row_label_;
        if (i == 5) row = settings_brightness_row_label_;
        if (i == 6) row = settings_gyro_row_label_;
        if (i == 7) row = settings_head_touch_row_label_;
        if (i == 8) row = settings_language_row_label_;
        if (i == kSettingsBluetoothRow) row = settings_bluetooth_row_label_;
        if (i == kSettingsAboutRow) row = settings_shutdown_row_label_;
        if (!row) continue;
        StyleLabel(row, kSetRowW, kSetRowH, kSetColTextPri, GFX_TEXT_ALIGN_CENTER,
                   cjk_font, true, kSetColRowBg, -1);
        gfx_label_set_text(row, "");
        gfx_obj_set_visible(row, false);
    }
    AlignSettingsRows();

    if (settings_hint_label_) {
        gfx_obj_align(settings_hint_label_, GFX_ALIGN_BOTTOM_MID, 0, -10);
        StyleLabel(settings_hint_label_, 260, kFont20LineH + 6,
                   kSetColTextDim, GFX_TEXT_ALIGN_CENTER, cjk_font, false, 0, 0);
        gfx_label_set_text(settings_hint_label_, " ");
        gfx_obj_set_visible(settings_hint_label_, false);
    }

    const int slider_top_y = kSetRowsTopY + kVolSliderRow * kSetRowStride + (kSetRowH - kVolSliderH) / 2;
    gfx_obj_set_pos(settings_volume_track_, (width_ - kVolSliderW) / 2, slider_top_y);
    StyleLabel(settings_volume_track_, kVolSliderW, kVolSliderH, kSetColTextPri, GFX_TEXT_ALIGN_CENTER,
               cjk_font, true, 0x3A3A3A, kVolSliderH / 2);
    gfx_label_set_text(settings_volume_track_, " ");
    gfx_obj_set_visible(settings_volume_track_, false);

    gfx_obj_set_pos(settings_volume_indicator_, (width_ - kVolSliderW) / 2, slider_top_y);
    StyleLabel(settings_volume_indicator_, 1, kVolSliderH, kSetColTextPri, GFX_TEXT_ALIGN_CENTER,
               cjk_font, true, kSetColAccent, kVolSliderH / 2);
    gfx_label_set_text(settings_volume_indicator_, " ");
    gfx_obj_set_visible(settings_volume_indicator_, false);

    gfx_obj_set_pos(settings_volume_knob_, (width_ - kVolSliderW) / 2 - kVolKnobSize / 2,
                    slider_top_y - (kVolKnobSize - kVolSliderH) / 2);
    StyleLabel(settings_volume_knob_, kVolKnobSize, kVolKnobSize, kSetColTextPri, GFX_TEXT_ALIGN_CENTER,
               cjk_font, true, 0x00A8D9, kVolKnobSize / 2);
    gfx_label_set_text(settings_volume_knob_, " ");
    gfx_obj_set_visible(settings_volume_knob_, false);

    gfx_obj_t* const info_values[7] = {
        settings_info_value_0_, settings_info_value_1_, settings_info_value_2_, settings_info_value_3_,
        settings_info_value_4_, settings_info_value_5_, settings_info_value_6_,
    };
    for (auto* v : info_values) {
        StyleLabel(v, kSetInfoValueW, kSetInfoValueH, 0x000000, GFX_TEXT_ALIGN_CENTER, cjk_font, true, kSetColAccent, kSetInfoValueH / 2);
        gfx_label_set_text(v, "");
        gfx_obj_set_visible(v, false);
    }
}

void EmoteDisplay::SetSettingsRowActive(gfx_obj_t* row, bool active)
{
    if (!row) return;
    if (active) {
        gfx_label_set_color(row, GFX_COLOR_HEX(0x000000));
        gfx_label_set_bg_color(row, GFX_COLOR_HEX(kSetColAccent));
        gfx_label_set_bg_enable(row, true);
        gfx_label_set_bg_radius(row, static_cast<uint16_t>(kSetRowH / 2));
    } else {
        gfx_label_set_color(row, GFX_COLOR_HEX(kSetColTextPri));
        gfx_label_set_bg_color(row, GFX_COLOR_HEX(kSetColRowBg));
        gfx_label_set_bg_enable(row, true);
        gfx_label_set_bg_radius(row, static_cast<uint16_t>(kSetRowH / 2));
    }
}

namespace {
void SetSettingsRowDisabled(gfx_obj_t* row)
{
    if (!row) return;
    gfx_label_set_color(row, GFX_COLOR_HEX(kSetColTextDim));
    gfx_label_set_bg_color(row, GFX_COLOR_HEX(0x171A20));
    gfx_label_set_bg_enable(row, true);
    gfx_label_set_bg_radius(row, static_cast<uint16_t>(kSetRowH / 2));
}

std::string GetSavedWifiSsid()
{
    const auto& ssid_list = SsidManager::GetInstance().GetSsidList();
    if (ssid_list.empty()) {
        return {};
    }
    return ssid_list.front().ssid;
}
} // namespace

void EmoteDisplay::RefreshSettingsUi()
{
    if (!emote_handle_) return;
    if (!settings_title_label_) return;

    const bool subpage_visible = settings_about_visible_ || settings_wifi_visible_ ||
        settings_wifi_detail_visible_ || settings_volume_visible_ ||
        settings_brightness_visible_ || settings_language_visible_ ||
        settings_bluetooth_visible_ || settings_bluetooth_speaker_visible_ ||
        settings_bluetooth_source_visible_ || settings_bluetooth_source_results_visible_ ||
        settings_bluetooth_source_saved_visible_;
    if (settings_back_label_) {
        const std::string back_text = SettingsBackText(subpage_visible);
        SafeSetText(settings_back_label_, back_text.c_str());
        gfx_obj_align(settings_back_label_, GFX_ALIGN_TOP_MID, 0, kSetBackTopY);
        gfx_obj_set_visible(settings_back_label_, settings_page_visible_);
    }

    settings_row_enabled_.fill(false);
    gfx_obj_set_visible(settings_volume_track_, false);
    gfx_obj_set_visible(settings_volume_indicator_, false);
    gfx_obj_set_visible(settings_volume_knob_, false);
    gfx_obj_set_visible(settings_info_value_0_, false);
    gfx_obj_set_visible(settings_info_value_1_, false);
    gfx_obj_set_visible(settings_info_value_2_, false);
    gfx_obj_set_visible(settings_info_value_3_, false);
    gfx_obj_set_visible(settings_info_value_4_, false);
    gfx_obj_set_visible(settings_info_value_5_, false);
    gfx_obj_set_visible(settings_info_value_6_, false);

    RestoreSettingsRowTextLayout(settings_realtime_row_label_);
    RestoreSettingsRowTextLayout(settings_doa_row_label_);
    RestoreSettingsRowTextLayout(settings_wifi_row_label_);
    RestoreSettingsRowTextLayout(settings_mute_row_label_);
    RestoreSettingsRowTextLayout(settings_power_save_row_label_);
    RestoreSettingsRowTextLayout(settings_brightness_row_label_);
    RestoreSettingsRowTextLayout(settings_gyro_row_label_);
    RestoreSettingsRowTextLayout(settings_head_touch_row_label_);
    RestoreSettingsRowTextLayout(settings_language_row_label_);
    RestoreSettingsRowTextLayout(settings_bluetooth_row_label_);
    RestoreSettingsRowTextLayout(settings_shutdown_row_label_);
    RestoreSettingsRowTextLayout(settings_about_row_label_);


    if (settings_language_visible_) {
        const char* code = Lang::GetCode();
        SafeSetText(settings_title_label_, Lang::Strings::SETTINGS_LANG_PAGE_TITLE);
        settings_list_scroll_y_ = 0;
        settings_row_enabled_.fill(false);
        settings_row_enabled_[0] = true;
        settings_row_enabled_[1] = true;
        settings_row_enabled_[2] = true;

        SafeSetText(settings_realtime_row_label_, Lang::Strings::SETTINGS_LANG_ZH);
        SafeSetText(settings_doa_row_label_, Lang::Strings::SETTINGS_LANG_EN);
        SafeSetText(settings_wifi_row_label_, Lang::Strings::SETTINGS_LANG_RU);
        SetSettingsRowActive(settings_realtime_row_label_, std::strcmp(code, "zh-CN") == 0);
        SetSettingsRowActive(settings_doa_row_label_, std::strcmp(code, "en-US") == 0);
        SetSettingsRowActive(settings_wifi_row_label_, std::strcmp(code, "ru-RU") == 0);
        ApplySettingsListLayout();
        return;
    }


    if (settings_wifi_detail_visible_) {
        auto* dual_board = dynamic_cast<DualNetworkBoard*>(&Board::GetInstance());
        const NetworkType current_network = dual_board != nullptr ? dual_board->GetNetworkType() : NetworkType::WIFI;
        const std::string saved_ssid = GetSavedWifiSsid();
        SafeSetText(settings_title_label_, Lang::Strings::SETTINGS_WIFI_PAGE_TITLE);
        settings_list_scroll_y_ = 0;
        settings_row_enabled_[0] = true;
        settings_row_enabled_[1] = true;

        if (current_network == NetworkType::WIFI) {
            std::string ssid = WifiManager::GetInstance().GetSsid();
            if (ssid.empty()) {
                ssid = saved_ssid.empty() ? Lang::Strings::SETTINGS_NOT_CONNECTED : saved_ssid;
            }
            char ssid_text[128];
            std::snprintf(ssid_text, sizeof(ssid_text), Lang::Strings::SETTINGS_CURRENT_NETWORK_FMT, ssid.c_str());
            SafeSetText(settings_realtime_row_label_, ssid_text);
            SetSettingsRowActive(settings_realtime_row_label_, false);
        } else if (!saved_ssid.empty()) {
            char ssid_text[128];
            std::snprintf(ssid_text, sizeof(ssid_text), Lang::Strings::SETTINGS_SAVED_NETWORK_FMT, saved_ssid.c_str());
            SafeSetText(settings_realtime_row_label_, ssid_text);
            SetSettingsRowActive(settings_realtime_row_label_, false);
        } else {
            SafeSetText(settings_realtime_row_label_, Lang::Strings::SETTINGS_NO_SAVED_WIFI);
            SetSettingsRowDisabled(settings_realtime_row_label_);
        }
        SafeSetText(settings_doa_row_label_, Lang::Strings::SETTINGS_RECONFIG_WIFI);

        SetSettingsRowActive(settings_doa_row_label_, true);
        ApplySettingsListLayout();
        return;
    }

    if (settings_wifi_visible_) {
        auto* dual_board = dynamic_cast<DualNetworkBoard*>(&Board::GetInstance());
        const bool ml307_available = dual_board != nullptr && dual_board->IsMl307Available();
        const NetworkType current_network = dual_board != nullptr ? dual_board->GetNetworkType() : NetworkType::WIFI;

        SafeSetText(settings_title_label_, Lang::Strings::SETTINGS_NETWORK_PAGE_TITLE);
        settings_list_scroll_y_ = 0;
        settings_row_enabled_[0] = true;
        settings_row_enabled_[1] = true;

        SafeSetText(settings_realtime_row_label_, Lang::Strings::SETTINGS_WIFI_LABEL);
        SafeSetText(settings_doa_row_label_, Lang::Strings::SETTINGS_4G_LABEL);

        SetSettingsRowActive(settings_realtime_row_label_, current_network == NetworkType::WIFI);
        if (ml307_available) {
            SetSettingsRowActive(settings_doa_row_label_, current_network == NetworkType::ML307);
        } else {
            SetSettingsRowDisabled(settings_doa_row_label_);
        }
        ApplySettingsListLayout();
        return;
    }

    if (settings_about_visible_) {
        SafeSetText(settings_title_label_, Lang::Strings::SETTINGS_ABOUT_PAGE_TITLE);
        settings_list_scroll_y_ = 0;
        settings_row_enabled_[0] = true;
        settings_row_enabled_[1] = true;
        settings_row_enabled_[2] = true;
        settings_row_enabled_[3] = true;
        settings_row_enabled_[4] = true;
        settings_row_enabled_[5] = true;
        settings_row_enabled_[6] = true;

#if CONFIG_BOARD_TYPE_CYBER_VOCAT
        const std::string hw_version = "cyber-vocat v2.1";
#else
        const std::string hw_version = "esp-vocat v2.0";
#endif
        const char* fw_ver = Lang::Strings::SETTINGS_UNKNOWN;
        if (const esp_app_desc_t* app_desc = esp_app_get_description();
            app_desc != nullptr && app_desc->version[0] != '\0') {
            fw_ver = app_desc->version;
        }
        std::string module_revision = Lang::Strings::SETTINGS_NONE;
        std::string iccid = Lang::Strings::SETTINGS_NONE;
        if (auto* dual_board = dynamic_cast<DualNetworkBoard*>(&Board::GetInstance());
            dual_board != nullptr) {
            const std::string ml307_info_json = dual_board->GetMl307InfoJson();
            const std::string rev = ExtractJsonStringField(ml307_info_json, "revision");
            const std::string card = ExtractJsonStringField(ml307_info_json, "iccid");
            if (!rev.empty()) {
                module_revision = rev;
            }
            if (!card.empty()) {
                iccid = card;
            }
        }

        std::string fw_version_text = fw_ver;
        if (fw_version_text != Lang::Strings::SETTINGS_UNKNOWN) {
            if (!fw_version_text.empty() && fw_version_text[0] != 'v' && fw_version_text[0] != 'V') {
                fw_version_text.insert(0, "v");
            }
#if CONFIG_BOARD_TYPE_CYBER_VOCAT
            fw_version_text.insert(0, "cyber-vocat ");
#else
            fw_version_text.insert(0, "esp-vocat ");
#endif
        }

        const std::string hw_text = hw_version;
        const std::string fw_text = fw_version_text;
        const std::string module_text = module_revision;
        const std::string card_text = iccid;

        SafeSetText(settings_realtime_row_label_, Lang::Strings::SETTINGS_HW_VERSION);
        SafeSetText(settings_doa_row_label_, Lang::Strings::SETTINGS_FW_VERSION);
        SafeSetText(settings_wifi_row_label_, Lang::Strings::SETTINGS_CHIP);
        {
            SafeSetText(settings_mute_row_label_, Lang::Strings::SETTINGS_MAC);
        }
        SafeSetText(settings_power_save_row_label_, Lang::Strings::SETTINGS_4G_MODULE);
        SafeSetText(settings_brightness_row_label_, Lang::Strings::SETTINGS_ICCID);
        SafeSetText(settings_gyro_row_label_, Lang::Strings::SETTINGS_LICENSE);

        const std::string mac_text = SystemInfo::GetMacAddress();
        SafeSetText(settings_info_value_0_, hw_text.c_str());
        SafeSetText(settings_info_value_1_, fw_text.c_str());
        SafeSetText(settings_info_value_2_, "ESP32-S3");
        SafeSetText(settings_info_value_3_, mac_text.c_str());
        SafeSetText(settings_info_value_4_, module_text.c_str());
        SafeSetText(settings_info_value_5_, card_text.c_str());
        SafeSetText(settings_info_value_6_, Lang::Strings::SETTINGS_AUTH_VALUE);

        ApplySettingsListLayout();
        return;
    }

    if (settings_brightness_visible_) {
        SafeSetText(settings_title_label_, Lang::Strings::SETTINGS_BRIGHTNESS_PAGE_TITLE);
        settings_list_scroll_y_ = 0;
        settings_row_enabled_[0] = true;
        settings_row_enabled_[2] = true;
        settings_row_enabled_[3] = true;
        SafeSetText(settings_realtime_row_label_, Lang::Strings::SETTINGS_BRIGHTNESS_SLIDER);

        int cur_brightness = 75;
        if (auto* backlight = Board::GetInstance().GetBacklight(); backlight != nullptr) {
            cur_brightness = std::max(1, (int)backlight->brightness());
        }
        char bri_buf[32];
        std::snprintf(bri_buf, sizeof(bri_buf), Lang::Strings::SETTINGS_CURRENT_BRIGHTNESS_FMT, cur_brightness);
        SafeSetText(settings_wifi_row_label_, bri_buf);
        SafeSetText(settings_mute_row_label_, " ");
        SafeSetText(settings_power_save_row_label_, " ");
        UpdateSliderVisual(settings_volume_indicator_, settings_volume_knob_, width_, cur_brightness,
                           kVolSliderRow, settings_list_scroll_y_, settings_row_enabled_);
        gfx_obj_set_visible(settings_volume_track_, true);
        gfx_obj_set_visible(settings_volume_indicator_, true);
        gfx_obj_set_visible(settings_volume_knob_, true);

        SetSettingsRowActive(settings_realtime_row_label_, false);
        SetSettingsRowActive(settings_wifi_row_label_, false);
        SetSettingsRowActive(settings_mute_row_label_, false);
        SetSettingsRowActive(settings_power_save_row_label_, false);
        SetSettingsRowActive(settings_brightness_row_label_, false);
        SetSettingsRowActive(settings_about_row_label_, false);
        ApplySettingsListLayout();
        return;
    }

    if (settings_volume_visible_) {
        SafeSetText(settings_title_label_, Lang::Strings::SETTINGS_VOLUME_PAGE_TITLE);
        settings_list_scroll_y_ = 0;
        settings_row_enabled_[0] = true;
        settings_row_enabled_[2] = true;
        settings_row_enabled_[3] = true;
        SafeSetText(settings_realtime_row_label_, Lang::Strings::SETTINGS_VOLUME_SLIDER);

        int cur_volume = 0;
        auto* codec = Board::GetInstance().GetAudioCodec();
        if (codec != nullptr) {
            cur_volume = codec->output_volume();
        }
        char vol_buf[32];
        std::snprintf(vol_buf, sizeof(vol_buf), Lang::Strings::SETTINGS_CURRENT_VOLUME_FMT, cur_volume);
        SafeSetText(settings_wifi_row_label_, vol_buf);
        SafeSetText(settings_mute_row_label_, " ");
        SafeSetText(settings_power_save_row_label_,
                    cur_volume > 0 ? Lang::Strings::SETTINGS_MUTE : Lang::Strings::SETTINGS_UNMUTE);
        UpdateSliderVisual(settings_volume_indicator_, settings_volume_knob_, width_, cur_volume,
                           kVolSliderRow, settings_list_scroll_y_, settings_row_enabled_);
        gfx_obj_set_visible(settings_volume_track_, true);
        gfx_obj_set_visible(settings_volume_indicator_, true);
        gfx_obj_set_visible(settings_volume_knob_, true);

        SetSettingsRowActive(settings_realtime_row_label_, false);
        SetSettingsRowActive(settings_wifi_row_label_, false);
        SetSettingsRowActive(settings_mute_row_label_, false);
        SetSettingsRowActive(settings_power_save_row_label_, false);
        SetSettingsRowActive(settings_brightness_row_label_, false);
        SetSettingsRowActive(settings_about_row_label_, false);
        ApplySettingsListLayout();
        return;
    }

    SafeSetText(settings_title_label_, Lang::Strings::SETTINGS_TITLE);
    for (int i = 0; i <= 8; ++i) {
        settings_row_enabled_[i] = true;
    }
    settings_row_enabled_[kSettingsAboutRow] = true;
    SafeSetText(settings_wifi_row_label_, Lang::Strings::SETTINGS_NETWORK);
    SetSettingsRowActive(settings_wifi_row_label_, false);


    const bool realtime_on = EspVocatRealtimeChatEnabled();
    SafeSetText(settings_realtime_row_label_,
                realtime_on ? Lang::Strings::SETTINGS_REALTIME_ON
                            : Lang::Strings::SETTINGS_REALTIME_OFF);
    SetSettingsRowActive(settings_realtime_row_label_, realtime_on);

    const bool doa_on = EspVocatDoaEnabled();
    SafeSetText(settings_doa_row_label_,
                doa_on ? Lang::Strings::SETTINGS_DOA_ON : Lang::Strings::SETTINGS_DOA_OFF);
    SetSettingsRowActive(settings_doa_row_label_, doa_on);

    int cur_volume = 0;
    auto* codec = Board::GetInstance().GetAudioCodec();
    if (codec != nullptr) {
        cur_volume = codec->output_volume();
    }
    char volume_buf[32];
    std::snprintf(volume_buf, sizeof(volume_buf), Lang::Strings::SETTINGS_VOLUME_FMT, cur_volume);
    gfx_label_set_text(settings_mute_row_label_, volume_buf);
    SetSettingsRowActive(settings_mute_row_label_, false);

    bool sleep_mode = true;
    {
        Settings s("wifi", false);
        sleep_mode = s.GetBool("sleep_mode", true);
    }
    SafeSetText(settings_power_save_row_label_,
                sleep_mode ? Lang::Strings::SETTINGS_POWER_ON : Lang::Strings::SETTINGS_POWER_OFF);
    SetSettingsRowActive(settings_power_save_row_label_, sleep_mode);

    uint8_t brightness = 75;
    if (auto* backlight = Board::GetInstance().GetBacklight(); backlight != nullptr) {
        brightness = backlight->brightness();
    }
    {
        char buf[64];
        std::snprintf(buf, sizeof(buf), Lang::Strings::SETTINGS_BRIGHTNESS_FMT,
                      static_cast<unsigned>(std::max<uint8_t>(1, brightness)));
        gfx_label_set_text(settings_brightness_row_label_, buf);
    }

    {
        const bool gyro_on = EspVocatGyroEnabled();
        SafeSetText(settings_gyro_row_label_,
                    gyro_on ? Lang::Strings::SETTINGS_GYRO_ON : Lang::Strings::SETTINGS_GYRO_OFF);
        SetSettingsRowActive(settings_gyro_row_label_, gyro_on);
    }
    {
        const bool head_touch_on = EspVocatHeadTouchEnabled();
        SafeSetText(settings_head_touch_row_label_,
                    head_touch_on ? Lang::Strings::SETTINGS_HEAD_ON : Lang::Strings::SETTINGS_HEAD_OFF);
        SetSettingsRowActive(settings_head_touch_row_label_, head_touch_on);
    }
    {
        char lang_buf[64];
        FormatLanguageRow(lang_buf, sizeof(lang_buf));
        SafeSetText(settings_language_row_label_, lang_buf);
        SetSettingsRowActive(settings_language_row_label_, false);
    }


    SafeSetText(settings_about_row_label_, "");
    SetSettingsRowActive(settings_about_row_label_, false);
    ApplySettingsListLayout();
}

void EmoteDisplay::ShowSettingsPage(bool show)
{
    if (show) {
        if (music_page_visible_) {
            ShowMusicPage(false);
        }
        if (clock_page_visible_) {
            ShowClockPage(false);
        }
        if (picture_page_visible_) {
            ShowPicturePage(false);
        }
    }

    if (!emote_handle_) return;
    if (emote_lock(emote_handle_) != ESP_OK) return;

    BuildSettingsUi();
    if (!settings_title_label_) {
        emote_unlock(emote_handle_);
        return;
    }

    settings_page_visible_ = show;
    if (show) {
        home_chat_visible_ = false;
        settings_about_visible_ = false;
        settings_wifi_visible_ = false;
        settings_wifi_detail_visible_ = false;
        settings_volume_visible_ = false;
        settings_brightness_visible_ = false;
        settings_language_visible_ = false;
        settings_bluetooth_visible_ = false;
        settings_bluetooth_speaker_visible_ = false;
        settings_bluetooth_source_visible_ = false;
        settings_bluetooth_source_results_visible_ = false;
        settings_bluetooth_source_saved_visible_ = false;
        settings_bluetooth_source_scanning_ = false;
        settings_bluetooth_source_connect_refresh_ = false;
        settings_bluetooth_scan_start_us_ = 0;
        if (settings_bluetooth_scan_timer_) {
            esp_timer_stop(settings_bluetooth_scan_timer_);
        }
        settings_list_scroll_y_ = 0;
        settings_touch_start_x_ = -1;
        settings_touch_start_y_ = -1;
        settings_touch_dragging_ = false;
        settings_touch_suppress_click_ = false;
        settings_scroll_hold_anchor_y_ = -1;
        settings_scroll_last_y_ = -1;
        settings_scroll_last_time_us_ = 0;
        StopSettingsScrollInertia();
        ClearDefaultEmoteUiTransientText();
        SetDefaultEmoteUiVisible(false);
        HideRingMenu();
        RefreshSettingsUi();

        gfx_obj_set_visible(settings_page_bg_, true);
        gfx_obj_set_visible(settings_title_label_, true);
        gfx_obj_set_visible(settings_back_label_, true);
        if (settings_hint_label_) gfx_obj_set_visible(settings_hint_label_, false);
    } else {
        settings_about_visible_ = false;
        settings_wifi_visible_ = false;
        settings_wifi_detail_visible_ = false;
        settings_volume_visible_ = false;
        settings_brightness_visible_ = false;
        settings_language_visible_ = false;
        settings_bluetooth_visible_ = false;
        settings_bluetooth_speaker_visible_ = false;
        settings_bluetooth_source_visible_ = false;
        settings_bluetooth_source_results_visible_ = false;
        settings_bluetooth_source_saved_visible_ = false;
        settings_bluetooth_source_scanning_ = false;
        settings_bluetooth_source_connect_refresh_ = false;
        settings_bluetooth_scan_start_us_ = 0;
        if (settings_bluetooth_scan_timer_) {
            esp_timer_stop(settings_bluetooth_scan_timer_);
        }
        settings_touch_start_x_ = -1;
        settings_touch_start_y_ = -1;
        settings_touch_dragging_ = false;
        settings_touch_suppress_click_ = false;
        settings_scroll_hold_anchor_y_ = -1;
        settings_scroll_last_y_ = -1;
        settings_scroll_last_time_us_ = 0;
        StopSettingsScrollInertia();
        gfx_obj_set_visible(settings_page_bg_, false);
        gfx_obj_set_visible(settings_title_label_, false);
        gfx_obj_set_visible(settings_back_label_, false);
        gfx_obj_set_visible(settings_realtime_row_label_, false);
        gfx_obj_set_visible(settings_doa_row_label_, false);
        gfx_obj_set_visible(settings_wifi_row_label_, false);
        gfx_obj_set_visible(settings_mute_row_label_, false);
        gfx_obj_set_visible(settings_power_save_row_label_, false);
        gfx_obj_set_visible(settings_brightness_row_label_, false);
        gfx_obj_set_visible(settings_gyro_row_label_, false);
        gfx_obj_set_visible(settings_head_touch_row_label_, false);
        gfx_obj_set_visible(settings_language_row_label_, false);
        gfx_obj_set_visible(settings_bluetooth_row_label_, false);
        gfx_obj_set_visible(settings_shutdown_row_label_, false);
        gfx_obj_set_visible(settings_about_row_label_, false);
        if (settings_battery_label_) {
            gfx_obj_set_visible(settings_battery_label_, false);
        }
        gfx_obj_set_visible(settings_volume_track_, false);
        gfx_obj_set_visible(settings_volume_indicator_, false);
        gfx_obj_set_visible(settings_volume_knob_, false);
        if (settings_hint_label_) gfx_obj_set_visible(settings_hint_label_, false);

        SetDefaultEmoteUiVisible(true);
        ClearDefaultEmoteUiTransientText();
    }

    emote_notify_all_refresh(emote_handle_);
    emote_unlock(emote_handle_);
}

void EmoteDisplay::RefreshSettingsPageUi()
{
    if (!settings_page_visible_) {
        return;
    }
    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }
    RefreshSettingsUi();
    emote_notify_all_refresh(emote_handle_);
    emote_unlock(emote_handle_);
}

void EmoteDisplay::HandleSettingsTouchPress(int x, int y)
{
    if (!settings_page_visible_) return;
    StopSettingsScrollInertia();
    settings_touch_start_x_ = x;
    settings_touch_start_y_ = y;
    settings_touch_dragging_ = false;
    settings_touch_suppress_click_ = false;
    settings_scroll_hold_anchor_y_ = y;
    settings_scroll_last_y_ = y;
    settings_scroll_last_time_us_ = esp_timer_get_time();
    settings_scroll_velocity_px_s_ = 0.0f;
}

void EmoteDisplay::ResetSettingsTouchGesture()
{
    settings_touch_start_x_ = -1;
    settings_touch_start_y_ = -1;
    settings_touch_dragging_ = false;
    settings_touch_suppress_click_ = false;
    settings_scroll_hold_anchor_y_ = -1;
    settings_scroll_last_y_ = -1;
    settings_scroll_last_time_us_ = 0;
}

bool EmoteDisplay::HandleSettingsTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey)
{
    if (!settings_page_visible_ || !emote_handle_) return false;

    const int tx = (ex >= 0) ? ex : sx;
    const int ty = (ey >= 0) ? ey : sy;
    if (tx < 0 || ty < 0) return false;

    // 判定是否为「显著垂直滑动」:用户在设置页上下滑动时,释放点可能落在
    // 某行/标题上,如果当作点击就会误入子页面或误退出。阈值与 clock 页一致。
    const int adx = sdx >= 0 ? sdx : -sdx;
    const int ady = sdy >= 0 ? sdy : -sdy;
    constexpr int kTapSlopPx = 18;
    constexpr int kVerticalDragPx = 22;
    const bool had_drag = settings_touch_dragging_ || settings_touch_suppress_click_;
    const bool tap_candidate = !had_drag && adx <= kTapSlopPx && ady <= kTapSlopPx;
    const bool vertical_swipe = (ady >= kVerticalDragPx) && (ady > adx);

    if (tap_candidate &&
        HitRect(tx, ty, width_ / 2, kSetBackHitY, kSetBackHitW, kSetBackHitH)) {
        if (settings_about_visible_ || settings_wifi_visible_ || settings_wifi_detail_visible_
            || settings_volume_visible_ || settings_brightness_visible_ || settings_language_visible_
            || settings_bluetooth_visible_ || settings_bluetooth_speaker_visible_
            || settings_bluetooth_source_visible_ || settings_bluetooth_source_results_visible_
            || settings_bluetooth_source_saved_visible_) {
            if (emote_lock(emote_handle_) != ESP_OK) return false;
            if (settings_wifi_detail_visible_) {
                settings_wifi_detail_visible_ = false;
                settings_wifi_visible_ = true;
            } else if (settings_bluetooth_source_saved_visible_) {
                settings_bluetooth_source_saved_visible_ = false;
                settings_bluetooth_source_visible_ = true;
            } else if (settings_bluetooth_source_results_visible_) {
                settings_bluetooth_source_results_visible_ = false;
                settings_bluetooth_source_scanning_ = false;
                settings_bluetooth_source_connect_refresh_ = false;
                settings_bluetooth_scan_start_us_ = 0;
                if (settings_bluetooth_scan_timer_) {
                    esp_timer_stop(settings_bluetooth_scan_timer_);
                }
                settings_bluetooth_source_visible_ = true;
            } else if (settings_bluetooth_speaker_visible_ || settings_bluetooth_source_visible_) {
                settings_bluetooth_speaker_visible_ = false;
                settings_bluetooth_source_visible_ = false;
                settings_bluetooth_source_results_visible_ = false;
                settings_bluetooth_source_saved_visible_ = false;
                settings_bluetooth_source_scanning_ = false;
                settings_bluetooth_source_connect_refresh_ = false;
                settings_bluetooth_scan_start_us_ = 0;
                if (settings_bluetooth_scan_timer_) {
                    esp_timer_stop(settings_bluetooth_scan_timer_);
                }
                settings_bluetooth_visible_ = true;
            } else {
                settings_about_visible_ = false;
                settings_wifi_visible_ = false;
                settings_volume_visible_ = false;
                settings_brightness_visible_ = false;
                settings_language_visible_ = false;
                settings_bluetooth_visible_ = false;
                settings_bluetooth_speaker_visible_ = false;
                settings_bluetooth_source_visible_ = false;
                settings_bluetooth_source_results_visible_ = false;
                settings_bluetooth_source_saved_visible_ = false;
                settings_bluetooth_source_scanning_ = false;
                settings_bluetooth_source_connect_refresh_ = false;
                settings_bluetooth_scan_start_us_ = 0;
                if (settings_bluetooth_scan_timer_) {
                    esp_timer_stop(settings_bluetooth_scan_timer_);
                }
            }
            RefreshSettingsUi();
            emote_notify_all_refresh(emote_handle_);
            emote_unlock(emote_handle_);
            ResetSettingsTouchGesture();
            return true;
        }
        ResetSettingsTouchGesture();
        ReturnToMainMenu();
        return true;
    }

    if (emote_lock(emote_handle_) != ESP_OK) return false;

    // 若是垂直滑动,只滚动列表(若 HOLD 期间已增量滚动则不再叠加),
    // 不触发任何行的点击,以免误入子页面。
    const float release_velocity = settings_scroll_velocity_px_s_;
    const bool release_should_scroll = had_drag || vertical_swipe || !tap_candidate;
    ResetSettingsTouchGesture();

    if (release_should_scroll) {
        const bool scrollable_list = IsSettingsScrollableList();
        if (scrollable_list && ady > adx) {
            if (!had_drag) {
                ApplySettingsScrollDeltaUnderLock(sdy);
                StartSettingsScrollInertia(static_cast<float>(sdy) * 9.0f);
            } else {
                StartSettingsScrollInertia(release_velocity);
            }
        }
        emote_unlock(emote_handle_);
        return true;
    }

    const int row_cx = width_ / 2;
    const bool main_list_clip = !settings_about_visible_ && !settings_wifi_visible_
        && !settings_wifi_detail_visible_ && !settings_volume_visible_
        && !settings_brightness_visible_ && !settings_language_visible_
        && !settings_bluetooth_visible_ && !settings_bluetooth_speaker_visible_
        && !settings_bluetooth_source_visible_ && !settings_bluetooth_source_results_visible_
        && !settings_bluetooth_source_saved_visible_;
    const bool scrollable_subpage =
        settings_about_visible_ || settings_wifi_visible_ || settings_wifi_detail_visible_
        || settings_language_visible_ || settings_bluetooth_source_visible_
        || settings_bluetooth_source_results_visible_ || settings_bluetooth_source_saved_visible_;
    for (int i = 0; i < kSetRowCount; ++i) {
        if (!settings_row_enabled_[i]) {
            continue;
        }
        const int top_y = SettingsRowTopY(i, settings_list_scroll_y_, settings_row_enabled_);
        if (top_y < 0) {
            continue;
        }
        if (main_list_clip && top_y < kSetRowClipMinTopY) {
            continue;
        }
        if (scrollable_subpage) {
            const int row_bottom = top_y + kSetRowH;
            if (row_bottom <= kSetRowClipMinTopY || top_y >= height_ - 12) {
                continue;
            }
        }
        const int row_cy = top_y + kSetRowH / 2;
        if (!HitRect(tx, ty, row_cx, row_cy, kSetRowW, kSetRowH)) continue;

        if (settings_about_visible_) {
            emote_unlock(emote_handle_);
            return true;
        }

        if (settings_volume_visible_) {
            auto* codec = Board::GetInstance().GetAudioCodec();
            if (i == kVolSliderRow && codec != nullptr) {
                codec->SetOutputVolume(SliderValueFromTouchX(tx, row_cx, kVolSliderW, 0, 100));
            } else if (i == 3 && codec != nullptr) {
                int volume = codec->output_volume();
                codec->SetOutputVolume(volume > 0 ? 0 : 60);
            }
            RefreshSettingsUi();
            emote_unlock(emote_handle_);
            return true;
        }

        if (settings_brightness_visible_) {
            auto* backlight = Board::GetInstance().GetBacklight();
            if (i == kVolSliderRow && backlight != nullptr) {
                backlight->SetBrightness(static_cast<uint8_t>(SliderValueFromTouchX(tx, row_cx, kVolSliderW, 1, 100)), true);
            }
            RefreshSettingsUi();
            emote_unlock(emote_handle_);
            return true;
        }

        if (settings_language_visible_) {
            static const char* kLocaleCodes[] = {"zh-CN", "en-US", "ru-RU"};
            if (i >= 0 && i < 3) {
                const char* selected = kLocaleCodes[i];
                emote_unlock(emote_handle_);
                if (std::strcmp(Lang::GetCode(), selected) != 0) {
                    Lang::SetLocaleAndRestart(selected);
                }
                return true;
            }
            emote_unlock(emote_handle_);
            return true;
        }


        if (settings_wifi_detail_visible_) {
            auto* dual_board = dynamic_cast<DualNetworkBoard*>(&Board::GetInstance());
            if (i == 0 && dual_board != nullptr) {
                const std::string saved_ssid = GetSavedWifiSsid();
                const bool can_switch_to_wifi = !saved_ssid.empty() || dual_board->GetNetworkType() == NetworkType::WIFI;
                emote_unlock(emote_handle_);
                if (can_switch_to_wifi) {
                    dual_board->SetNetworkType(NetworkType::WIFI);
                } else {
                    Board::GetInstance().GetDisplay()->ShowNotification(
                        Lang::Strings::SETTINGS_NO_WIFI_SAVED_NOTIFY);
                }
                return true;
            }
            if (i == 1 && dual_board != nullptr) {
                emote_unlock(emote_handle_);
                dual_board->EnterWifiConfigMode();
                return true;
            }
            emote_unlock(emote_handle_);
            return true;
        }

        if (settings_wifi_visible_) {
            auto* dual_board = dynamic_cast<DualNetworkBoard*>(&Board::GetInstance());
            if (dual_board != nullptr) {
                if (i == 0) {
                    settings_wifi_visible_ = false;
                    settings_wifi_detail_visible_ = true;
                    RefreshSettingsUi();
                    emote_notify_all_refresh(emote_handle_);
                    emote_unlock(emote_handle_);
                    return true;
                }
                if (i == 1) {
                    const bool ml307_available = dual_board->IsMl307Available();
                    emote_unlock(emote_handle_);
                    if (ml307_available) {
                        dual_board->SetNetworkType(NetworkType::ML307);
                    } else {
                        Board::GetInstance().GetDisplay()->ShowNotification(
                            Lang::Strings::SETTINGS_NO_4G_NOTIFY);
                    }
                    return true;
                }
            }
            emote_unlock(emote_handle_);
            return true;
        }

        if (i == 0) {
            Application::GetInstance().SetVocatRealtimeChatEnabled(!EspVocatRealtimeChatEnabled());
        } else if (i == 1) {
            Application::GetInstance().SetVocatDoaEnabled(!EspVocatDoaEnabled());
        } else if (i == 2) {
            settings_wifi_visible_ = true;
        } else if (i == 3) {
            settings_volume_visible_ = true;
        } else if (i == 4) {
            bool sleep_mode = true;
            {
                Settings s("wifi", false);
                sleep_mode = s.GetBool("sleep_mode", true);
            }
            {
                Settings s("wifi", true);
                s.SetBool("sleep_mode", !sleep_mode);
            }
        } else if (i == 5) {
            settings_brightness_visible_ = true;
        } else if (i == 6) {
            EspVocatSetGyroEnabled(!EspVocatGyroEnabled());
        } else if (i == 7) {
            EspVocatSetHeadTouchEnabled(!EspVocatHeadTouchEnabled());
        } else if (i == 8) {
            settings_language_visible_ = true;
        } else if (i == kSettingsAboutRow) {
            settings_about_visible_ = true;
        }

        RefreshSettingsUi();
        emote_unlock(emote_handle_);
        return true;
    }

    emote_unlock(emote_handle_);
    return true;
}

bool EmoteDisplay::HandleSettingsTouchHold(int x, int y)
{
    if (!settings_page_visible_ || !emote_handle_) return false;
    if (x < 0 || y < 0) return false;
    StopSettingsScrollInertia();

    if (emote_lock(emote_handle_) != ESP_OK) return false;

    if (settings_volume_visible_ || settings_brightness_visible_) {
        const int row_cx = width_ / 2;
        const int volume_top_y = SettingsRowTopY(kVolSliderRow, 0, settings_row_enabled_);
        if (volume_top_y < 0) {
            emote_unlock(emote_handle_);
            return false;
        }
        const int volume_row_cy = volume_top_y + kSetRowH / 2;
        const bool hit_slider_row = HitRect(x, y, row_cx, volume_row_cy, kSetRowW, kSetRowH);
        if (!hit_slider_row) {
            emote_unlock(emote_handle_);
            return false;
        }

        if (settings_volume_visible_) {
            auto* codec = Board::GetInstance().GetAudioCodec();
            if (codec != nullptr) {
                codec->SetOutputVolume(SliderValueFromTouchX(x, row_cx, kVolSliderW, 0, 100));
            }
        } else if (settings_brightness_visible_) {
            auto* backlight = Board::GetInstance().GetBacklight();
            if (backlight != nullptr) {
                backlight->SetBrightness(static_cast<uint8_t>(SliderValueFromTouchX(x, row_cx, kVolSliderW, 1, 100)), true);
            }
        }
        RefreshSettingsUi();
        emote_notify_all_refresh(emote_handle_);
        emote_unlock(emote_handle_);
        return true;
    }

    if (settings_wifi_visible_ || settings_wifi_detail_visible_ || settings_language_visible_
        || settings_bluetooth_visible_ || settings_bluetooth_speaker_visible_
        || settings_bluetooth_source_visible_ || settings_bluetooth_source_saved_visible_
        ) {
        emote_unlock(emote_handle_);
        return false;
    }

    if (settings_touch_start_x_ < 0 || settings_touch_start_y_ < 0) {
        settings_touch_start_x_ = x;
        settings_touch_start_y_ = y;
    }

    if (settings_scroll_hold_anchor_y_ < 0) {
        settings_scroll_hold_anchor_y_ = y;
        settings_scroll_last_y_ = y;
        settings_scroll_last_time_us_ = esp_timer_get_time();
        settings_scroll_velocity_px_s_ = 0.0f;
        emote_unlock(emote_handle_);
        return true;
    }

    constexpr int kDragStartPx = 10;
    const int total_dx = x - settings_touch_start_x_;
    const int total_dy = y - settings_touch_start_y_;
    const int total_adx = total_dx >= 0 ? total_dx : -total_dx;
    const int total_ady = total_dy >= 0 ? total_dy : -total_dy;
    if (!settings_touch_dragging_) {
        if (total_ady < kDragStartPx || total_ady <= total_adx) {
            emote_unlock(emote_handle_);
            return true;
        }
        settings_touch_dragging_ = true;
        settings_touch_suppress_click_ = true;
    }

    const int dy = y - settings_scroll_hold_anchor_y_;
    settings_scroll_hold_anchor_y_ = y;
    const int64_t now_us = esp_timer_get_time();
    if (settings_scroll_last_time_us_ > 0 && now_us > settings_scroll_last_time_us_) {
        const float dt_s = static_cast<float>(now_us - settings_scroll_last_time_us_) / 1000000.0f;
        if (dt_s > 0.0f && dt_s < 0.2f) {
            const float instant_velocity = static_cast<float>(y - settings_scroll_last_y_) / dt_s;
            settings_scroll_velocity_px_s_ =
                settings_scroll_velocity_px_s_ * 0.55f + instant_velocity * 0.45f;
        }
    }
    settings_scroll_last_y_ = y;
    settings_scroll_last_time_us_ = now_us;
    ApplySettingsScrollDeltaUnderLock(dy);
    emote_unlock(emote_handle_);
    return true;
}

} // namespace emote
