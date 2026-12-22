#include "emote_display.h"

#include "expression_emote.h"
#include "application.h"
#include "device_state.h"
#include "assets/lang_config.h"

#include <esp_log.h>

LV_FONT_DECLARE(font_puhui_basic_20_4);

namespace emote {

namespace {

constexpr const char* TAG = "EmoteOpenClawPage";

constexpr uint32_t kColBg = 0x000000;
constexpr uint32_t kColTextPri = 0xFFFFFF;
constexpr uint32_t kColTextDim = 0x8896A8;
constexpr uint32_t kColAccent = 0x3DC9F0;
constexpr uint32_t kColBackBg = 0x12161E;
constexpr uint32_t kColBtnNeut = 0x2A2F3A;

constexpr int kOcTitleTop = 20;
constexpr int kOcBackTop = 62;
constexpr int kOcBackH = 38;
constexpr int kOcToggleH = 62;
constexpr int kOcSubtitlePadBottom = 24;

const void* GetCjkFont(emote_handle_t handle)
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

void StyleLabel(gfx_obj_t* obj, int w, int h, uint32_t color, gfx_text_align_t align,
                const void* font, bool fill_bg, uint32_t bg_color, int bg_radius = -1,
                uint8_t vertical_align = 1)
{
    if (!obj || !font) return;
    gfx_obj_set_size(obj, static_cast<uint16_t>(w), static_cast<uint16_t>(h));
    gfx_label_set_long_mode(obj, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(obj, align);
    gfx_label_set_vertical_align(obj, vertical_align);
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

int OpenClawToggleCenterY(int screen_h)
{
    return screen_h / 2 - 8;
}

int OpenClawSubtitleTopY(int screen_h)
{
    return OpenClawToggleCenterY(screen_h) + kOcToggleH / 2 + 14;
}

void LayoutOpenClawSubtitle(gfx_obj_t* hint, int screen_w, int screen_h)
{
    if (!hint) return;
    const int top = OpenClawSubtitleTopY(screen_h);
    const int h = std::max(48, screen_h - top - kOcSubtitlePadBottom);
    const int w = std::max(120, screen_w - 40);
    gfx_obj_set_size(hint, static_cast<uint16_t>(w), static_cast<uint16_t>(h));
    gfx_obj_align(hint, GFX_ALIGN_TOP_MID, 0, top);
    gfx_label_set_long_mode(hint, GFX_LABEL_LONG_WRAP);
    gfx_label_set_text_align(hint, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_vertical_align(hint, 0);
}

void HideOpenClawHint(gfx_obj_t* hint)
{
    if (!hint) return;
    gfx_obj_set_visible(hint, false);
}

void ApplyOpenClawToggleStart(gfx_obj_t* toggle)
{
    if (!toggle) return;
    gfx_obj_set_visible(toggle, true);
    gfx_label_set_text(toggle, Lang::Strings::OPENCLAW_START_CHAT);
    gfx_label_set_bg_enable(toggle, true);
    gfx_label_set_bg_color(toggle, GFX_COLOR_HEX(kColBtnNeut));
    gfx_label_set_color(toggle, GFX_COLOR_HEX(kColTextPri));
}

void ShowOpenClawHint(gfx_obj_t* hint, const std::string& text)
{
    if (!hint) return;
    if (text.empty()) {
        HideOpenClawHint(hint);
        return;
    }
    gfx_label_set_text(hint, text.c_str());
    gfx_label_set_color(hint, GFX_COLOR_HEX(kColTextPri));
    gfx_obj_set_visible(hint, true);
}

} // namespace

void EmoteDisplay::BuildOpenClawUi()
{
    if (!emote_handle_ || openclaw_bg_ != nullptr) {
        return;
    }

    openclaw_bg_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_oc_bg");
    openclaw_title_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_oc_title");
    openclaw_back_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_oc_back");
    openclaw_hint_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_oc_hint");
    if (!openclaw_bg_ || !openclaw_title_ || !openclaw_back_ || !openclaw_hint_) {
        ESP_LOGE(TAG, "BuildOpenClawUi: object create failed");
        return;
    }

    const void* ascii = &font_puhui_basic_20_4;
    const void* cjk = GetCjkFont(emote_handle_);

    gfx_obj_align(openclaw_bg_, GFX_ALIGN_CENTER, 0, 0);
    StyleLabel(openclaw_bg_, width_, height_, kColBg, GFX_TEXT_ALIGN_CENTER, ascii, true, kColBg, 0);
    gfx_label_set_text(openclaw_bg_, " ");
    gfx_obj_set_visible(openclaw_bg_, false);

    gfx_obj_align(openclaw_title_, GFX_ALIGN_TOP_MID, 0, kOcTitleTop);
    StyleLabel(openclaw_title_, 240, 30, kColTextPri, GFX_TEXT_ALIGN_CENTER, cjk, false, 0);
    gfx_label_set_text(openclaw_title_, Lang::Strings::OPENCLAW_TITLE);
    gfx_obj_set_visible(openclaw_title_, false);

    gfx_obj_align(openclaw_back_, GFX_ALIGN_TOP_MID, 0, kOcBackTop);
    StyleLabel(openclaw_back_, 220, kOcBackH, kColAccent, GFX_TEXT_ALIGN_CENTER, cjk, true, kColBackBg);
    gfx_label_set_text(openclaw_back_, Lang::Strings::UI_BACK_HOME);
    gfx_obj_set_visible(openclaw_back_, false);

    CreateBindListenAnim(&openclaw_listen_anim_, "xz_oc_listen");
    const int toggle_cy = OpenClawToggleCenterY(height_);
    if (openclaw_listen_anim_) {
        gfx_obj_align(openclaw_listen_anim_, GFX_ALIGN_TOP_MID, 0, toggle_cy - 20);
        gfx_obj_set_visible(openclaw_listen_anim_, false);
    }

    openclaw_toggle_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_oc_toggle");
    if (!openclaw_toggle_) {
        ESP_LOGE(TAG, "BuildOpenClawUi: toggle create failed");
        return;
    }
    gfx_obj_align(openclaw_toggle_, GFX_ALIGN_TOP_MID, 0, toggle_cy - kOcToggleH / 2);
    StyleLabel(openclaw_toggle_, 220, kOcToggleH, kColTextPri, GFX_TEXT_ALIGN_CENTER, cjk, true, kColBtnNeut);
    gfx_label_set_text(openclaw_toggle_, Lang::Strings::OPENCLAW_START_CHAT);
    gfx_label_set_bg_enable(openclaw_toggle_, true);
    gfx_obj_set_visible(openclaw_toggle_, false);

    LayoutOpenClawSubtitle(openclaw_hint_, width_, height_);
    StyleLabel(openclaw_hint_, width_ - 40, height_ - OpenClawSubtitleTopY(height_) - kOcSubtitlePadBottom,
               kColTextPri, GFX_TEXT_ALIGN_CENTER, cjk, false, 0);
    gfx_label_set_text(openclaw_hint_, "");
    gfx_obj_set_visible(openclaw_hint_, false);
}

void EmoteDisplay::ShowOpenClawPage(bool show, bool return_to_home)
{
    if (show) {
        if (music_page_visible_) ShowMusicPage(false);
        if (picture_page_visible_) ShowPicturePage(false);
        if (clock_page_visible_) ShowClockPage(false);
        if (settings_page_visible_) ShowSettingsPage(false);
        if (hourglass_page_visible_) ShowHourglassPage(false);
        if (intimacy_page_visible_) ShowIntimacyPage(false);
        if (telnet_dictation_page_visible_) ShowTelnetDictationPage(false);
    }
    if (!emote_handle_) return;
    if (emote_lock(emote_handle_) != ESP_OK) return;

    BuildOpenClawUi();
    if (!openclaw_bg_ || !openclaw_title_ || !openclaw_back_ || !openclaw_hint_ || !openclaw_toggle_) {
        emote_unlock(emote_handle_);
        return;
    }

    openclaw_page_visible_ = show;
    bool stop_chat_on_hide = false;
    if (show) {
        home_chat_visible_ = false;
        openclaw_mic_active_ = false;
        openclaw_hint_text_.clear();
        ClearDefaultEmoteUiTransientText();
        SetDefaultEmoteUiVisible(false);
        HideRingMenu();
        SetListenAnimTransmitting(openclaw_listen_anim_, false);
        LayoutOpenClawSubtitle(openclaw_hint_, width_, height_);
        gfx_label_set_bg_enable(openclaw_toggle_, true);
        gfx_label_set_bg_color(openclaw_toggle_, GFX_COLOR_HEX(kColBtnNeut));
        gfx_label_set_color(openclaw_toggle_, GFX_COLOR_HEX(kColTextPri));
        gfx_obj_set_visible(openclaw_bg_, true);
        gfx_obj_set_visible(openclaw_title_, true);
        gfx_obj_set_visible(openclaw_back_, true);
        gfx_obj_set_visible(openclaw_toggle_, true);
        HideOpenClawHint(openclaw_hint_);
    } else {
        stop_chat_on_hide = openclaw_mic_active_;
        SetListenAnimTransmitting(openclaw_listen_anim_, false);
        openclaw_mic_active_ = false;
        openclaw_hint_text_.clear();
        if (openclaw_toggle_) {
            gfx_label_set_bg_enable(openclaw_toggle_, true);
            gfx_label_set_text(openclaw_toggle_, Lang::Strings::OPENCLAW_START_CHAT);
            gfx_label_set_bg_color(openclaw_toggle_, GFX_COLOR_HEX(kColBtnNeut));
            gfx_label_set_color(openclaw_toggle_, GFX_COLOR_HEX(kColTextPri));
        }
        gfx_obj_set_visible(openclaw_bg_, false);
        gfx_obj_set_visible(openclaw_title_, false);
        gfx_obj_set_visible(openclaw_back_, false);
        gfx_obj_set_visible(openclaw_toggle_, false);
        HideOpenClawHint(openclaw_hint_);
        ClearDefaultEmoteUiTransientText();
    }

    emote_notify_all_refresh(emote_handle_);
    emote_unlock(emote_handle_);

    if (!show) {
        // Stop conversation before clearing route; ToggleChatState after none is ignored.
        auto& app = Application::GetInstance();
        const DeviceState state = app.GetDeviceState();
        if (state == kDeviceStateListening || state == kDeviceStateSpeaking ||
            state == kDeviceStateConnecting || stop_chat_on_hide) {
            app.SwitchToIdle();
        }
        app.SetChatRouteMode("none");
    }

    if (!show && return_to_home) {
        ReturnToMainMenu();
    }
}

bool EmoteDisplay::HandleOpenClawTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey)
{
    if (!openclaw_page_visible_ || !emote_handle_) {
        return false;
    }
    const int tx = (ex >= 0) ? ex : sx;
    const int ty = (ey >= 0) ? ey : sy;
    if (tx < 0 || ty < 0) return false;

    const int adx = sdx >= 0 ? sdx : -sdx;
    const int ady = sdy >= 0 ? sdy : -sdy;
    if (adx > 30 || ady > 30) {
        return true;
    }

    if (HitRect(tx, ty, width_ / 2, kOcBackTop + kOcBackH / 2, 240, kOcBackH + 20)) {
        ShowOpenClawPage(false, true);
        return true;
    }

    const int toggle_cy = OpenClawToggleCenterY(height_);
    if (HitRect(tx, ty, width_ / 2, toggle_cy, 220, kOcToggleH + 16)) {
        auto& app = Application::GetInstance();
        const DeviceState st = app.GetDeviceState();
        if (st == kDeviceStateListening || st == kDeviceStateConnecting) {
            openclaw_mic_active_ = false;
            if (emote_lock(emote_handle_) == ESP_OK) {
                ApplyOpenClawToggleStart(openclaw_toggle_);
                SetListenAnimTransmitting(openclaw_listen_anim_, false);
                HideOpenClawHint(openclaw_hint_);
                emote_notify_all_refresh(emote_handle_);
                emote_unlock(emote_handle_);
            }
            app.ToggleChatState();
            return true;
        }
        if (st == kDeviceStateSpeaking) {
            app.ToggleChatState();
            return true;
        }
        openclaw_mic_active_ = true;
        if (emote_lock(emote_handle_) == ESP_OK) {
            HideOpenClawHint(openclaw_hint_);
            emote_notify_all_refresh(emote_handle_);
            emote_unlock(emote_handle_);
        }
        app.ToggleChatState();
        return true;
    }
    return true;
}

void EmoteDisplay::RefreshOpenClawConversationUi(DeviceState state)
{
    if (!openclaw_page_visible_ || !emote_handle_ || !openclaw_hint_ || !openclaw_listen_anim_) {
        return;
    }
    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }

    LayoutOpenClawSubtitle(openclaw_hint_, width_, height_);

    const bool listening =
        (state == kDeviceStateListening || state == kDeviceStateConnecting);
    const bool speaking = (state == kDeviceStateSpeaking);
    const bool in_conversation = listening || speaking || openclaw_mic_active_;

    if (in_conversation) {
        SetListenAnimTransmitting(openclaw_listen_anim_, true);
        if (openclaw_toggle_) {
            gfx_obj_set_visible(openclaw_toggle_, false);
        }
        if (speaking) {
            openclaw_mic_active_ = false;
            ShowOpenClawHint(openclaw_hint_, openclaw_hint_text_);
        } else {
            HideOpenClawHint(openclaw_hint_);
        }
    } else {
        openclaw_mic_active_ = false;
        SetListenAnimTransmitting(openclaw_listen_anim_, false);
        HideOpenClawHint(openclaw_hint_);
        ApplyOpenClawToggleStart(openclaw_toggle_);
    }

    emote_notify_all_refresh(emote_handle_);
    emote_unlock(emote_handle_);
}

} // namespace emote
