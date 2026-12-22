#include "emote_display.h"

#include "expression_emote.h"
#include "dictation_forward.h"
#include "application.h"
#include "device_state.h"
#include "assets/lang_config.h"

#include <algorithm>
#include <sdkconfig.h>
#include <cstring>
#include <esp_log.h>

LV_FONT_DECLARE(font_puhui_basic_20_4);

namespace emote {

namespace {

constexpr const char* TAG = "EmoteTelnetDict";

constexpr uint32_t kColBg = 0x000000;
constexpr uint32_t kColTextPri = 0xFFFFFF;
constexpr uint32_t kColTextDim = 0x8896A8;
constexpr uint32_t kColAccent = 0x3DC9F0;
constexpr uint32_t kColBackBg = 0x12161E;
constexpr uint32_t kColBtnNeut = 0x2A2F3A;

constexpr int kTdTitleTop = 28;
constexpr int kTdBackTop = 58;
constexpr int kTdBackH = 36;
constexpr int kTdToggleH = 52;
constexpr int kTdBtnH = 44;
constexpr int kTdBtnW = 100;
/** Russian clear/send labels need wider pills. */
constexpr int kTdBtnWRu = 110;
constexpr int kTdBtnGap = 20;
constexpr int kTdBtnBelowAction = 18;
constexpr int kTdListenHitW = 180;
constexpr int kTdListenHitH = 80;

const void* GetTelnetCjkFont(emote_handle_t handle)
{
    void* loaded = emote_get_text_font(handle);
    if (loaded) {
        return loaded;
    }
    return &font_puhui_basic_20_4;
}


bool IsRussianLocale()
{
    const char* code = Lang::GetCode();
    return code != nullptr && std::strcmp(code, "ru-RU") == 0;
}

int TelnetBtnW()
{
    return IsRussianLocale() ? kTdBtnWRu : kTdBtnW;
}

int TelnetDictationActionCenterY(int screen_h)
{
    return screen_h / 2 - 28;
}

int TelnetDictationBtnRowTop(int screen_h)
{
    return TelnetDictationActionCenterY(screen_h) + kTdToggleH / 2 + kTdBtnBelowAction;
}

void TelnetDictationBtnCenters(int screen_w, int screen_h, int* clear_cx, int* send_cx, int* row_cy)
{
    const int mid = screen_w / 2;
    const int half = TelnetBtnW() / 2 + kTdBtnGap / 2;
    *clear_cx = mid - half;
    *send_cx = mid + half;
    if (row_cy) {
        *row_cy = TelnetDictationBtnRowTop(screen_h) + kTdBtnH / 2;
    }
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

void StyleFullBg(gfx_obj_t* obj, int w, int h, const void* font)
{
    StyleLabel(obj, w, h, kColBg, GFX_TEXT_ALIGN_CENTER, font, true, kColBg, 0);
    gfx_label_set_text(obj, " ");
}

void LayoutTelnetAction(gfx_obj_t* toggle, gfx_obj_t* anim, int screen_h)
{
    const int cy = TelnetDictationActionCenterY(screen_h);
    if (toggle) {
        gfx_obj_align(toggle, GFX_ALIGN_TOP_MID, 0, cy - kTdToggleH / 2);
    }
    if (anim) {
        gfx_obj_align(anim, GFX_ALIGN_TOP_MID, 0, cy - 22);
    }
}

void LayoutTelnetBottomButtons(gfx_obj_t* clear_btn, gfx_obj_t* send_btn, int screen_w, int screen_h)
{
    const int row_top = TelnetDictationBtnRowTop(screen_h);
    int clear_cx = 0;
    int send_cx = 0;
    TelnetDictationBtnCenters(screen_w, screen_h, &clear_cx, &send_cx, nullptr);
    const int clear_off = clear_cx - screen_w / 2;
    const int send_off = send_cx - screen_w / 2;
    if (clear_btn) {
        gfx_obj_align(clear_btn, GFX_ALIGN_TOP_MID, clear_off, row_top);
    }
    if (send_btn) {
        gfx_obj_align(send_btn, GFX_ALIGN_TOP_MID, send_off, row_top);
    }
}

void ApplyTelnetBottomButtonStyle(gfx_obj_t* clear_btn, gfx_obj_t* send_btn, bool enabled)
{
    if (!clear_btn || !send_btn) {
        return;
    }
    gfx_label_set_text(clear_btn, Lang::Strings::TELNET_CLEAR);
    gfx_label_set_text(send_btn, Lang::Strings::TELNET_SEND);
    if (enabled) {
        gfx_label_set_bg_color(clear_btn, GFX_COLOR_HEX(kColBtnNeut));
        gfx_label_set_color(clear_btn, GFX_COLOR_HEX(kColTextPri));
        gfx_label_set_bg_color(send_btn, GFX_COLOR_HEX(kColAccent));
        gfx_label_set_color(send_btn, GFX_COLOR_HEX(kColBg));
    } else {
        gfx_label_set_bg_color(clear_btn, GFX_COLOR_HEX(kColBackBg));
        gfx_label_set_color(clear_btn, GFX_COLOR_HEX(kColTextDim));
        gfx_label_set_bg_color(send_btn, GFX_COLOR_HEX(kColBackBg));
        gfx_label_set_color(send_btn, GFX_COLOR_HEX(kColTextDim));
    }
}

} // namespace

void EmoteDisplay::DestroyTelnetDictationUi()
{
    auto zap = [](gfx_obj_t** p) {
        if (*p) {
            gfx_obj_delete(*p);
            *p = nullptr;
        }
    };
    zap(&telnet_dictation_listen_anim_);
    zap(&telnet_dictation_toggle_);
    zap(&telnet_dictation_clear_);
    zap(&telnet_dictation_enter_);
    zap(&telnet_dictation_mode_inj_);
    zap(&telnet_dictation_mode_sub_);
    zap(&telnet_dictation_target_);
    zap(&telnet_dictation_hint_);
    zap(&telnet_dictation_title_);
    zap(&telnet_dictation_back_);
    zap(&telnet_dictation_bg_);
}

void EmoteDisplay::RefreshTelnetDictationActionChrome()
{
    if (!telnet_dictation_toggle_ || !telnet_dictation_enter_ || !telnet_dictation_clear_) {
        return;
    }

    LayoutTelnetBottomButtons(telnet_dictation_clear_, telnet_dictation_enter_, width_, height_);

    if (telnet_dictation_listening_) {
        SetListenAnimTransmitting(telnet_dictation_listen_anim_, true);
        gfx_obj_set_visible(telnet_dictation_toggle_, false);
    } else {
        SetListenAnimTransmitting(telnet_dictation_listen_anim_, false);
        gfx_obj_set_visible(telnet_dictation_toggle_, true);
        gfx_label_set_text(telnet_dictation_toggle_, Lang::Strings::TELNET_START_XMIT);
        gfx_label_set_bg_color(telnet_dictation_toggle_, GFX_COLOR_HEX(kColAccent));
        gfx_label_set_color(telnet_dictation_toggle_, GFX_COLOR_HEX(kColBg));
    }

    gfx_obj_set_visible(telnet_dictation_clear_, true);
    gfx_obj_set_visible(telnet_dictation_enter_, true);
    ApplyTelnetBottomButtonStyle(telnet_dictation_clear_, telnet_dictation_enter_,
                                 telnet_dictation_listening_);
    if (telnet_dictation_hint_) {
        gfx_obj_set_visible(telnet_dictation_hint_, false);
    }
}

void EmoteDisplay::RefreshTelnetDictationTransmissionUi(DeviceState state)
{
    (void)state;
    if (!telnet_dictation_page_visible_ || !emote_handle_ || !telnet_dictation_listen_anim_) {
        return;
    }
    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }
    if (telnet_dictation_listening_) {
        SetListenAnimTransmitting(telnet_dictation_listen_anim_, true);
    } else {
        SetListenAnimTransmitting(telnet_dictation_listen_anim_, false);
    }
    RefreshTelnetDictationActionChrome();
    emote_notify_all_refresh(emote_handle_);
    emote_unlock(emote_handle_);
}

void EmoteDisplay::BuildTelnetDictationUi()
{
    if (!emote_handle_) {
        return;
    }
    if (telnet_dictation_toggle_) {
        return;
    }
    if (telnet_dictation_bg_) {
        ESP_LOGW(TAG, "telnet dictation UI incomplete, destroying and rebuilding");
        DestroyTelnetDictationUi();
    }

    telnet_dictation_bg_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_telnet_bg");
    telnet_dictation_hint_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_telnet_hint");
    telnet_dictation_target_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_telnet_target");
    telnet_dictation_title_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_telnet_title");
    telnet_dictation_back_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_telnet_back");
    telnet_dictation_mode_sub_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_telnet_msub");
    telnet_dictation_mode_inj_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_telnet_minj");
    telnet_dictation_enter_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_telnet_ent");
    telnet_dictation_clear_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_telnet_clr");
    if (!telnet_dictation_bg_ || !telnet_dictation_hint_ || !telnet_dictation_target_ ||
        !telnet_dictation_title_ || !telnet_dictation_back_ || !telnet_dictation_mode_sub_ ||
        !telnet_dictation_mode_inj_ || !telnet_dictation_enter_ || !telnet_dictation_clear_) {
        ESP_LOGE(TAG, "BuildTelnetDictationUi: object create failed");
        DestroyTelnetDictationUi();
        return;
    }

    const void* ascii = &font_puhui_basic_20_4;
    const void* cjk = GetTelnetCjkFont(emote_handle_);

    gfx_obj_align(telnet_dictation_bg_, GFX_ALIGN_CENTER, 0, 0);
    StyleFullBg(telnet_dictation_bg_, width_, height_, ascii);
    gfx_obj_set_visible(telnet_dictation_bg_, false);

    gfx_obj_align(telnet_dictation_title_, GFX_ALIGN_TOP_MID, 0, kTdTitleTop);
    StyleLabel(telnet_dictation_title_, 240, 28, kColTextPri, GFX_TEXT_ALIGN_CENTER, cjk, false, 0);
    gfx_label_set_text(telnet_dictation_title_, Lang::Strings::TELNET_DICTATION_TITLE);
    gfx_obj_set_visible(telnet_dictation_title_, false);

    gfx_obj_align(telnet_dictation_back_, GFX_ALIGN_TOP_MID, 0, kTdBackTop);
    StyleLabel(telnet_dictation_back_, 200, kTdBackH, kColAccent, GFX_TEXT_ALIGN_CENTER, cjk, true, kColBackBg, 18);
    gfx_label_set_text(telnet_dictation_back_, Lang::Strings::UI_BACK_HOME);
    gfx_obj_set_visible(telnet_dictation_back_, false);

    gfx_obj_align(telnet_dictation_mode_sub_, GFX_ALIGN_TOP_MID, 0, -400);
    StyleLabel(telnet_dictation_mode_sub_, 1, 1, kColTextDim, GFX_TEXT_ALIGN_CENTER, cjk, false, 0);
    gfx_label_set_text(telnet_dictation_mode_sub_, "");
    gfx_obj_set_visible(telnet_dictation_mode_sub_, false);

    gfx_obj_align(telnet_dictation_mode_inj_, GFX_ALIGN_TOP_MID, 0, -400);
    StyleLabel(telnet_dictation_mode_inj_, 1, 1, kColTextDim, GFX_TEXT_ALIGN_CENTER, cjk, false, 0);
    gfx_label_set_text(telnet_dictation_mode_inj_, "");
    gfx_obj_set_visible(telnet_dictation_mode_inj_, false);

    gfx_obj_align(telnet_dictation_hint_, GFX_ALIGN_TOP_MID, 0, -400);
    StyleLabel(telnet_dictation_hint_, 1, 1, kColTextDim, GFX_TEXT_ALIGN_CENTER, cjk, false, 0);
    gfx_label_set_text(telnet_dictation_hint_, "");
    gfx_obj_set_visible(telnet_dictation_hint_, false);

    StyleLabel(telnet_dictation_clear_, TelnetBtnW(), kTdBtnH, kColTextDim, GFX_TEXT_ALIGN_CENTER, cjk, true, kColBtnNeut, 18);
    gfx_label_set_text(telnet_dictation_clear_, Lang::Strings::TELNET_CLEAR);
    gfx_obj_set_visible(telnet_dictation_clear_, false);

    StyleLabel(telnet_dictation_enter_, TelnetBtnW(), kTdBtnH, kColTextDim, GFX_TEXT_ALIGN_CENTER, cjk, true, kColBtnNeut, 18);
    gfx_label_set_text(telnet_dictation_enter_, Lang::Strings::TELNET_SEND);
    gfx_obj_set_visible(telnet_dictation_enter_, false);

    CreateBindListenAnim(&telnet_dictation_listen_anim_, "xz_telnet_listen");
    if (telnet_dictation_listen_anim_) {
        gfx_obj_set_visible(telnet_dictation_listen_anim_, false);
    }

    telnet_dictation_toggle_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_telnet_toggle");
    if (!telnet_dictation_toggle_) {
        ESP_LOGE(TAG, "BuildTelnetDictationUi: toggle create failed");
        DestroyTelnetDictationUi();
        return;
    }
    StyleLabel(telnet_dictation_toggle_, 220, kTdToggleH, kColBg, GFX_TEXT_ALIGN_CENTER, cjk, true, kColAccent, 26);
    gfx_label_set_text(telnet_dictation_toggle_, Lang::Strings::TELNET_START_XMIT);
    gfx_label_set_bg_enable(telnet_dictation_toggle_, true);
    gfx_obj_set_visible(telnet_dictation_toggle_, false);

    LayoutTelnetAction(telnet_dictation_toggle_, telnet_dictation_listen_anim_, height_);
    LayoutTelnetBottomButtons(telnet_dictation_clear_, telnet_dictation_enter_, width_, height_);

    gfx_obj_align(telnet_dictation_target_, GFX_ALIGN_TOP_MID, 0, -400);
    StyleLabel(telnet_dictation_target_, 1, 1, kColTextDim, GFX_TEXT_ALIGN_CENTER, cjk, false, 0);
    gfx_label_set_long_mode(telnet_dictation_target_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text(telnet_dictation_target_, "");
    gfx_obj_set_visible(telnet_dictation_target_, false);
}

void EmoteDisplay::ShowTelnetDictationPage(bool show, bool return_to_home)
{
    if (show) {
        if (music_page_visible_) {
            ShowMusicPage(false);
        }
        if (picture_page_visible_) {
            ShowPicturePage(false);
        }
        if (clock_page_visible_) {
            ShowClockPage(false);
        }
        if (settings_page_visible_) {
            ShowSettingsPage(false);
        }
        if (hourglass_page_visible_) {
            ShowHourglassPage(false);
        }
        if (intimacy_page_visible_) {
            ShowIntimacyPage(false);
        }
        if (openclaw_page_visible_) {
            ShowOpenClawPage(false);
        }
    }

    if (!emote_handle_) {
        return;
    }
    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }

    if (!show && !telnet_dictation_page_visible_ && telnet_dictation_bg_ == nullptr) {
        emote_unlock(emote_handle_);
        return;
    }
    BuildTelnetDictationUi();
    if (!telnet_dictation_bg_ || !telnet_dictation_hint_ || !telnet_dictation_target_ ||
        !telnet_dictation_title_ || !telnet_dictation_back_ || !telnet_dictation_toggle_ ||
        !telnet_dictation_mode_sub_ || !telnet_dictation_mode_inj_ || !telnet_dictation_enter_ ||
        !telnet_dictation_clear_) {
        emote_unlock(emote_handle_);
        return;
    }

    telnet_dictation_page_visible_ = show;
    bool stop_listen_on_hide = false;
    if (show) {
        home_chat_visible_ = false;
        ClearDefaultEmoteUiTransientText();
        SetDefaultEmoteUiVisible(false);
        HideRingMenu();
#if defined(CONFIG_DICTATION_RELAY_VIA_CLOUD) && CONFIG_DICTATION_RELAY_VIA_CLOUD
        Application::GetInstance().SetChatRouteMode("dictation");
#endif
        DictationForwardSetPcDisplayMode("both");
        telnet_dictation_listening_ = false;
        telnet_dictation_has_content_ = false;
        SetListenAnimTransmitting(telnet_dictation_listen_anim_, false);

        gfx_obj_set_visible(telnet_dictation_bg_, true);
        gfx_obj_set_visible(telnet_dictation_title_, true);
        gfx_obj_set_visible(telnet_dictation_back_, true);
        gfx_obj_set_visible(telnet_dictation_toggle_, true);
        gfx_obj_set_visible(telnet_dictation_clear_, true);
        gfx_obj_set_visible(telnet_dictation_enter_, true);

        LayoutTelnetAction(telnet_dictation_toggle_, telnet_dictation_listen_anim_, height_);
        LayoutTelnetBottomButtons(telnet_dictation_clear_, telnet_dictation_enter_, width_, height_);
        RefreshTelnetDictationActionChrome();
    } else {
        stop_listen_on_hide = telnet_dictation_listening_;
        telnet_dictation_listening_ = false;
        telnet_dictation_has_content_ = false;
        SetListenAnimTransmitting(telnet_dictation_listen_anim_, false);
        gfx_obj_set_visible(telnet_dictation_bg_, false);
        gfx_obj_set_visible(telnet_dictation_hint_, false);
        gfx_obj_set_visible(telnet_dictation_target_, false);
        gfx_obj_set_visible(telnet_dictation_title_, false);
        gfx_obj_set_visible(telnet_dictation_back_, false);
        gfx_obj_set_visible(telnet_dictation_mode_sub_, false);
        gfx_obj_set_visible(telnet_dictation_mode_inj_, false);
        gfx_obj_set_visible(telnet_dictation_enter_, false);
        gfx_obj_set_visible(telnet_dictation_clear_, false);
        gfx_obj_set_visible(telnet_dictation_toggle_, false);
        ClearDefaultEmoteUiTransientText();
    }

    emote_notify_all_refresh(emote_handle_);
    emote_unlock(emote_handle_);

    if (!show) {
#if defined(CONFIG_DICTATION_RELAY_VIA_CLOUD) && CONFIG_DICTATION_RELAY_VIA_CLOUD
        // 先结束会话再 segment_end，避免退出页时把旧文字又注入一次
        Application::GetInstance().SendDictationConnectorSubtitleSession(false);
#endif
        if (stop_listen_on_hide) {
            Application::GetInstance().EndDictationHold(true);
        } else {
            Application::GetInstance().EndDictationHold(false);
        }
        DictationForwardSetEnabled(false);
        Application::GetInstance().SetChatRouteMode("none");
        if (return_to_home) {
            ReturnToMainMenu();
        }
    }
}

bool EmoteDisplay::HandleTelnetDictationTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey)
{
    if (!telnet_dictation_page_visible_ || !emote_handle_) {
        return false;
    }
    const int tx = (ex >= 0) ? ex : sx;
    const int ty = (ey >= 0) ? ey : sy;
    if (tx < 0 || ty < 0) {
        return false;
    }
    const int adx = sdx >= 0 ? sdx : -sdx;
    const int ady = sdy >= 0 ? sdy : -sdy;
    if (adx > 30 || ady > 30) {
        return true;
    }

    if (HitRect(tx, ty, width_ / 2, kTdBackTop + kTdBackH / 2, 240, kTdBackH + 24)) {
        ShowTelnetDictationPage(false, true);
        return true;
    }

    const int action_cy = TelnetDictationActionCenterY(height_);
    int clear_cx = 0;
    int send_cx = 0;
    int btn_row_cy = 0;
    TelnetDictationBtnCenters(width_, height_, &clear_cx, &send_cx, &btn_row_cy);

    const int btn_hit_w = TelnetBtnW() + 28;
    const int btn_hit_h = kTdBtnH + 28;

    // 「清空 / 发送」常显；仅聆听中可点
    if (HitRect(tx, ty, clear_cx, btn_row_cy, btn_hit_w, btn_hit_h)) {
        if (telnet_dictation_listening_) {
            ESP_LOGI(TAG, "tap clear (%d,%d)", tx, ty);
            telnet_dictation_has_content_ = false;
            Application::GetInstance().ClearDictationConnectorState();
        }
        return true;
    }

    if (HitRect(tx, ty, send_cx, btn_row_cy, btn_hit_w, btn_hit_h)) {
        if (telnet_dictation_listening_) {
            ESP_LOGI(TAG, "tap send (%d,%d)", tx, ty);
#if defined(CONFIG_DICTATION_RELAY_VIA_CLOUD) && CONFIG_DICTATION_RELAY_VIA_CLOUD
            Application::GetInstance().SendDictationConnectorEnter();
#endif
        }
        return true;
    }

    if (!telnet_dictation_listening_) {
        if (HitRect(tx, ty, width_ / 2, action_cy, 220, kTdToggleH + 16)) {
            telnet_dictation_listening_ = true;
            if (emote_lock(emote_handle_) == ESP_OK) {
                SetListenAnimTransmitting(telnet_dictation_listen_anim_, true);
                RefreshTelnetDictationActionChrome();
                emote_notify_all_refresh(emote_handle_);
                emote_unlock(emote_handle_);
            }
            // BeginDictationHold 内已发送 pc_mode + subtitle_session(transmit)，勿重复
            Application::GetInstance().BeginDictationHold();
            return true;
        }
        return true;
    }

    // 聆听中点波纹 = 暂停拾音（不清空；暂停后按钮变灰不可点）
    if (HitRect(tx, ty, width_ / 2, action_cy, kTdListenHitW, kTdListenHitH)) {
        telnet_dictation_listening_ = false;
        telnet_dictation_has_content_ = true;
        if (emote_lock(emote_handle_) == ESP_OK) {
            SetListenAnimTransmitting(telnet_dictation_listen_anim_, false);
            RefreshTelnetDictationActionChrome();
            emote_notify_all_refresh(emote_handle_);
            emote_unlock(emote_handle_);
        }
        Application::GetInstance().EndDictationHold(false);
        return true;
    }

    return true;
}

} // namespace emote
