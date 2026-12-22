#include "brookesia_subpages.h"

#include "brookesia_display.h"
#include "brookesia_page_common.h"
#include "emote_subtitle_util.h"

#include "application.h"
#include "assets/lang_config.h"
#include "audio/audio_codec.h"
#include "board.h"
#include "device_state.h"
#include "dictation_forward.h"
#include "settings.h"
#include "sdkconfig.h"

#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <cstring>

#include <esp_log.h>

#define TAG "BrookesiaPages"

namespace vocat {

using namespace brookesia_ui;

BrookesiaSubPages::BrookesiaSubPages(BrookesiaDisplay* owner) : owner_(owner) {}

void BrookesiaSubPages::Init(lv_obj_t* parent, int width, int height)
{
    parent_ = parent;
    width_ = width;
    height_ = height;
    /* Build pages lazily in Show* — building all UIs at once overflows the main task stack. */
    LoadIntimacyFromNvs();
    LoadAlarmsFromNvs();
    StartAlarmScheduler();
}

void BrookesiaSubPages::ShowPage(lv_obj_t* page, bool show)
{
    if (page == nullptr) {
        return;
    }
    if (show) {
        lv_obj_clear_flag(page, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(page);
    } else {
        lv_obj_add_flag(page, LV_OBJ_FLAG_HIDDEN);
    }
}

void BrookesiaSubPages::DismissOthersExcept(lv_obj_t* keep)
{
    // Do not hide the page we're about to keep; otherwise we may trigger
    // side-effects (e.g., music StopStreaming) and then immediately re-show it.
    if (keep != openclaw_page_) ShowOpenClaw(false);
    if (keep != telnet_page_) ShowTelnet(false);
    if (keep != intimacy_page_) ShowIntimacy(false);
    if (keep != hourglass_page_) ShowHourglass(false);
    if (keep != clock_page_) ShowClock(false);
    if (keep != music_page_) ShowMusic(false);
    if (keep != picture_page_) ShowPicture(false);
    if (keep != settings_page_) ShowSettings(false);
    if (keep != nullptr) {
        ShowPage(keep, true);
    }
}

void BrookesiaSubPages::HideAll()
{
    DismissOthersExcept(nullptr);
}

// ---------------------------------------------------------------------------
// OpenClaw
// ---------------------------------------------------------------------------

namespace {
constexpr int kOcContentOffsetY = 15;
constexpr int kOcTitleY = 20 + kOcContentOffsetY;
constexpr int kOcBackY = 62 + kOcContentOffsetY;
constexpr int kOcBackH = 38;
constexpr int kOcToggleH = 62;
constexpr int kOcPairTopY = 108 + kOcContentOffsetY;
constexpr int kOcSubtitlePadBottom = 24;

bool IsRussianLocale()
{
    const char* code = Lang::GetCode();
    return code != nullptr && std::strcmp(code, "ru-RU") == 0;
}

int OpenClawToggleCenterY(int screen_h)
{
    return screen_h / 2 - 8 + kOcContentOffsetY;
}

int OpenClawSubtitleTopY(int screen_h)
{
    return OpenClawToggleCenterY(screen_h) + kOcToggleH / 2 + 14;
}

void LayoutOpenClawSubtitle(lv_obj_t* hint, int screen_w, int screen_h)
{
    if (hint == nullptr) {
        return;
    }
    const int top = OpenClawSubtitleTopY(screen_h);
    const int h = std::max(48, screen_h - top - kOcSubtitlePadBottom);
    lv_obj_set_width(hint, std::max(120, screen_w - 40));
    lv_obj_set_height(hint, h);
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, top);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
}

void RefreshOpenClawPairLabel(lv_obj_t* pair, const std::string& code, bool connector_online)
{
    if (pair == nullptr) {
        return;
    }
    if (connector_online) {
        lv_label_set_text(pair, "");
        lv_obj_add_flag(pair, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (!code.empty()) {
        std::string line = Lang::Strings::OPENCLAW_PAIR_PREFIX;
        line += code;
        lv_label_set_text(pair, line.c_str());
    } else {
        const char* offline = Lang::Strings::OPENCLAW_STATUS_CONNECTOR_OFF;
        lv_label_set_text(pair, offline != nullptr ? offline : "请在电脑启动 Connector");
    }
    lv_obj_set_style_text_color(pair, kColAccent, 0);
    lv_obj_align(pair, LV_ALIGN_TOP_MID, 0, kOcPairTopY);
    lv_obj_clear_flag(pair, LV_OBJ_FLAG_HIDDEN);
}

void RefreshTelnetPairLabel(lv_obj_t* pair, const std::string& code, bool connector_online)
{
    if (pair == nullptr) {
        return;
    }
    if (connector_online) {
        lv_label_set_text(pair, "");
        lv_obj_add_flag(pair, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (!code.empty()) {
        std::string line = Lang::Strings::OPENCLAW_PAIR_PREFIX;
        line += code;
        lv_label_set_text(pair, line.c_str());
    } else {
        const char* offline = Lang::Strings::OPENCLAW_STATUS_CONNECTOR_OFF;
        lv_label_set_text(pair, offline != nullptr ? offline : "请在电脑启动 Connector");
    }
    lv_obj_set_style_text_color(pair, kColAccent, 0);
    lv_obj_align(pair, LV_ALIGN_TOP_MID, 0, 100);
    lv_obj_clear_flag(pair, LV_OBJ_FLAG_HIDDEN);
}

bool IsChineseLocale()
{
    const char* code = Lang::GetCode();
    return code != nullptr && std::strcmp(code, "zh-CN") == 0;
}

bool ContainsCjkCodepoint(const std::string& text)
{
    for (size_t i = 0; i < text.size();) {
        const uint8_t c = static_cast<uint8_t>(text[i]);
        uint32_t cp = 0;
        size_t n = 0;
        if (c < 0x80) {
            cp = c;
            n = 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < text.size()) {
            cp = ((c & 0x1F) << 6) | (static_cast<uint8_t>(text[i + 1]) & 0x3F);
            n = 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < text.size()) {
            cp = ((c & 0x0F) << 12) | ((static_cast<uint8_t>(text[i + 1]) & 0x3F) << 6) |
                 (static_cast<uint8_t>(text[i + 2]) & 0x3F);
            n = 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < text.size()) {
            cp = ((c & 0x07) << 18) | ((static_cast<uint8_t>(text[i + 1]) & 0x3F) << 12) |
                 ((static_cast<uint8_t>(text[i + 2]) & 0x3F) << 6) |
                 (static_cast<uint8_t>(text[i + 3]) & 0x3F);
            n = 4;
        } else {
            ++i;
            continue;
        }
        if ((cp >= 0x3400 && cp <= 0x9FFF) || (cp >= 0xF900 && cp <= 0xFAFF)) {
            return true;
        }
        i += n;
    }
    return false;
}

const char* TranslatePetTier(const std::string& tier)
{
    if (tier.empty()) {
        return "";
    }

    struct TierMap {
        const char* raw;
        const char* const* translated;
    };
    static const TierMap kTierMap[] = {
        {"陌生", &Lang::Strings::PET_TIER_STRANGER},
        {"认识", &Lang::Strings::PET_TIER_ACQUAINTED},
        {"熟悉", &Lang::Strings::PET_TIER_FAMILIAR},
        {"亲密", &Lang::Strings::PET_TIER_CLOSE},
        {"羁绊", &Lang::Strings::PET_TIER_BOND},
        {"平静", &Lang::Strings::PET_TIER_CALM},
        {"开心", &Lang::Strings::PET_TIER_HAPPY},
        {"高兴", &Lang::Strings::PET_TIER_HAPPY},
        {"愉快", &Lang::Strings::PET_TIER_JOYFUL},
        {"兴奋", &Lang::Strings::PET_TIER_EXCITED},
        {"难过", &Lang::Strings::PET_TIER_SAD},
        {"低落", &Lang::Strings::PET_TIER_LOW},
        {"焦虑", &Lang::Strings::PET_TIER_ANXIOUS},
        {"生气", &Lang::Strings::PET_TIER_ANGRY},
        {"疲惫", &Lang::Strings::PET_TIER_TIRED},
    };
    for (const auto& item : kTierMap) {
        if (tier == item.raw) {
            return (item.translated != nullptr && *item.translated != nullptr) ? *item.translated : item.raw;
        }
    }
    if (!IsChineseLocale() && ContainsCjkCodepoint(tier)) {
        return Lang::Strings::PET_TIER_UNKNOWN;
    }
    return tier.c_str();
}

constexpr int kTdTitleY = 28;
constexpr int kTdBackY = 58;
constexpr int kTdBackH = 36;
constexpr int kTdToggleH = 52;
constexpr int kTdBtnH = 44;
constexpr int kTdBtnW = 100;
/** Russian "Отправить" / "Очистить" need wider pills than zh/en. */
constexpr int kTdBtnWRu = 110;
constexpr int kTdBtnGap = 16;
constexpr int kTdBtnBelowAction = 18;
constexpr int kTdListenHitW = 180;
constexpr int kTdListenHitH = 80;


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
    if (clear_cx) {
        *clear_cx = mid - half;
    }
    if (send_cx) {
        *send_cx = mid + half;
    }
    if (row_cy) {
        *row_cy = TelnetDictationBtnRowTop(screen_h) + kTdBtnH / 2;
    }
}

void LayoutTelnetAction(lv_obj_t* toggle, lv_obj_t* spinner, int screen_h)
{
    const int cy = TelnetDictationActionCenterY(screen_h);
    const int center_offset = cy - screen_h / 2;
    if (toggle) {
        lv_obj_align(toggle, LV_ALIGN_CENTER, 0, center_offset);
    }
    if (spinner) {
        lv_obj_align(spinner, LV_ALIGN_CENTER, 0, center_offset);
    }
}

void LayoutTelnetBottomButtons(lv_obj_t* clear_btn, lv_obj_t* send_btn, int screen_w, int screen_h)
{
    const int row_top = TelnetDictationBtnRowTop(screen_h);
    const int btn_w = TelnetBtnW();
    int clear_cx = 0;
    int send_cx = 0;
    TelnetDictationBtnCenters(screen_w, screen_h, &clear_cx, &send_cx, nullptr);
    const int row_center_offset = row_top + kTdBtnH / 2 - screen_h / 2;
    auto center_btn_label = [](lv_obj_t* btn, int w) {
        lv_obj_set_size(btn, w, kTdBtnH);
        if (lv_obj_t* label = lv_obj_get_child(btn, 0)) {
            lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_width(label, w);
            lv_obj_center(label);
        }
    };
    if (clear_btn) {
        center_btn_label(clear_btn, btn_w);
        lv_obj_align(clear_btn, LV_ALIGN_CENTER, clear_cx - screen_w / 2, row_center_offset);
    }
    if (send_btn) {
        center_btn_label(send_btn, btn_w);
        lv_obj_align(send_btn, LV_ALIGN_CENTER, send_cx - screen_w / 2, row_center_offset);
    }
}

void ApplyTelnetBottomButtonStyle(lv_obj_t* clear_btn, lv_obj_t* send_btn, bool enabled)
{
    if (clear_btn == nullptr || send_btn == nullptr) {
        return;
    }
    lv_label_set_text(lv_obj_get_child(clear_btn, 0), Lang::Strings::TELNET_CLEAR);
    lv_label_set_text(lv_obj_get_child(send_btn, 0), Lang::Strings::TELNET_SEND);
    if (enabled) {
        lv_obj_set_style_bg_color(clear_btn, kColBtnNeut, 0);
        lv_obj_set_style_text_color(lv_obj_get_child(clear_btn, 0), kColTextPri, 0);
        lv_obj_set_style_bg_color(send_btn, kColAccent, 0);
        lv_obj_set_style_text_color(lv_obj_get_child(send_btn, 0), kColBg, 0);
    } else {
        lv_obj_set_style_bg_color(clear_btn, kColBackBg, 0);
        lv_obj_set_style_text_color(lv_obj_get_child(clear_btn, 0), kColTextDim, 0);
        lv_obj_set_style_bg_color(send_btn, kColBackBg, 0);
        lv_obj_set_style_text_color(lv_obj_get_child(send_btn, 0), kColTextDim, 0);
    }
}
}  // namespace

void BrookesiaSubPages::BuildOpenClawUi()
{
    if (openclaw_page_ != nullptr) {
        return;
    }
    openclaw_page_ = CreatePageRoot(parent_, width_, height_);
    CreateTitleLabel(openclaw_page_, Lang::Strings::OPENCLAW_TITLE, kOcTitleY);
    openclaw_back_btn_ = CreateBackButton(openclaw_page_, Lang::Strings::UI_BACK_MENU, kOcBackY);
    const int toggle_center_offset = OpenClawToggleCenterY(height_) - height_ / 2;
    openclaw_toggle_btn_ = CreateActionButton(openclaw_page_, Lang::Strings::OPENCLAW_START_CHAT, 220, kOcToggleH, 0,
                                              toggle_center_offset, kColBtnNeut, kColTextPri);
    openclaw_listen_spinner_ = lv_label_create(openclaw_page_);
    lv_obj_set_style_text_font(openclaw_listen_spinner_, LargeFont(), 0);
    lv_obj_set_style_text_color(openclaw_listen_spinner_, kColAccent, 0);
    lv_label_set_text(openclaw_listen_spinner_, "...");
    lv_obj_align(openclaw_listen_spinner_, LV_ALIGN_CENTER, 0, toggle_center_offset);
    lv_obj_add_flag(openclaw_listen_spinner_, LV_OBJ_FLAG_HIDDEN);

    openclaw_hint_label_ = lv_label_create(openclaw_page_);
    StyleBodyLabel(openclaw_hint_label_, width_ - 40);
    LayoutOpenClawSubtitle(openclaw_hint_label_, width_, height_);
    lv_obj_add_flag(openclaw_hint_label_, LV_OBJ_FLAG_HIDDEN);

    openclaw_pair_label_ = lv_label_create(openclaw_page_);
    StyleBodyLabel(openclaw_pair_label_, width_ - 32, kColAccent);
    lv_obj_align(openclaw_pair_label_, LV_ALIGN_TOP_MID, 0, kOcPairTopY);
    lv_obj_add_flag(openclaw_pair_label_, LV_OBJ_FLAG_HIDDEN);
}

void BrookesiaSubPages::UpdateOpenClawUi()
{
    if (!openclaw_page_) {
        return;
    }
    const bool listening = openclaw_mic_active_;
    if (openclaw_listen_spinner_) {
        if (listening) {
            lv_obj_clear_flag(openclaw_listen_spinner_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(openclaw_toggle_btn_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(openclaw_listen_spinner_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(openclaw_toggle_btn_, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(lv_obj_get_child(openclaw_toggle_btn_, 0), Lang::Strings::OPENCLAW_START_CHAT);
            lv_obj_set_style_bg_color(openclaw_toggle_btn_, kColBtnNeut, 0);
            lv_obj_set_style_text_color(lv_obj_get_child(openclaw_toggle_btn_, 0), kColTextPri, 0);
        }
    }
    if (openclaw_hint_label_) {
        if (openclaw_hint_.empty()) {
            lv_obj_add_flag(openclaw_hint_label_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_label_set_text(openclaw_hint_label_, openclaw_hint_.c_str());
            lv_obj_clear_flag(openclaw_hint_label_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (!listening) {
        RefreshOpenClawPairLabel(openclaw_pair_label_, openclaw_pair_code_, openclaw_connector_online_);
    } else if (openclaw_pair_label_) {
        lv_obj_add_flag(openclaw_pair_label_, LV_OBJ_FLAG_HIDDEN);
    }
}

void BrookesiaSubPages::ShowOpenClaw(bool show, bool return_to_home)
{
    if (show) {
        BuildOpenClawUi();
        DismissOthersExcept(openclaw_page_);
        openclaw_visible_ = true;
        openclaw_return_home_ = return_to_home;
        openclaw_mic_active_ = false;
        openclaw_hint_.clear();
        UpdateOpenClawUi();
    } else {
        // Page lifetime owns the OpenClaw conversation. Stop it before changing
        // visibility/route; ToggleChatState after route="none" was ignored.
        auto& app = Application::GetInstance();
        const DeviceState state = app.GetDeviceState();
        if (state == kDeviceStateListening || state == kDeviceStateSpeaking ||
            state == kDeviceStateConnecting || openclaw_mic_active_) {
            app.SwitchToIdle();
            ESP_LOGI(TAG, "openclaw page exit -> conversation cancelled");
        }
        openclaw_visible_ = false;
        openclaw_mic_active_ = false;
        openclaw_hint_.clear();
        ShowPage(openclaw_page_, false);
        app.SetChatRouteMode("none");
        if (return_to_home) {
            ScheduleReturnToMainMenu(owner_);
        }
    }
}

void BrookesiaSubPages::RefreshOpenClawUi(DeviceState state)
{
    if (!openclaw_visible_) {
        return;
    }
    LayoutOpenClawSubtitle(openclaw_hint_label_, width_, height_);

    const bool listening = (state == kDeviceStateListening || state == kDeviceStateConnecting);
    const bool speaking = (state == kDeviceStateSpeaking);
    const bool in_conversation = listening || speaking || openclaw_mic_active_;
    const bool has_result = !openclaw_hint_.empty();

    if (!openclaw_connector_online_) {
        openclaw_mic_active_ = false;
        if (openclaw_listen_spinner_) {
            lv_obj_add_flag(openclaw_listen_spinner_, LV_OBJ_FLAG_HIDDEN);
        }
        if (openclaw_toggle_btn_) {
            // Keep start button visible but offline status is shown via pair label.
            lv_obj_clear_flag(openclaw_toggle_btn_, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(lv_obj_get_child(openclaw_toggle_btn_, 0), Lang::Strings::OPENCLAW_START_CHAT);
            lv_obj_set_style_bg_color(openclaw_toggle_btn_, kColBtnNeut, 0);
        }
        if (openclaw_hint_label_) {
            lv_obj_add_flag(openclaw_hint_label_, LV_OBJ_FLAG_HIDDEN);
        }
        RefreshOpenClawPairLabel(openclaw_pair_label_, openclaw_pair_code_, openclaw_connector_online_);
        return;
    }

    openclaw_mic_active_ = in_conversation && !has_result;

    if (has_result) {
        if (openclaw_pair_label_) {
            lv_obj_add_flag(openclaw_pair_label_, LV_OBJ_FLAG_HIDDEN);
        }
        if (openclaw_listen_spinner_) {
            lv_obj_add_flag(openclaw_listen_spinner_, LV_OBJ_FLAG_HIDDEN);
        }
        if (openclaw_toggle_btn_) {
            lv_obj_clear_flag(openclaw_toggle_btn_, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(lv_obj_get_child(openclaw_toggle_btn_, 0), Lang::Strings::OPENCLAW_START_CHAT);
            lv_obj_set_style_bg_color(openclaw_toggle_btn_, kColBtnNeut, 0);
            lv_obj_set_style_text_color(lv_obj_get_child(openclaw_toggle_btn_, 0), kColTextPri, 0);
        }
        if (openclaw_hint_label_) {
            lv_label_set_text(openclaw_hint_label_, openclaw_hint_.c_str());
            lv_obj_clear_flag(openclaw_hint_label_, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }

    if (in_conversation) {
        if (openclaw_pair_label_) {
            lv_obj_add_flag(openclaw_pair_label_, LV_OBJ_FLAG_HIDDEN);
        }
        if (openclaw_hint_label_) {
            lv_obj_add_flag(openclaw_hint_label_, LV_OBJ_FLAG_HIDDEN);
        }
        UpdateOpenClawUi();
        return;
    }

    if (openclaw_hint_label_) {
        lv_obj_add_flag(openclaw_hint_label_, LV_OBJ_FLAG_HIDDEN);
    }
    UpdateOpenClawUi();
}

bool BrookesiaSubPages::HandleOpenClawTouch(int sdx, int sdy, int sx, int sy, int ex, int ey)
{
    if (!openclaw_visible_) {
        return false;
    }
    if (std::abs(sdx) > 30 || std::abs(sdy) > 30) {
        return true;
    }
    const int tx = ex >= 0 ? ex : sx;
    const int ty = ey >= 0 ? ey : sy;
    if (HitRect(tx, ty, width_ / 2, kOcBackY + kOcBackH / 2, 240, kOcBackH + 20)) {
        ShowOpenClaw(false, true);
        return true;
    }

    const int toggle_cy = OpenClawToggleCenterY(height_);
    if (HitRect(tx, ty, width_ / 2, toggle_cy, 220, kOcToggleH + 16)) {
        auto& app = Application::GetInstance();
        const DeviceState st = app.GetDeviceState();
        if (st == kDeviceStateListening || st == kDeviceStateConnecting) {
            openclaw_mic_active_ = false;
            openclaw_hint_.clear();
            UpdateOpenClawUi();
            app.ToggleChatState();
            return true;
        }
        if (st == kDeviceStateSpeaking) {
            openclaw_hint_.clear();
            app.ToggleChatState();
            return true;
        }
        if (!openclaw_connector_online_) {
            const char* toast = Lang::Strings::OPENCLAW_STATUS_CONNECTOR_OFF;
            if (owner_ != nullptr) {
                owner_->ShowNotification(toast != nullptr ? toast : "请在电脑启动 Connector", 3500);
            }
            UpdateOpenClawUi();
            return true;
        }
        openclaw_mic_active_ = true;
        openclaw_hint_.clear();
        UpdateOpenClawUi();
        app.SendChatRouteUpdate();
        app.ToggleChatState();
        return true;
    }
    return true;
}

void BrookesiaSubPages::SetOpenClawBridgeStatus(bool connector_online, const char* pair_code)
{
    openclaw_connector_online_ = connector_online;
    openclaw_pair_code_.clear();
    if (pair_code != nullptr && pair_code[0] != '\0' && !connector_online) {
        openclaw_pair_code_ = pair_code;
    }
    if (openclaw_visible_) {
        UpdateOpenClawUi();
    }
    if (telnet_visible_) {
        RefreshTelnetPairLabel(telnet_pair_label_, openclaw_pair_code_, openclaw_connector_online_);
    }
}

void BrookesiaSubPages::SetOpenClawAssistantHint(const char* content)
{
    if (content == nullptr || content[0] == '\0') {
        return;
    }
    openclaw_hint_ = emote::SanitizeSubtitleForDisplay(content);
    if (!openclaw_visible_) {
        return;
    }
    RefreshOpenClawUi(Application::GetInstance().GetDeviceState());
}

// ---------------------------------------------------------------------------
// Telnet dictation
// ---------------------------------------------------------------------------

void BrookesiaSubPages::BuildTelnetUi()
{
    if (telnet_page_ != nullptr) {
        return;
    }
    telnet_page_ = CreatePageRoot(parent_, width_, height_);
    CreateTitleLabel(telnet_page_, Lang::Strings::TELNET_DICTATION_TITLE, kTdTitleY);
    telnet_back_btn_ = CreateBackButton(telnet_page_, Lang::Strings::UI_BACK_MENU, kTdBackY);
    const int action_center_offset = TelnetDictationActionCenterY(height_) - height_ / 2;
    telnet_toggle_btn_ = CreateActionButton(telnet_page_, Lang::Strings::TELNET_START_XMIT, 220, kTdToggleH, 0,
                                            action_center_offset, kColAccent, kColBg);
    telnet_listen_spinner_ = lv_label_create(telnet_page_);
    lv_obj_set_style_text_font(telnet_listen_spinner_, LargeFont(), 0);
    lv_obj_set_style_text_color(telnet_listen_spinner_, kColAccent, 0);
    lv_label_set_text(telnet_listen_spinner_, "...");
    lv_obj_align(telnet_listen_spinner_, LV_ALIGN_CENTER, 0, action_center_offset);
    lv_obj_add_flag(telnet_listen_spinner_, LV_OBJ_FLAG_HIDDEN);

    telnet_clear_btn_ = CreateActionButton(telnet_page_, Lang::Strings::TELNET_CLEAR, TelnetBtnW(), kTdBtnH, 0, 0,
                                           kColBtnNeut, kColTextPri);
    telnet_send_btn_ = CreateActionButton(telnet_page_, Lang::Strings::TELNET_SEND, TelnetBtnW(), kTdBtnH, 0, 0,
                                          kColAccent, kColBg);
    LayoutTelnetBottomButtons(telnet_clear_btn_, telnet_send_btn_, width_, height_);

    telnet_pair_label_ = lv_label_create(telnet_page_);
    StyleBodyLabel(telnet_pair_label_, width_ - 32, kColAccent);
    lv_obj_align(telnet_pair_label_, LV_ALIGN_TOP_MID, 0, 100);
    lv_obj_add_flag(telnet_pair_label_, LV_OBJ_FLAG_HIDDEN);
}

void BrookesiaSubPages::UpdateTelnetUi()
{
    if (!telnet_page_) {
        return;
    }
    LayoutTelnetAction(telnet_toggle_btn_, telnet_listen_spinner_, height_);
    LayoutTelnetBottomButtons(telnet_clear_btn_, telnet_send_btn_, width_, height_);

    if (telnet_listening_) {
        lv_obj_add_flag(telnet_toggle_btn_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(telnet_listen_spinner_, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_clear_flag(telnet_toggle_btn_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(telnet_listen_spinner_, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(lv_obj_get_child(telnet_toggle_btn_, 0), Lang::Strings::TELNET_START_XMIT);
        lv_obj_set_style_bg_color(telnet_toggle_btn_, kColAccent, 0);
        lv_obj_set_style_text_color(lv_obj_get_child(telnet_toggle_btn_, 0), kColBg, 0);
    }

    lv_obj_clear_flag(telnet_clear_btn_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(telnet_send_btn_, LV_OBJ_FLAG_HIDDEN);
    ApplyTelnetBottomButtonStyle(telnet_clear_btn_, telnet_send_btn_,
                                 telnet_listening_ || telnet_has_content_);
}

void BrookesiaSubPages::ShowTelnet(bool show, bool return_to_home)
{
    if (show) {
        BuildTelnetUi();
        DismissOthersExcept(telnet_page_);
        telnet_visible_ = true;
        telnet_return_home_ = return_to_home;
        telnet_listening_ = false;
        telnet_has_content_ = false;
        DictationForwardSetPcDisplayMode("both");
        UpdateTelnetUi();
        RefreshTelnetPairLabel(telnet_pair_label_, openclaw_pair_code_, openclaw_connector_online_);
    } else {
        const bool was_listening = telnet_listening_;
        telnet_visible_ = false;
        telnet_listening_ = false;
        telnet_has_content_ = false;
        ShowPage(telnet_page_, false);
#if defined(CONFIG_DICTATION_RELAY_VIA_CLOUD) && CONFIG_DICTATION_RELAY_VIA_CLOUD
        Application::GetInstance().SendDictationConnectorSubtitleSession(false);
#endif
        Application::GetInstance().EndDictationHold(was_listening);
        DictationForwardSetEnabled(false);
        Application::GetInstance().SetChatRouteMode("none");
        if (return_to_home) {
            ScheduleReturnToMainMenu(owner_);
        }
    }
}

void BrookesiaSubPages::RefreshTelnetUi(DeviceState state)
{
    if (!telnet_visible_) {
        return;
    }
    const bool transmitting = (state == kDeviceStateListening || state == kDeviceStateConnecting);
    telnet_listening_ = transmitting;
    UpdateTelnetUi();
}

bool BrookesiaSubPages::HandleTelnetTouch(int sdx, int sdy, int sx, int sy, int ex, int ey)
{
    if (!telnet_visible_) {
        return false;
    }
    const int tx = ex >= 0 ? ex : sx;
    const int ty = ey >= 0 ? ey : sy;
    if (std::abs(sdx) > 30 || std::abs(sdy) > 30) {
        return true;
    }

    if (HitRect(tx, ty, width_ / 2, kTdBackY + kTdBackH / 2, 240, kTdBackH + 24)) {
        ShowTelnet(false, true);
        return true;
    }

    const int action_cy = TelnetDictationActionCenterY(height_);
    int clear_cx = 0;
    int send_cx = 0;
    int btn_row_cy = 0;
    TelnetDictationBtnCenters(width_, height_, &clear_cx, &send_cx, &btn_row_cy);

    const int btn_hit_w = TelnetBtnW() + 28;
    const int btn_hit_h = kTdBtnH + 28;

    if (HitRect(tx, ty, clear_cx, btn_row_cy, btn_hit_w, btn_hit_h)) {
        if (telnet_listening_ || telnet_has_content_) {
            telnet_has_content_ = false;
            Application::GetInstance().ClearDictationConnectorState();
            UpdateTelnetUi();
        }
        return true;
    }

    if (HitRect(tx, ty, send_cx, btn_row_cy, btn_hit_w, btn_hit_h)) {
        if (telnet_listening_) {
#if defined(CONFIG_DICTATION_RELAY_VIA_CLOUD) && CONFIG_DICTATION_RELAY_VIA_CLOUD
            Application::GetInstance().SendDictationConnectorEnter();
#endif
        }
        return true;
    }

    if (!telnet_listening_) {
        if (HitRect(tx, ty, width_ / 2, action_cy, 220, kTdToggleH + 16)) {
            auto& app = Application::GetInstance();
            const DeviceState st = app.GetDeviceState();
            if (st == kDeviceStateConnecting || st == kDeviceStateListening) {
                return true;
            }
#if defined(CONFIG_DICTATION_RELAY_VIA_CLOUD) && CONFIG_DICTATION_RELAY_VIA_CLOUD
            if (!openclaw_connector_online_) {
                const char* toast = Lang::Strings::OPENCLAW_STATUS_CONNECTOR_OFF;
                if (owner_ != nullptr) {
                    owner_->ShowNotification(toast != nullptr ? toast : "请在电脑启动 Connector", 3500);
                }
                RefreshTelnetPairLabel(telnet_pair_label_, openclaw_pair_code_, openclaw_connector_online_);
                return true;
            }
#endif
            app.BeginDictationHold();
            telnet_listening_ = true;
            UpdateTelnetUi();
            return true;
        }
        return true;
    }

    if (HitRect(tx, ty, width_ / 2, action_cy, kTdListenHitW, kTdListenHitH)) {
        auto& app = Application::GetInstance();
        if (app.GetDeviceState() != kDeviceStateListening) {
            return true;
        }
        telnet_has_content_ = true;
        app.EndDictationHold(false);
        telnet_listening_ = false;
        UpdateTelnetUi();
        return true;
    }

    return true;
}

// ---------------------------------------------------------------------------
// Intimacy
// ---------------------------------------------------------------------------

void BrookesiaSubPages::BuildIntimacyUi()
{
    if (intimacy_page_ != nullptr) {
        return;
    }
    intimacy_page_ = CreatePageRoot(parent_, width_, height_);
    CreateTitleLabel(intimacy_page_, Lang::Strings::PET_STATUS_TITLE, 20);
    intimacy_back_btn_ = CreateBackButton(intimacy_page_, Lang::Strings::UI_BACK_MENU, 62);

    /* Pull content toward center to avoid round bezel clipping. */
    constexpr int kHInset = 48;
    constexpr int kIconSize = 33;
    constexpr int kIconTitleGap = 12;
    const int icon_x = kHInset;
    const int title_x = kHInset + kIconSize + kIconTitleGap;
    const int bar_w = width_ - 2 * kHInset;

    static const char* kRowTitles[] = {Lang::Strings::PET_ROW_INTIMACY, Lang::Strings::PET_ROW_MOOD,
                                       Lang::Strings::PET_ROW_VITALITY};
    /* Keep icon asset names consistent with Emote UI so we can reuse the same mmap icon pack. */
    static const char* kRowIconNames[] = {"eat", "emotion", "power"};
    for (int i = 0; i < 3; ++i) {
        const int y = 120 + i * 72;
        intimacy_row_icons_[i] = lv_img_create(intimacy_page_);
        lv_obj_set_size(intimacy_row_icons_[i], kIconSize, kIconSize);
        lv_obj_align(intimacy_row_icons_[i], LV_ALIGN_TOP_LEFT, icon_x, y + 2);
        lv_obj_add_flag(intimacy_row_icons_[i], LV_OBJ_FLAG_HIDDEN);
        intimacy_row_icon_ready_[i] = false;

        intimacy_title_labels_[i] = lv_label_create(intimacy_page_);
        lv_obj_set_style_text_color(intimacy_title_labels_[i], kColTextDim, 0);
        lv_obj_set_style_text_font(intimacy_title_labels_[i], TextFont(), 0);
        lv_label_set_text(intimacy_title_labels_[i], kRowTitles[i]);
        lv_obj_align(intimacy_title_labels_[i], LV_ALIGN_TOP_LEFT, title_x, y);

        intimacy_pct_labels_[i] = lv_label_create(intimacy_page_);
        lv_obj_set_style_text_color(intimacy_pct_labels_[i], kColAccent, 0);
        lv_obj_set_style_text_font(intimacy_pct_labels_[i], TextFont(), 0);
        lv_label_set_text(intimacy_pct_labels_[i], "0%");
        lv_obj_align(intimacy_pct_labels_[i], LV_ALIGN_TOP_RIGHT, -kHInset, y);

        intimacy_bars_[i] = lv_bar_create(intimacy_page_);
        lv_obj_set_size(intimacy_bars_[i], bar_w, 12);
        lv_obj_align(intimacy_bars_[i], LV_ALIGN_TOP_MID, 0, y + 28);
        lv_bar_set_range(intimacy_bars_[i], 0, 100);
        lv_obj_set_style_bg_color(intimacy_bars_[i], kColBtnNeut, LV_PART_MAIN);
        lv_obj_set_style_bg_color(intimacy_bars_[i], kColAccent, LV_PART_INDICATOR);

        intimacy_sub_labels_[i] = lv_label_create(intimacy_page_);
        lv_obj_set_style_text_color(intimacy_sub_labels_[i], kColTextDim, 0);
        lv_obj_set_style_text_font(intimacy_sub_labels_[i], TextFont(), 0);
        lv_label_set_text(intimacy_sub_labels_[i], "--");
        lv_obj_align(intimacy_sub_labels_[i], LV_ALIGN_TOP_LEFT, title_x, y + 44);
        /* Keep tier text in the title line (e.g., 亲密度(羁绊)), not as a separate row. */
        lv_obj_add_flag(intimacy_sub_labels_[i], LV_OBJ_FLAG_HIDDEN);

        if (owner_ != nullptr) {
            if (owner_->LoadMmapIcon(kRowIconNames[i],
                                     &intimacy_row_icon_dscs_[i],
                                     &intimacy_row_icon_bufs_[i])) {
                lv_img_set_src(intimacy_row_icons_[i], &intimacy_row_icon_dscs_[i]);
                lv_obj_clear_flag(intimacy_row_icons_[i], LV_OBJ_FLAG_HIDDEN);
                intimacy_row_icon_ready_[i] = true;
            }
        }
    }

    intimacy_updated_label_ = lv_label_create(intimacy_page_);
    StyleBodyLabel(intimacy_updated_label_, width_ - 48, kColTextDim);
    lv_obj_align(intimacy_updated_label_, LV_ALIGN_BOTTOM_MID, 0, -56);
    lv_obj_add_flag(intimacy_updated_label_, LV_OBJ_FLAG_HIDDEN);

    intimacy_device_label_ = lv_label_create(intimacy_page_);
    StyleBodyLabel(intimacy_device_label_, width_ - 48, kColTextDim);
    lv_obj_align(intimacy_device_label_, LV_ALIGN_BOTTOM_MID, 0, -24);
    lv_obj_add_flag(intimacy_device_label_, LV_OBJ_FLAG_HIDDEN);
}

void BrookesiaSubPages::LoadIntimacyFromNvs()
{
    Settings s("ui", false);
    intimacy_value_ = s.GetInt("intimacy", 0);
    intimacy_tier_ = s.GetString("intimacy_tier", "");
    intimacy_updated_at_ = s.GetString("intimacy_ts", "");
    pet_emotion_show_ = s.GetInt("pet_em_show", 0);
    pet_emotion_tier_ = s.GetString("pet_em_tier", "");
    pet_vitality_ = s.GetInt("pet_vitality", 0);
    pet_device_id_ = s.GetString("pet_device_id", "");
}

void BrookesiaSubPages::RefreshIntimacyUi()
{
    if (!intimacy_page_) {
        return;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%d%%", std::clamp(intimacy_value_, 0, 100));
    lv_label_set_text(intimacy_pct_labels_[0], buf);
    lv_bar_set_value(intimacy_bars_[0], std::clamp(intimacy_value_, 0, 100), LV_ANIM_OFF);
    if (intimacy_title_labels_[0]) {
        if (!intimacy_tier_.empty()) {
            char tbuf[96];
            std::snprintf(tbuf, sizeof(tbuf), "%s(%s)", Lang::Strings::PET_ROW_INTIMACY,
                          TranslatePetTier(intimacy_tier_));
            lv_label_set_text(intimacy_title_labels_[0], tbuf);
        } else {
            lv_label_set_text(intimacy_title_labels_[0], Lang::Strings::PET_ROW_INTIMACY);
        }
    }

    const int emo_pct = std::clamp(pet_emotion_show_, 0, 100);
    std::snprintf(buf, sizeof(buf), "%d%%", emo_pct);
    lv_label_set_text(intimacy_pct_labels_[1], buf);
    lv_bar_set_value(intimacy_bars_[1], emo_pct, LV_ANIM_OFF);
    if (intimacy_title_labels_[1]) {
        if (!pet_emotion_tier_.empty()) {
            char tbuf[96];
            std::snprintf(tbuf, sizeof(tbuf), "%s(%s)", Lang::Strings::PET_ROW_MOOD,
                          TranslatePetTier(pet_emotion_tier_));
            lv_label_set_text(intimacy_title_labels_[1], tbuf);
        } else {
            lv_label_set_text(intimacy_title_labels_[1], Lang::Strings::PET_ROW_MOOD);
        }
    }

    const int vit_pct = std::clamp(pet_vitality_, 0, 100);
    std::snprintf(buf, sizeof(buf), "%d%%", vit_pct);
    lv_label_set_text(intimacy_pct_labels_[2], buf);
    lv_bar_set_value(intimacy_bars_[2], vit_pct, LV_ANIM_OFF);
    if (intimacy_title_labels_[2]) {
        lv_label_set_text(intimacy_title_labels_[2], Lang::Strings::PET_ROW_VITALITY);
    }

    /* Hide sub-labels; tiers are rendered in titles. */
    for (auto* lbl : intimacy_sub_labels_) {
        if (lbl) {
            lv_label_set_text(lbl, "");
            lv_obj_add_flag(lbl, LV_OBJ_FLAG_HIDDEN);
        }
    }

    /* Brookesia pet status page should not show debug/meta text at the bottom
     * (timestamp / device id). Keep labels hidden by default. */
    if (intimacy_updated_label_) {
        lv_label_set_text(intimacy_updated_label_, "");
        lv_obj_add_flag(intimacy_updated_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (intimacy_device_label_) {
        lv_label_set_text(intimacy_device_label_, "");
        lv_obj_add_flag(intimacy_device_label_, LV_OBJ_FLAG_HIDDEN);
    }

    for (size_t i = 0; i < intimacy_row_icons_.size(); ++i) {
        if (intimacy_row_icons_[i] != nullptr) {
            if (intimacy_row_icon_ready_[i]) {
                lv_obj_clear_flag(intimacy_row_icons_[i], LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(intimacy_row_icons_[i], LV_OBJ_FLAG_HIDDEN);
            }
        }
    }
}

void BrookesiaSubPages::ShowIntimacy(bool show)
{
    if (show) {
        BuildIntimacyUi();
        DismissOthersExcept(intimacy_page_);
        intimacy_visible_ = true;
        RefreshIntimacyUi();
    } else {
        intimacy_visible_ = false;
        ShowPage(intimacy_page_, false);
    }
}

void BrookesiaSubPages::SetIntimacy(int value)
{
    intimacy_value_ = value;
    Settings s("ui", true);
    s.SetInt("intimacy", value);
    RefreshIntimacyUi();
}

void BrookesiaSubPages::SetIntimacyTier(const char* tier)
{
    intimacy_tier_ = tier ? tier : "";
    Settings s("ui", true);
    s.SetString("intimacy_tier", intimacy_tier_);
    RefreshIntimacyUi();
}

void BrookesiaSubPages::SetIntimacyUpdatedAt(const char* iso_time)
{
    intimacy_updated_at_ = iso_time ? iso_time : "";
    Settings s("ui", true);
    s.SetString("intimacy_ts", intimacy_updated_at_);
    RefreshIntimacyUi();
}

void BrookesiaSubPages::SetPetEmotion(int show, const char* tier)
{
    pet_emotion_show_ = show;
    pet_emotion_tier_ = tier ? tier : "";
    Settings s("ui", true);
    s.SetInt("pet_em_show", show);
    s.SetString("pet_em_tier", pet_emotion_tier_);
    RefreshIntimacyUi();
}

void BrookesiaSubPages::SetPetVitality(int value)
{
    pet_vitality_ = value;
    Settings s("ui", true);
    s.SetInt("pet_vitality", value);
    RefreshIntimacyUi();
}

void BrookesiaSubPages::SetPetDeviceId(const char* device_id)
{
    pet_device_id_ = device_id ? device_id : "";
    Settings s("ui", true);
    s.SetString("pet_device_id", pet_device_id_);
    RefreshIntimacyUi();
}

bool BrookesiaSubPages::HandleIntimacyTouch(int sdx, int sdy, int sx, int sy, int ex, int ey)
{
    if (!intimacy_visible_) {
        return false;
    }
    const int tx = ex >= 0 ? ex : sx;
    const int ty = ey >= 0 ? ey : sy;
    if (HitRect(tx, ty, width_ / 2, 78, 220, 50)) {
        ScheduleReturnToMainMenu(owner_);
    }
    return true;
}

}  // namespace vocat
