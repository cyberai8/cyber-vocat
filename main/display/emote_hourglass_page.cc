#include "emote_display.h"

#include <algorithm>
#include <cstdio>

#include <esp_log.h>
#include <esp_timer.h>

#include <lvgl.h>

#include "alarm_pcm_player.h"
#include "application.h"
#include "assets/lang_config.h"

LV_FONT_DECLARE(font_puhui_basic_30_4);

namespace emote {

namespace {
constexpr const char* TAG = "EmoteHourglassPage";
constexpr uint32_t kHgBg = 0x020712;
constexpr uint32_t kHgPanel = 0x07172A;
constexpr uint32_t kHgButton = 0x16243A;
constexpr uint32_t kHgAccent = 0x27DFF2;
constexpr uint32_t kHgText = 0xFFFFFF;
constexpr uint32_t kHgDim = 0x8CA4B8;
constexpr int kHgCenterX = 180;
constexpr int kHgCenterY = 180;
constexpr int kHgPickerCenterY = kHgCenterY + 8;
constexpr int kHgPickerRowStep = 36;
constexpr int kHgPickerMinuteSwipePxPerStep = 6;
/** 设置页标题「倒计时设置」纵向位置(CENTER 偏移,负值=靠上)。 */
constexpr int kHgSetupTitleOffsetY = -100;
/** 页顶拉出圆环菜单的热区:按实机日志中用户点击范围标定(约 x 109–253, y 18–81),外扩 12px。 */
constexpr int kHgTopMenuHitXMin = 97;
constexpr int kHgTopMenuHitXMax = 265;
constexpr int kHgTopMenuHitYMin = 6;
constexpr int kHgTopMenuHitYMax = 93;

bool IsInHourglassTopMenuBand(int x, int y)
{
    return x >= kHgTopMenuHitXMin && x <= kHgTopMenuHitXMax &&
           y >= kHgTopMenuHitYMin && y <= kHgTopMenuHitYMax;
}

bool HitRect(int x, int y, int cx, int cy, int w, int h)
{
    return x >= cx - w / 2 && x <= cx + w / 2 && y >= cy - h / 2 && y <= cy + h / 2;
}

void FormatHms(char* out, size_t out_len, int total_seconds)
{
    total_seconds = std::max(0, total_seconds);
    const int h = total_seconds / 3600;
    const int m = (total_seconds / 60) % 60;
    const int s = total_seconds % 60;
    std::snprintf(out, out_len, "%02d:%02d:%02d", h, m, s);
}

void FormatPickerHms(char* out, size_t out_len, int h, int m, int s)
{
    std::snprintf(out, out_len, "%02d   %02d   %02d", h, m, s);
}

void FormatPickerHmsMain(char* out, size_t out_len, int h, int m, int s)
{
    std::snprintf(out, out_len, "%02d : %02d : %02d", h, m, s);
}

void FormatTotalCn(char* out, size_t out_len, int total_seconds)
{
    total_seconds = std::max(0, total_seconds);
    const int h = total_seconds / 3600;
    const int m = (total_seconds / 60) % 60;
    const int s = total_seconds % 60;
    if (h > 0) {
        std::snprintf(out, out_len, Lang::Strings::HG_TOTAL_HMS_FMT, h, m, s);
    } else {
        std::snprintf(out, out_len, Lang::Strings::HG_TOTAL_MS_FMT, m, s);
    }
}

void StyleHourglassActionButton(gfx_obj_t* obj, int w, int h, int offset_x, int offset_y,
                                uint32_t bg_color, uint32_t text_color, const void* font,
                                const char* text)
{
    if (obj == nullptr) {
        return;
    }
    gfx_obj_align(obj, GFX_ALIGN_CENTER, offset_x, offset_y);
    gfx_obj_set_size(obj, w, h);
    gfx_label_set_long_mode(obj, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(obj, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_vertical_align(obj, 1);
    gfx_label_set_bg_enable(obj, true);
    gfx_label_set_bg_color(obj, GFX_COLOR_HEX(bg_color));
    gfx_label_set_color(obj, GFX_COLOR_HEX(text_color));
    const int radius = std::min(w, h) / 2;
    gfx_label_set_bg_radius(obj, static_cast<uint16_t>(radius));
    gfx_label_set_font(obj, const_cast<void*>(font));
    gfx_label_set_text(obj, text);
}
} // namespace

void EmoteDisplay::BuildHourglassUi()
{
    if (!emote_handle_ || hourglass_bg_ != nullptr) {
        return;
    }
    hourglass_bg_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_hg_bg");
    hourglass_title_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_hg_title");
    hourglass_top_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_hg_top");
    hourglass_main_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_hg_main");
    hourglass_bottom_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_hg_bottom");
    hourglass_sub_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_hg_sub");
    hourglass_ok_btn_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_hg_ok");
    hourglass_left_btn_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_hg_left");
    hourglass_right_btn_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_hg_right");
    for (int i = 0; i < 3; ++i) {
        char name[24];
        std::snprintf(name, sizeof(name), "xz_hg_top_%d", i);
        hourglass_picker_top_cols_[i] = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, name);
    }
    for (int i = 0; i < 3; ++i) {
        char name[24];
        std::snprintf(name, sizeof(name), "xz_hg_mid_%d", i);
        hourglass_picker_main_cols_[i] = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, name);
    }
    for (int i = 0; i < 2; ++i) {
        char name[24];
        std::snprintf(name, sizeof(name), "xz_hg_sep_%d", i);
        hourglass_picker_main_seps_[i] = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, name);
    }
    for (int i = 0; i < 3; ++i) {
        char name[24];
        std::snprintf(name, sizeof(name), "xz_hg_bot_%d", i);
        hourglass_picker_bottom_cols_[i] = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, name);
    }

    if (!hourglass_bg_ || !hourglass_title_ || !hourglass_top_ || !hourglass_main_ ||
        !hourglass_bottom_ || !hourglass_sub_ || !hourglass_ok_btn_ ||
        !hourglass_left_btn_ || !hourglass_right_btn_ ||
        !hourglass_picker_top_cols_[0] || !hourglass_picker_top_cols_[1] ||
        !hourglass_picker_top_cols_[2] ||
        !hourglass_picker_main_cols_[0] || !hourglass_picker_main_cols_[1] ||
        !hourglass_picker_main_cols_[2] || !hourglass_picker_main_seps_[0] ||
        !hourglass_picker_main_seps_[1] ||
        !hourglass_picker_bottom_cols_[0] || !hourglass_picker_bottom_cols_[1] ||
        !hourglass_picker_bottom_cols_[2]) {
        ESP_LOGE(TAG, "BuildHourglassUi: create object failed");
        return;
    }
    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }
    const void* cjk_font = GetClockCjkFont();
    auto setup_label = [&](gfx_obj_t* obj, int w, int h, int y, uint32_t color, const void* font, const char* text) {
        gfx_obj_align(obj, GFX_ALIGN_CENTER, 0, y);
        gfx_obj_set_size(obj, w, h);
        gfx_label_set_long_mode(obj, GFX_LABEL_LONG_CLIP);
        gfx_label_set_text_align(obj, GFX_TEXT_ALIGN_CENTER);
        gfx_label_set_vertical_align(obj, 1);
        gfx_label_set_color(obj, GFX_COLOR_HEX(color));
        gfx_label_set_font(obj, const_cast<void*>(font));
        gfx_label_set_bg_enable(obj, false);
        gfx_label_set_text(obj, text);
        gfx_obj_set_visible(obj, false);
    };

    gfx_obj_align(hourglass_bg_, GFX_ALIGN_CENTER, 0, 0);
    gfx_obj_set_size(hourglass_bg_, width_, height_);
    gfx_label_set_bg_color(hourglass_bg_, GFX_COLOR_HEX(kHgBg));
    gfx_label_set_bg_enable(hourglass_bg_, true);
    gfx_label_set_color(hourglass_bg_, GFX_COLOR_HEX(kHgBg));
    gfx_label_set_text(hourglass_bg_, " ");
    gfx_obj_set_visible(hourglass_bg_, false);

    setup_label(hourglass_title_, 300, 42, kHgSetupTitleOffsetY, kHgText, cjk_font, Lang::Strings::HG_SETUP_TITLE);
    setup_label(hourglass_top_, 300, 42, -48, kHgDim, &font_puhui_basic_30_4, "");
    setup_label(hourglass_main_, 320, 76, 8, kHgText, &font_puhui_basic_30_4, "");
    setup_label(hourglass_bottom_, 300, 42, 72, kHgDim, &font_puhui_basic_30_4, "");
    //setup_label(hourglass_sub_, 300, 42, -70, kHgAccent, cjk_font, "");
    for (int i = 0; i < 3; ++i) {
        setup_label(hourglass_picker_top_cols_[i], 72, 42, -48, kHgDim, &font_puhui_basic_30_4, "");
    }
    for (int i = 0; i < 3; ++i) {
        setup_label(hourglass_picker_main_cols_[i], 66, 76, 8, kHgText, &font_puhui_basic_30_4, "");
    }
    for (int i = 0; i < 2; ++i) {
        setup_label(hourglass_picker_main_seps_[i], 28, 76, 8, kHgText, &font_puhui_basic_30_4, ":");
    }
    for (int i = 0; i < 3; ++i) {
        setup_label(hourglass_picker_bottom_cols_[i], 72, 42, 64, kHgDim, &font_puhui_basic_30_4, "");
    }

    StyleHourglassActionButton(hourglass_left_btn_, 108, 48, -62, 122, kHgButton, kHgText,
                               cjk_font, Lang::Strings::UI_EXIT);
    gfx_obj_set_visible(hourglass_left_btn_, false);
    StyleHourglassActionButton(hourglass_ok_btn_, 108, 48, 62, 122, kHgAccent, kHgBg, cjk_font, Lang::Strings::UI_START);
    gfx_obj_set_visible(hourglass_ok_btn_, false);

    StyleHourglassActionButton(hourglass_right_btn_, 100, 48, 62, 88, kHgAccent, kHgBg, cjk_font, Lang::Strings::UI_PAUSE);
    gfx_obj_set_visible(hourglass_right_btn_, false);

    emote_unlock(emote_handle_);
}

void EmoteDisplay::SetHourglassUiVisible(bool visible)
{
    if (hourglass_bg_) gfx_obj_set_visible(hourglass_bg_, visible);
    if (hourglass_title_) gfx_obj_set_visible(hourglass_title_, visible);
    if (hourglass_top_) gfx_obj_set_visible(hourglass_top_, visible);
    if (hourglass_main_) gfx_obj_set_visible(hourglass_main_, visible);
    if (hourglass_bottom_) gfx_obj_set_visible(hourglass_bottom_, visible);
    if (hourglass_sub_) gfx_obj_set_visible(hourglass_sub_, visible);
    for (auto* obj : hourglass_picker_top_cols_) {
        if (obj) gfx_obj_set_visible(obj, false);
    }
    for (auto* obj : hourglass_picker_main_cols_) {
        if (obj) gfx_obj_set_visible(obj, false);
    }
    for (auto* obj : hourglass_picker_main_seps_) {
        if (obj) gfx_obj_set_visible(obj, false);
    }
    for (auto* obj : hourglass_picker_bottom_cols_) {
        if (obj) gfx_obj_set_visible(obj, false);
    }
    if (hourglass_ok_btn_) gfx_obj_set_visible(hourglass_ok_btn_, visible && !hourglass_running_ && !hourglass_finished_);
    if (hourglass_left_btn_) gfx_obj_set_visible(hourglass_left_btn_, visible);
    if (hourglass_right_btn_) gfx_obj_set_visible(hourglass_right_btn_, visible && (hourglass_running_ || hourglass_finished_));
}

void EmoteDisplay::DismissHourglassPageLayerInternal()
{
    SetHourglassUiVisible(false);
    auto clear_label = [](gfx_obj_t* obj) {
        if (obj != nullptr) {
            gfx_label_set_text(obj, "");
        }
    };
    clear_label(hourglass_title_);
    clear_label(hourglass_sub_);
    clear_label(hourglass_top_);
    clear_label(hourglass_main_);
    clear_label(hourglass_bottom_);
    for (auto* obj : hourglass_picker_top_cols_) {
        clear_label(obj);
    }
    for (auto* obj : hourglass_picker_main_cols_) {
        clear_label(obj);
    }
    for (auto* obj : hourglass_picker_main_seps_) {
        clear_label(obj);
    }
    for (auto* obj : hourglass_picker_bottom_cols_) {
        clear_label(obj);
    }
    clear_label(hourglass_ok_btn_);
    clear_label(hourglass_left_btn_);
    clear_label(hourglass_right_btn_);
}

void EmoteDisplay::UpdateHourglassUi()
{
    if (!hourglass_page_visible_ || hourglass_main_ == nullptr) {
        return;
    }
    char buf[96];
    if (hourglass_finished_) {
        const void* cjk_font = GetClockCjkFont();
        char total[64];
        FormatTotalCn(total, sizeof(total), hourglass_last_total_seconds_);
        gfx_label_set_font(hourglass_sub_, const_cast<void*>(cjk_font));
        gfx_label_set_font(hourglass_top_, const_cast<void*>(cjk_font));
        gfx_label_set_font(hourglass_main_, const_cast<void*>(cjk_font));
        gfx_label_set_font(hourglass_left_btn_, const_cast<void*>(cjk_font));
        gfx_label_set_font(hourglass_right_btn_, const_cast<void*>(cjk_font));
        gfx_label_set_text(hourglass_sub_, total);
        gfx_label_set_text(hourglass_title_, "");
        gfx_label_set_text(hourglass_top_, Lang::Strings::HG_FINISHED);
        gfx_label_set_text(hourglass_main_, Lang::Strings::HG_FINISHED);
        gfx_label_set_text(hourglass_bottom_, " ");
        gfx_obj_align(hourglass_sub_, GFX_ALIGN_CENTER, 0, -92);
        gfx_obj_align(hourglass_top_, GFX_ALIGN_CENTER, 0, -34);
        gfx_obj_align(hourglass_main_, GFX_ALIGN_CENTER, 1, -33);
        StyleHourglassActionButton(hourglass_right_btn_, 220, 48, 0, 54, kHgAccent, kHgBg,
                                   cjk_font, Lang::Strings::UI_REPEAT);
        StyleHourglassActionButton(hourglass_left_btn_, 220, 48, 0, 114, 0xF4F7FB, 0x7B8490,
                                   cjk_font, Lang::Strings::UI_CLOSE);
        gfx_obj_set_visible(hourglass_sub_, true);
        gfx_obj_set_visible(hourglass_top_, true);
        gfx_obj_set_visible(hourglass_main_, true);
        gfx_obj_set_visible(hourglass_bottom_, false);
        for (auto* obj : hourglass_picker_top_cols_) {
            if (obj) gfx_obj_set_visible(obj, false);
        }
        for (auto* obj : hourglass_picker_main_cols_) {
            if (obj) gfx_obj_set_visible(obj, false);
        }
        for (auto* obj : hourglass_picker_main_seps_) {
            if (obj) gfx_obj_set_visible(obj, false);
        }
        for (auto* obj : hourglass_picker_bottom_cols_) {
            if (obj) gfx_obj_set_visible(obj, false);
        }
        gfx_obj_set_visible(hourglass_ok_btn_, false);
        gfx_obj_set_visible(hourglass_left_btn_, true);
        gfx_obj_set_visible(hourglass_right_btn_, true);
        return;
    }
    if (hourglass_running_) {
        const void* cjk_font = GetClockCjkFont();
        FormatHms(buf, sizeof(buf), hourglass_remaining_seconds_);
        gfx_label_set_font(hourglass_title_, const_cast<void*>(cjk_font));
        gfx_label_set_font(hourglass_sub_, const_cast<void*>(cjk_font));
        gfx_label_set_font(hourglass_main_, const_cast<void*>(static_cast<const void*>(&font_puhui_basic_30_4)));
        gfx_label_set_font(hourglass_left_btn_, const_cast<void*>(cjk_font));
        gfx_label_set_font(hourglass_right_btn_, const_cast<void*>(cjk_font));
        gfx_label_set_text(hourglass_sub_, "");
        gfx_label_set_text(hourglass_title_, hourglass_paused_ ? Lang::Strings::HG_PAUSED
                                                               : Lang::Strings::HG_TIMING);
        gfx_label_set_text(hourglass_main_, buf);
        gfx_obj_align(hourglass_title_, GFX_ALIGN_CENTER, 0, -73);
        gfx_obj_align(hourglass_main_, GFX_ALIGN_CENTER, 0, -12);
        StyleHourglassActionButton(hourglass_left_btn_, 100, 48, -62, 88, kHgButton, kHgText,
                                   cjk_font, Lang::Strings::UI_CANCEL);
        StyleHourglassActionButton(hourglass_right_btn_, 100, 48, 62, 88, kHgAccent, kHgBg,
                                   cjk_font, hourglass_paused_ ? Lang::Strings::UI_RESUME
                                                               : Lang::Strings::UI_PAUSE);
        gfx_obj_set_visible(hourglass_title_, true);
        gfx_obj_set_visible(hourglass_sub_, false);
        gfx_obj_set_visible(hourglass_main_, true);
        gfx_obj_set_visible(hourglass_top_, false);
        gfx_obj_set_visible(hourglass_bottom_, false);
        for (auto* obj : hourglass_picker_top_cols_) {
            if (obj) gfx_obj_set_visible(obj, false);
        }
        for (auto* obj : hourglass_picker_main_cols_) {
            if (obj) gfx_obj_set_visible(obj, false);
        }
        for (auto* obj : hourglass_picker_main_seps_) {
            if (obj) gfx_obj_set_visible(obj, false);
        }
        for (auto* obj : hourglass_picker_bottom_cols_) {
            if (obj) gfx_obj_set_visible(obj, false);
        }
        gfx_obj_set_visible(hourglass_ok_btn_, false);
        gfx_obj_set_visible(hourglass_left_btn_, true);
        gfx_obj_set_visible(hourglass_right_btn_, true);
        return;
    }

    const void* cjk_font = GetClockCjkFont();
    gfx_label_set_font(hourglass_title_, const_cast<void*>(cjk_font));
    gfx_label_set_font(hourglass_sub_, const_cast<void*>(cjk_font));
    gfx_label_set_font(hourglass_top_, const_cast<void*>(static_cast<const void*>(&font_puhui_basic_30_4)));
    gfx_label_set_font(hourglass_main_, const_cast<void*>(static_cast<const void*>(&font_puhui_basic_30_4)));
    gfx_label_set_font(hourglass_bottom_, const_cast<void*>(static_cast<const void*>(&font_puhui_basic_30_4)));
    gfx_label_set_font(hourglass_ok_btn_, const_cast<void*>(cjk_font));
    FormatPickerHmsMain(buf, sizeof(buf), hourglass_hours_, hourglass_minutes_, hourglass_seconds_);
    char top[64];
    char bottom[64];
    FormatPickerHms(top, sizeof(top),
                    (hourglass_hours_ + 23) % 24,
                    (hourglass_minutes_ + 59) % 60,
                    (hourglass_seconds_ + 59) % 60);
    FormatPickerHms(bottom, sizeof(bottom),
                    (hourglass_hours_ + 1) % 24,
                    (hourglass_minutes_ + 1) % 60,
                    (hourglass_seconds_ + 1) % 60);
    gfx_obj_align(hourglass_title_, GFX_ALIGN_CENTER, 0, kHgSetupTitleOffsetY);
    gfx_obj_align(hourglass_top_, GFX_ALIGN_CENTER, 0, -48);
    gfx_obj_align(hourglass_main_, GFX_ALIGN_CENTER, 0, 8);
    gfx_obj_align(hourglass_bottom_, GFX_ALIGN_CENTER, 0, 64);
    constexpr int col_x[3] = {-96, 0, 96};
    constexpr int sep_x[2] = {-48, 48};
    const int top_values[3] = {
        (hourglass_hours_ + 23) % 24,
        (hourglass_minutes_ + 59) % 60,
        (hourglass_seconds_ + 59) % 60,
    };
    const int values[3] = {hourglass_hours_, hourglass_minutes_, hourglass_seconds_};
    const int bottom_values[3] = {
        (hourglass_hours_ + 1) % 24,
        (hourglass_minutes_ + 1) % 60,
        (hourglass_seconds_ + 1) % 60,
    };
    for (int i = 0; i < 3; ++i) {
        char txt[8];
        std::snprintf(txt, sizeof(txt), "%02d", top_values[i]);
        gfx_obj_align(hourglass_picker_top_cols_[i], GFX_ALIGN_CENTER, col_x[i], -48);
        gfx_label_set_text(hourglass_picker_top_cols_[i], txt);
        gfx_label_set_color(hourglass_picker_top_cols_[i], GFX_COLOR_HEX(kHgDim));
        gfx_obj_set_visible(hourglass_picker_top_cols_[i], true);
    }
    for (int i = 0; i < 3; ++i) {
        char txt[8];
        std::snprintf(txt, sizeof(txt), "%02d", values[i]);
        gfx_obj_align(hourglass_picker_main_cols_[i], GFX_ALIGN_CENTER, col_x[i], 8);
        gfx_label_set_text(hourglass_picker_main_cols_[i], txt);
        gfx_label_set_color(hourglass_picker_main_cols_[i],
                            GFX_COLOR_HEX(i == hourglass_focus_col_ ? kHgAccent : kHgText));
        gfx_obj_set_visible(hourglass_picker_main_cols_[i], true);
    }
    for (int i = 0; i < 2; ++i) {
        gfx_obj_align(hourglass_picker_main_seps_[i], GFX_ALIGN_CENTER, sep_x[i], 8);
        gfx_label_set_text(hourglass_picker_main_seps_[i], ":");
        gfx_label_set_color(hourglass_picker_main_seps_[i], GFX_COLOR_HEX(kHgText));
        gfx_obj_set_visible(hourglass_picker_main_seps_[i], true);
    }
    for (int i = 0; i < 3; ++i) {
        char txt[8];
        std::snprintf(txt, sizeof(txt), "%02d", bottom_values[i]);
        gfx_obj_align(hourglass_picker_bottom_cols_[i], GFX_ALIGN_CENTER, col_x[i], 64);
        gfx_label_set_text(hourglass_picker_bottom_cols_[i], txt);
        gfx_label_set_color(hourglass_picker_bottom_cols_[i], GFX_COLOR_HEX(kHgDim));
        gfx_obj_set_visible(hourglass_picker_bottom_cols_[i], true);
    }
    StyleHourglassActionButton(hourglass_left_btn_, 108, 48, -62, 122, kHgButton, kHgText,
                               cjk_font, Lang::Strings::UI_EXIT);
    StyleHourglassActionButton(hourglass_ok_btn_, 108, 48, 62, 122, kHgAccent, kHgBg, cjk_font, Lang::Strings::UI_START);

    gfx_label_set_text(hourglass_title_, Lang::Strings::HG_SETUP_TITLE);
    gfx_label_set_text(hourglass_sub_, "");
    gfx_label_set_text(hourglass_top_, top);
    gfx_label_set_text(hourglass_main_, buf);
    gfx_label_set_text(hourglass_bottom_, bottom);
    gfx_obj_set_visible(hourglass_sub_, false);
    gfx_obj_set_visible(hourglass_top_, false);
    gfx_obj_set_visible(hourglass_main_, false);
    gfx_obj_set_visible(hourglass_bottom_, false);
    gfx_obj_set_visible(hourglass_ok_btn_, true);
    gfx_obj_set_visible(hourglass_left_btn_, true);
    gfx_obj_set_visible(hourglass_right_btn_, false);
}

void EmoteDisplay::LeaveHourglassForOtherRingModule()
{
    hourglass_ui_hidden_for_ring_ = false;
    if (!hourglass_page_visible_) {
        return;
    }
    ShowHourglassPage(false);
}

bool EmoteDisplay::StartCountdownAndShow(int duration_seconds)
{
    duration_seconds = std::clamp(duration_seconds, 1, 86399);
    hourglass_hours_ = duration_seconds / 3600;
    hourglass_minutes_ = (duration_seconds / 60) % 60;
    hourglass_seconds_ = duration_seconds % 60;
    ShowHourglassPage(true);
    if (emote_handle_ && emote_lock(emote_handle_) == ESP_OK) {
        StartHourglassCountdown();
        UpdateHourglassUi();
        emote_notify_all_refresh(emote_handle_);
        emote_unlock(emote_handle_);
    } else {
        StartHourglassCountdown();
        UpdateHourglassUi();
    }
    return true;
}

void EmoteDisplay::OpenCountdownApp()
{
    ShowHourglassPage(true);
}

void EmoteDisplay::ShowHourglassPage(bool show)
{
    if (show) {
        if (music_page_visible_) {
            ShowMusicPage(false);
        }
        if (clock_page_visible_) {
            ShowClockPage(false);
        }
        if (intimacy_page_visible_) {
            ShowIntimacyPage(false);
        }
        if (telnet_dictation_page_visible_) {
            ShowTelnetDictationPage(false);
        }
        if (openclaw_page_visible_) {
            ShowOpenClawPage(false);
        }
        if (picture_page_visible_) {
            ShowPicturePage(false);
        }
        if (settings_page_visible_) {
            ShowSettingsPage(false);
        }
    }
    BuildHourglassUi();
    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }

    if (!show) {
        hourglass_ui_hidden_for_ring_ = false;
        hourglass_page_visible_ = false;
        StopHourglassCountdown(false);
        hourglass_running_ = false;
        hourglass_finished_ = false;
        DismissHourglassPageLayerInternal();
        if (!ring_menu_visible_) {
            SetDefaultEmoteUiVisible(true);
            UpdateStatusBar(true);
        }
        emote_notify_all_refresh(emote_handle_);
        emote_unlock(emote_handle_);
        return;
    }

    // 从圆环再次进入时重置为设置页,并清掉默认表情层残留文字,避免与倒计时层叠字。
    StopHourglassCountdown(false);
    hourglass_running_ = false;
    hourglass_finished_ = false;
    hourglass_ui_hidden_for_ring_ = false;
    hourglass_page_visible_ = true;
    home_chat_visible_ = false;
    ClearDefaultEmoteUiTransientText();
    SetDefaultEmoteUiVisible(false);
    HideRingMenuImmediateUnderLock();
    SetHourglassUiVisible(true);
    UpdateHourglassUi();
    emote_notify_all_refresh(emote_handle_);
    emote_unlock(emote_handle_);
}

void EmoteDisplay::StartHourglassCountdown()
{
    hourglass_total_seconds_ = hourglass_hours_ * 3600 + hourglass_minutes_ * 60 + hourglass_seconds_;
    if (hourglass_total_seconds_ <= 0) {
        hourglass_total_seconds_ = 5 * 60;
        hourglass_minutes_ = 5;
        hourglass_seconds_ = 0;
    }
    hourglass_remaining_seconds_ = hourglass_total_seconds_;
    hourglass_last_total_seconds_ = hourglass_total_seconds_;
    hourglass_running_ = true;
    hourglass_paused_ = false;
    hourglass_finished_ = false;
    if (hourglass_timer_) {
        esp_timer_stop(hourglass_timer_);
        esp_timer_start_periodic(hourglass_timer_, 1000000);
    }
}

void EmoteDisplay::StopHourglassCountdown(bool finished)
{
    if (hourglass_timer_) {
        esp_timer_stop(hourglass_timer_);
    }
    hourglass_running_ = false;
    hourglass_paused_ = false;
    hourglass_finished_ = finished;
}

void EmoteDisplay::CloseHourglassPage()
{
    ReturnToMainMenu();
}

void EmoteDisplay::OnHourglassTick(void* arg)
{
    auto* self = static_cast<EmoteDisplay*>(arg);
    if (self == nullptr || !self->hourglass_page_visible_ || !self->hourglass_running_ || self->hourglass_paused_) {
        return;
    }
    bool play_finished_sound = false;
    if (emote_lock(self->emote_handle_) != ESP_OK) {
        return;
    }
    if (self->hourglass_remaining_seconds_ > 0) {
        self->hourglass_remaining_seconds_--;
    }
    if (self->hourglass_remaining_seconds_ <= 0) {
        self->StopHourglassCountdown(true);
        play_finished_sound = true;
    }
    self->UpdateHourglassUi();
    emote_notify_all_refresh(self->emote_handle_);
    emote_unlock(self->emote_handle_);

    if (play_finished_sound) {
        Application::GetInstance().Schedule([]() {
            auto& app = Application::GetInstance();
            app.GetAudioService().ResetDecoder();
            ESP_LOGI(TAG, "Hourglass finished: playing alarm PCM clip");
            PlayAlarmClipDirect("Hourglass");
        });
    }
}

bool EmoteDisplay::IsYInHourglassPickerBand(int y) const
{
    return y >= kHgPickerCenterY - 110 && y <= kHgPickerCenterY + 110;
}

void EmoteDisplay::ApplyHourglassPickerStepDelta(int step_count)
{
    if (step_count == 0) {
        return;
    }
    if (hourglass_focus_col_ == 0) {
        int value = hourglass_hours_ + step_count;
        value %= 24;
        if (value < 0) value += 24;
        hourglass_hours_ = value;
    } else if (hourglass_focus_col_ == 1) {
        int value = hourglass_minutes_ + step_count;
        value %= 60;
        if (value < 0) value += 60;
        hourglass_minutes_ = value;
    } else {
        int value = hourglass_seconds_ + step_count;
        value %= 60;
        if (value < 0) value += 60;
        hourglass_seconds_ = value;
    }
}

void EmoteDisplay::HandleHourglassPickerFingerUp()
{
    hourglass_drag_last_y_ = -1;
    hourglass_drag_acc_ = 0;
}

void EmoteDisplay::HandleHourglassPickerFingerDown(int x, int y)
{
    (void)x;
    hourglass_drag_made_change_ = false;
    if (!hourglass_page_visible_ || hourglass_running_ || hourglass_finished_ ||
        !IsYInHourglassPickerBand(y)) {
        HandleHourglassPickerFingerUp();
        return;
    }
    hourglass_drag_last_y_ = y;
    hourglass_drag_acc_ = 0;
}

bool EmoteDisplay::HandleHourglassPickerFingerMove(int x, int y)
{
    (void)x;
    if (!hourglass_page_visible_ || hourglass_running_ || hourglass_finished_ || !emote_handle_) {
        return false;
    }
    if (!IsYInHourglassPickerBand(y)) {
        HandleHourglassPickerFingerUp();
        return false;
    }
    if (hourglass_drag_last_y_ < 0) {
        hourglass_drag_last_y_ = y;
        return true;
    }

    const int dy = y - hourglass_drag_last_y_;
    hourglass_drag_last_y_ = y;
    hourglass_drag_acc_ += dy;

    const int px_per_step =
        (hourglass_focus_col_ == 0) ? kHgPickerRowStep : kHgPickerMinuteSwipePxPerStep;

    bool changed = false;
    while (hourglass_drag_acc_ <= -px_per_step) {
        ApplyHourglassPickerStepDelta(1);
        hourglass_drag_acc_ += px_per_step;
        changed = true;
    }
    while (hourglass_drag_acc_ >= px_per_step) {
        ApplyHourglassPickerStepDelta(-1);
        hourglass_drag_acc_ -= px_per_step;
        changed = true;
    }
    if (changed) {
        hourglass_drag_made_change_ = true;
        if (emote_lock(emote_handle_) == ESP_OK) {
            UpdateHourglassUi();
            emote_notify_all_refresh(emote_handle_);
            emote_unlock(emote_handle_);
        }
    }
    return true;
}

bool EmoteDisplay::HandleHourglassTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey)
{
    if (!hourglass_page_visible_ || ring_menu_visible_) {
        return false;
    }
    const int tx = ex >= 0 ? ex : sx;
    const int ty = ey >= 0 ? ey : sy;
    const int ady = sdy >= 0 ? sdy : -sdy;
    const int adx = sdx >= 0 ? sdx : -sdx;
    const bool vertical_swipe = ady >= 10 && ady > adx;

    // 页顶热区(无可见控件):优先于 picker;弹出圆环时暂隐倒计时层以免全屏底挡住圆环。
    if (!hourglass_running_ && !hourglass_finished_ && ady < 30 &&
        IsInHourglassTopMenuBand(tx, ty)) {
        ESP_LOGI(TAG, "Top band tap -> ring menu (x=%d y=%d)", tx, ty);
        TriggerRingMenuFromBottom(true);
        return true;
    }

    if (emote_lock(emote_handle_) != ESP_OK) {
        // If UI lock is contended (e.g. wake word AFE / render flush), do not swallow the tap silently.
        // Best-effort: schedule a return-to-main-menu retry so user can always exit the page.
        ESP_LOGW(TAG, "Hourglass: emote_lock busy, schedule exit (x=%d y=%d)", tx, ty);
        ScheduleReturnToMainMenu();
        return true;
    }
    if (hourglass_finished_) {
        if (HitRect(tx, ty, kHgCenterX, kHgCenterY + 116, 240, 66)) {
            emote_unlock(emote_handle_);
            CloseHourglassPage();
            return true;
        }
        if (HitRect(tx, ty, kHgCenterX, kHgCenterY + 58, 240, 66)) {
            hourglass_hours_ = hourglass_last_total_seconds_ / 3600;
            hourglass_minutes_ = (hourglass_last_total_seconds_ / 60) % 60;
            hourglass_seconds_ = hourglass_last_total_seconds_ % 60;
            StartHourglassCountdown();
            UpdateHourglassUi();
            emote_notify_all_refresh(emote_handle_);
            emote_unlock(emote_handle_);
            return true;
        }
        emote_unlock(emote_handle_);
        return true;
    }
    if (hourglass_running_) {
        if (HitRect(tx, ty, kHgCenterX - 62, kHgCenterY + 88, 110, 56)) {
            emote_unlock(emote_handle_);
            CloseHourglassPage();
            return true;
        }
        if (HitRect(tx, ty, kHgCenterX + 62, kHgCenterY + 88, 110, 56)) {
            hourglass_paused_ = !hourglass_paused_;
            UpdateHourglassUi();
            emote_notify_all_refresh(emote_handle_);
            emote_unlock(emote_handle_);
            return true;
        }
        // Safety-net: buttons may be slightly misaligned across panels / assets.
        // Any tap in the bottom action band should still work while counting down.
        if (ady < 30 && ty >= 250) {
            const bool left_half = tx < (width_ / 2);
            ESP_LOGI(TAG, "Running safety tap -> %s (x=%d y=%d)",
                     left_half ? "exit" : "pause", tx, ty);
            if (left_half) {
                emote_unlock(emote_handle_);
                CloseHourglassPage();
                return true;
            }
            hourglass_paused_ = !hourglass_paused_;
            UpdateHourglassUi();
            emote_notify_all_refresh(emote_handle_);
            emote_unlock(emote_handle_);
            return true;
        }
        emote_unlock(emote_handle_);
        return true;
    }

    if (HitRect(tx, ty, kHgCenterX + 62, kHgCenterY + 122, 118, 56)) {
        StartHourglassCountdown();
        UpdateHourglassUi();
        emote_notify_all_refresh(emote_handle_);
        emote_unlock(emote_handle_);
        return true;
    }
    if (HitRect(tx, ty, kHgCenterX - 62, kHgCenterY + 122, 118, 56)) {
        emote_unlock(emote_handle_);
        CloseHourglassPage();
        return true;
    }
    // Safety-net: in setup page, any tap in the lower action area exits (avoids "stuck" feeling when hitbox
    // is slightly off on different panels).
    if (ady < 30 && ty >= 250) {
        emote_unlock(emote_handle_);
        CloseHourglassPage();
        return true;
    }

    const bool skip_picker_release_inertia = hourglass_drag_made_change_;
    hourglass_drag_made_change_ = false;
    HandleHourglassPickerFingerUp();

    if (!vertical_swipe && IsYInHourglassPickerBand(ty)) {
        if (HitRect(tx, ty, kHgCenterX - 100, kHgPickerCenterY, 96, 152)) {
            hourglass_focus_col_ = 0;
        } else if (HitRect(tx, ty, kHgCenterX, kHgPickerCenterY, 96, 152)) {
            hourglass_focus_col_ = 1;
        } else if (HitRect(tx, ty, kHgCenterX + 100, kHgPickerCenterY, 96, 152)) {
            hourglass_focus_col_ = 2;
        }
        UpdateHourglassUi();
        emote_notify_all_refresh(emote_handle_);
        emote_unlock(emote_handle_);
        return true;
    }

    if (vertical_swipe) {
        if (!skip_picker_release_inertia && IsYInHourglassPickerBand(ty)) {
            const int px_per_step =
                (hourglass_focus_col_ == 0) ? kHgPickerRowStep : kHgPickerMinuteSwipePxPerStep;
            int step_count = -sdy / px_per_step;
            if (step_count == 0) {
                step_count = (sdy <= 0) ? 1 : -1;
            }
            ApplyHourglassPickerStepDelta(step_count);
        }
        UpdateHourglassUi();
        emote_notify_all_refresh(emote_handle_);
        emote_unlock(emote_handle_);
        return true;
    }

    UpdateHourglassUi();
    emote_notify_all_refresh(emote_handle_);
    emote_unlock(emote_handle_);
    return true;
}

} // namespace emote
