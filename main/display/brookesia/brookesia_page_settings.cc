#include "brookesia_subpages.h"

#include "brookesia_display.h"
#include "brookesia_font.h"
#include "brookesia_page_common.h"

#include "application.h"
#include "assets/lang_config.h"
#include "audio/audio_codec.h"
#include "backlight.h"
#include "board.h"
#include "device_state.h"
#include "dual_network_board.h"
#include "settings.h"
#include "system_info.h"
#include "wifi_board.h"

#include <esp_app_desc.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

#include <esp_log.h>
#include <ssid_manager.h>
#include <wifi_manager.h>

#include "boards/esp-vocat/esp_vocat_settings.h"

namespace vocat {

using namespace brookesia_ui;

namespace {
enum SettingsSubPage {
    kSubNone = 0,
    kSubWifi,
    kSubWifiDetail,
    kSubVolume,
    kSubBrightness,
    kSubLanguage,
    kSubAbout,
};

constexpr int kSetRowW = 280;
constexpr int kSetRowH = 62;
constexpr int kSetRowGap = 10;
constexpr int kSetTitleY = 16;
constexpr int kSetBackY = 62;
constexpr int kSetListTopY = 118;
constexpr int kSetRowCount = 12;

constexpr int kTapSlopPx = 18;
constexpr int kVerticalDragPx = 22;
constexpr int kDragStartPx = 10;

int SettingsContentHeight()
{
    return kSetRowCount * kSetRowH + (kSetRowCount - 1) * kSetRowGap;
}

std::string GetSavedWifiSsid()
{
    const auto& ssid_list = SsidManager::GetInstance().GetSsidList();
    if (ssid_list.empty()) {
        return {};
    }
    return ssid_list.front().ssid;
}

std::string ExtractJsonStringField(const std::string& json, const char* key)
{
    const std::string pattern = std::string("\"") + key + "\":\"";
    const size_t pos = json.find(pattern);
    if (pos == std::string::npos) {
        return {};
    }
    const size_t start = pos + pattern.size();
    const size_t end = json.find('"', start);
    if (end == std::string::npos || end <= start) {
        return {};
    }
    return json.substr(start, end - start);
}

void SetSettingsRowLabelValue(lv_obj_t* label, const char* title, const char* value)
{
    if (label == nullptr) {
        return;
    }
    char buf[128];
    if (value != nullptr && value[0] != '\0') {
        std::snprintf(buf, sizeof(buf), "%s\n%s", title, value);
    } else {
        std::snprintf(buf, sizeof(buf), "%s", title);
    }
    lv_label_set_text(label, buf);
}

void SetSettingsRowVisible(lv_obj_t* btn, bool visible)
{
    if (btn == nullptr) {
        return;
    }
    if (visible) {
        lv_obj_clear_flag(btn, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(btn, LV_OBJ_FLAG_HIDDEN);
    }
}

void SetSettingsRowActive(lv_obj_t* btn, lv_obj_t* label, bool active)
{
    if (btn == nullptr) {
        return;
    }
    lv_obj_set_style_bg_color(btn, active ? kColAccent : kColBtnNeut, 0);
    if (label != nullptr) {
        lv_obj_set_style_text_color(label, active ? kColBg : kColTextPri, 0);
    }
}


void UpdateSettingsBackLabel(lv_obj_t* back_btn, bool subpage)
{
    if (back_btn == nullptr) {
        return;
    }
    lv_obj_t* label = lv_obj_get_child(back_btn, 0);
    if (label != nullptr) {
        lv_label_set_text(label, subpage ? Lang::Strings::UI_BACK : Lang::Strings::UI_BACK_MENU);
    }
}

}  // namespace

void BrookesiaSubPages::SettingsBackClickEvent(lv_event_t* e)
{
    auto* self = static_cast<BrookesiaSubPages*>(lv_event_get_user_data(e));
    if (self == nullptr) {
        return;
    }
    if (!self->HandleSettingsBackTap()) {
        ScheduleReturnToMainMenu(self->owner_);
    }
}

void BrookesiaSubPages::SettingsSubBackClickEvent(lv_event_t* e)
{
    auto* self = static_cast<BrookesiaSubPages*>(lv_event_get_user_data(e));
    if (self != nullptr) {
        self->OnSettingsSubBackClicked();
    }
}

void BrookesiaSubPages::SettingsRowClickEvent(lv_event_t* e)
{
    auto* self = static_cast<BrookesiaSubPages*>(lv_event_get_user_data(e));
    lv_obj_t* btn = static_cast<lv_obj_t*>(lv_event_get_target(e));
    if (self == nullptr || btn == nullptr) {
        return;
    }
    const int row = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(btn)));
    self->OnSettingsRowClicked(row);
}

void BrookesiaSubPages::ResetSettingsTouchGesture()
{
    settings_touch_start_x_ = -1;
    settings_touch_start_y_ = -1;
    settings_scroll_anchor_y_ = -1;
    settings_touch_dragging_ = false;
    settings_touch_suppress_click_ = false;
    settings_slider_dragging_ = false;
}

void BrookesiaSubPages::ResetSettingsListScroll()
{
    if (settings_list_ != nullptr) {
        lv_obj_scroll_to_y(settings_list_, 0, LV_ANIM_OFF);
    }
}

void BrookesiaSubPages::ClampSettingsScroll()
{
    if (settings_list_ == nullptr) {
        return;
    }
    const int view_h = lv_obj_get_height(settings_list_);
    const int max_scroll = std::max(0, SettingsContentHeight() - view_h);
    int scroll_y = lv_obj_get_scroll_y(settings_list_);
    scroll_y = std::max(0, std::min(max_scroll, scroll_y));
    lv_obj_scroll_to_y(settings_list_, scroll_y, LV_ANIM_OFF);
}

void BrookesiaSubPages::BuildSettingsUi()
{
    if (settings_page_ != nullptr) {
        return;
    }
    settings_page_ = CreatePageRoot(parent_, width_, height_);
    settings_title_ = CreateTitleLabel(settings_page_, Lang::Strings::SETTINGS_TITLE, kSetTitleY);
    settings_back_btn_ = CreateBackButton(settings_page_, Lang::Strings::UI_BACK_MENU, kSetBackY);
    lv_obj_add_event_cb(settings_back_btn_, BrookesiaSubPages::SettingsBackClickEvent, LV_EVENT_CLICKED, this);

    settings_list_ = lv_obj_create(settings_page_);
    lv_obj_remove_style_all(settings_list_);
    lv_obj_set_pos(settings_list_, (width_ - kSetRowW) / 2, kSetListTopY);
    lv_obj_set_size(settings_list_, kSetRowW, height_ - kSetListTopY - 12);
    lv_obj_set_style_bg_opa(settings_list_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(settings_list_, 0, 0);
    lv_obj_add_flag(settings_list_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(settings_list_, LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_remove_flag(settings_list_, LV_OBJ_FLAG_SCROLL_ELASTIC);
    lv_obj_set_scroll_dir(settings_list_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(settings_list_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_flex_flow(settings_list_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(settings_list_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(settings_list_, kSetRowGap, 0);
    lv_obj_set_style_pad_all(settings_list_, 0, 0);

    for (int i = 0; i < static_cast<int>(settings_row_labels_.size()); ++i) {
        lv_obj_t* btn = lv_button_create(settings_list_);
        settings_row_btns_[i] = btn;
        lv_obj_set_user_data(btn, reinterpret_cast<void*>(static_cast<intptr_t>(i)));
        lv_obj_add_event_cb(btn, BrookesiaSubPages::SettingsRowClickEvent, LV_EVENT_CLICKED, this);
        lv_obj_clear_flag(btn, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(btn, kSetRowW, kSetRowH);
        lv_obj_set_style_bg_color(btn, kColBtnNeut, 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(btn, 12, 0);
        lv_obj_set_style_border_width(btn, 0, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);

        lv_obj_t* label = lv_label_create(btn);
        lv_obj_set_width(label, kSetRowW - 16);
        lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_font(label, TextFont(), 0);
        lv_obj_set_style_text_color(label, kColTextPri, 0);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(label, "-");
        lv_obj_center(label);
        settings_row_labels_[i] = label;
    }

    settings_sub_panel_ = lv_obj_create(settings_page_);
    lv_obj_remove_style_all(settings_sub_panel_);
    lv_obj_set_size(settings_sub_panel_, width_, height_);
    lv_obj_set_style_bg_color(settings_sub_panel_, kColBg, 0);
    lv_obj_set_style_bg_opa(settings_sub_panel_, LV_OPA_COVER, 0);
    lv_obj_add_flag(settings_sub_panel_, LV_OBJ_FLAG_HIDDEN);

    settings_sub_title_ = CreateTitleLabel(settings_sub_panel_, "", kSetTitleY);
    settings_sub_back_btn_ = CreateBackButton(settings_sub_panel_, Lang::Strings::UI_BACK, kSetBackY);
    lv_obj_add_event_cb(settings_sub_back_btn_, BrookesiaSubPages::SettingsSubBackClickEvent, LV_EVENT_CLICKED, this);

    settings_slider_value_label_ = lv_label_create(settings_sub_panel_);
    StyleBodyLabel(settings_slider_value_label_, 260, kColTextPri);
    lv_obj_set_style_text_align(settings_slider_value_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(settings_slider_value_label_, "");
    lv_obj_align(settings_slider_value_label_, LV_ALIGN_CENTER, 0, -36);
    lv_obj_add_flag(settings_slider_value_label_, LV_OBJ_FLAG_HIDDEN);

    settings_volume_slider_ = lv_slider_create(settings_sub_panel_);
    lv_obj_set_width(settings_volume_slider_, 220);
    lv_obj_align(settings_volume_slider_, LV_ALIGN_CENTER, 0, 12);
    lv_slider_set_range(settings_volume_slider_, 0, 100);
    lv_obj_add_flag(settings_volume_slider_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(settings_volume_slider_, LV_OBJ_FLAG_CLICKABLE);

    settings_brightness_slider_ = lv_slider_create(settings_sub_panel_);
    lv_obj_set_width(settings_brightness_slider_, 220);
    lv_obj_align(settings_brightness_slider_, LV_ALIGN_CENTER, 0, 12);
    lv_slider_set_range(settings_brightness_slider_, 1, 100);
    lv_obj_add_flag(settings_brightness_slider_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(settings_brightness_slider_, LV_OBJ_FLAG_CLICKABLE);
}

void BrookesiaSubPages::SetSettingsSliderValueVisible(bool visible)
{
    if (settings_slider_value_label_ == nullptr) {
        return;
    }
    if (visible) {
        lv_obj_clear_flag(settings_slider_value_label_, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(settings_slider_value_label_, LV_OBJ_FLAG_HIDDEN);
    }
}

void BrookesiaSubPages::UpdateSettingsSliderValueLabel(int value, bool volume)
{
    if (settings_slider_value_label_ == nullptr) {
        return;
    }
    char buf[48];
    if (volume) {
        std::snprintf(buf, sizeof(buf), Lang::Strings::SETTINGS_CURRENT_VOLUME_FMT, value);
    } else {
        std::snprintf(buf, sizeof(buf), Lang::Strings::SETTINGS_CURRENT_BRIGHTNESS_FMT, value);
    }
    lv_label_set_text(settings_slider_value_label_, buf);
}

bool BrookesiaSubPages::ApplySettingsSliderFromTouch(int x, int y, bool force)
{
    lv_obj_t* slider = nullptr;
    bool volume = false;
    if (settings_sub_page_ == kSubVolume) {
        slider = settings_volume_slider_;
        volume = true;
    } else if (settings_sub_page_ == kSubBrightness) {
        slider = settings_brightness_slider_;
    }
    if (slider == nullptr) {
        return false;
    }

    lv_area_t area;
    lv_obj_get_coords(slider, &area);
    constexpr int kPadY = 36;
    if (!force && !settings_slider_dragging_) {
        if (y < area.y1 - kPadY || y > area.y2 + kPadY || x < area.x1 - 16 || x > area.x2 + 16) {
            return false;
        }
    }

    const int w = std::max(1, static_cast<int>(area.x2 - area.x1 + 1));
    const int min_v = lv_slider_get_min_value(slider);
    const int max_v = lv_slider_get_max_value(slider);
    int rel = x - area.x1;
    if (rel < 0) {
        rel = 0;
    } else if (rel > w) {
        rel = w;
    }
    const int value = min_v + (rel * (max_v - min_v) + w / 2) / w;
    lv_slider_set_value(slider, value, LV_ANIM_OFF);
    UpdateSettingsSliderValueLabel(value, volume);
    settings_slider_dragging_ = true;

    if (volume) {
        if (auto* codec = Board::GetInstance().GetAudioCodec(); codec != nullptr) {
            codec->SetOutputVolumeTransient(value);
        }
    } else if (auto* bl = Board::GetInstance().GetBacklight(); bl != nullptr) {
        bl->SetBrightness(static_cast<uint8_t>(value), false);
    }
    return true;
}

void BrookesiaSubPages::OnSettingsRowClicked(int row)
{
    if (row < 0 || row >= kSetRowCount) {
        return;
    }

    if (settings_sub_page_ == kSubLanguage) {
        static const char* kLocales[] = {"zh-CN", "en-US", "ru-RU"};
        if (row < 3 && std::strcmp(Lang::GetCode(), kLocales[row]) != 0) {
            Lang::SetLocaleAndRestart(kLocales[row]);
        }
        return;
    }

    if (settings_sub_page_ == kSubWifiDetail) {
        auto* dual_board = dynamic_cast<DualNetworkBoard*>(&Board::GetInstance());
        if (dual_board == nullptr) {
            return;
        }
        if (row == 0) {
            const std::string saved_ssid = GetSavedWifiSsid();
            if (!saved_ssid.empty() || dual_board->GetNetworkType() == NetworkType::WIFI) {
                dual_board->SetNetworkType(NetworkType::WIFI);
            } else {
                Board::GetInstance().GetDisplay()->ShowNotification(Lang::Strings::SETTINGS_NO_WIFI_SAVED_NOTIFY);
            }
        } else if (row == 1) {
            dual_board->EnterWifiConfigMode();
        }
        return;
    }

    if (settings_sub_page_ == kSubWifi) {
        auto* dual_board = dynamic_cast<DualNetworkBoard*>(&Board::GetInstance());
        if (dual_board == nullptr) {
            return;
        }
        if (row == 0) {
            settings_sub_page_ = kSubWifiDetail;
            RefreshSettingsUi();
        } else if (row == 1) {
            if (dual_board->IsMl307Available()) {
                dual_board->SetNetworkType(NetworkType::ML307);
            } else {
                Board::GetInstance().GetDisplay()->ShowNotification(Lang::Strings::SETTINGS_NO_4G_NOTIFY);
            }
        }
        return;
    }

    if (settings_sub_page_ == kSubAbout) {
        return;
    }


    switch (row) {
    case 0:
        Application::GetInstance().SetVocatRealtimeChatEnabled(!EspVocatRealtimeChatEnabled());
        break;
    case 1:
        Application::GetInstance().SetVocatDoaEnabled(!EspVocatDoaEnabled());
        break;
    case 2:
        settings_sub_page_ = kSubWifi;
        RefreshSettingsUi();
        break;
    case 3:
        settings_sub_page_ = kSubVolume;
        settings_slider_dragging_ = false;
        lv_label_set_text(settings_sub_title_, Lang::Strings::SETTINGS_VOLUME_PAGE_TITLE);
        lv_obj_clear_flag(settings_volume_slider_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(settings_brightness_slider_, LV_OBJ_FLAG_HIDDEN);
        {
            int vol = 0;
            if (auto codec = Board::GetInstance().GetAudioCodec()) {
                vol = std::clamp(codec->output_volume(), 0, 100);
                lv_slider_set_value(settings_volume_slider_, vol, LV_ANIM_OFF);
            }
            UpdateSettingsSliderValueLabel(vol, true);
        }
        SetSettingsSliderValueVisible(true);
        ShowPage(settings_sub_panel_, true);
        break;
    case 4: {
        bool sleep_mode = true;
        {
            Settings s("wifi", false);
            sleep_mode = s.GetBool("sleep_mode", true);
        }
        {
            Settings s("wifi", true);
            s.SetBool("sleep_mode", !sleep_mode);
        }
        break;
    }
    case 5: {
        settings_sub_page_ = kSubBrightness;
        settings_slider_dragging_ = false;
        lv_label_set_text(settings_sub_title_, Lang::Strings::SETTINGS_BRIGHTNESS_PAGE_TITLE);
        lv_obj_add_flag(settings_volume_slider_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(settings_brightness_slider_, LV_OBJ_FLAG_HIDDEN);
        int bri = 75;
        if (auto* bl = Board::GetInstance().GetBacklight()) {
            bri = std::clamp(static_cast<int>(bl->brightness()), 1, 100);
            lv_slider_set_value(settings_brightness_slider_, bri, LV_ANIM_OFF);
        }
        UpdateSettingsSliderValueLabel(bri, false);
        SetSettingsSliderValueVisible(true);
        ShowPage(settings_sub_panel_, true);
        break;
    }
    case 6: {
        EspVocatSetGyroEnabled(!EspVocatGyroEnabled());
        break;
    }
    case 7:
        EspVocatSetHeadTouchEnabled(!EspVocatHeadTouchEnabled());
        break;
    case 8:
        settings_sub_page_ = kSubLanguage;
        RefreshSettingsUi();
        break;
    case 9:
        settings_sub_page_ = kSubAbout;
        RefreshSettingsUi();
        break;
    case 10:
        settings_sub_page_ = kSubAbout;
        RefreshSettingsUi();
        break;
    case 11:
        settings_sub_page_ = kSubAbout;
        RefreshSettingsUi();
        break;
    default:
        break;
    }
    RefreshSettingsUi();
}

void BrookesiaSubPages::OnSettingsSubBackClicked()
{
    if (settings_sub_page_ == kSubVolume && settings_volume_slider_ != nullptr) {
        const int vol = lv_slider_get_value(settings_volume_slider_);
        Application::GetInstance().Schedule([vol]() {
            if (auto* codec = Board::GetInstance().GetAudioCodec(); codec != nullptr) {
                codec->SetOutputVolume(vol);
            }
        });
    } else if (settings_sub_page_ == kSubBrightness && settings_brightness_slider_ != nullptr) {
        const int bri = lv_slider_get_value(settings_brightness_slider_);
        if (auto* bl = Board::GetInstance().GetBacklight(); bl != nullptr) {
            bl->SetBrightness(static_cast<uint8_t>(bri), true);
        }
    }
    settings_sub_page_ = kSubNone;
    settings_slider_dragging_ = false;
    SetSettingsSliderValueVisible(false);
    lv_obj_add_flag(settings_volume_slider_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(settings_brightness_slider_, LV_OBJ_FLAG_HIDDEN);
    ShowPage(settings_sub_panel_, false);
    RefreshSettingsUi();
}

void BrookesiaSubPages::RefreshSettingsUi()
{
    for (int i = 0; i < kSetRowCount; ++i) {
        SetSettingsRowVisible(settings_row_btns_[i], true);
        SetSettingsRowActive(settings_row_btns_[i], settings_row_labels_[i], false);
    }

    const bool sub_list = settings_sub_page_ == kSubWifi || settings_sub_page_ == kSubWifiDetail ||
                          settings_sub_page_ == kSubLanguage || settings_sub_page_ == kSubAbout
                          ;
    UpdateSettingsBackLabel(settings_back_btn_, sub_list);

    if (sub_list) {
        ResetSettingsListScroll();
    }

    if (settings_sub_page_ == kSubLanguage) {
        lv_label_set_text(settings_title_, Lang::Strings::SETTINGS_LANG_PAGE_TITLE);
        for (int i = 0; i < kSetRowCount; ++i) {
            SetSettingsRowVisible(settings_row_btns_[i], i < 3);
        }
        const char* code = Lang::GetCode();
        lv_label_set_text(settings_row_labels_[0], Lang::Strings::SETTINGS_LANG_ZH);
        lv_label_set_text(settings_row_labels_[1], Lang::Strings::SETTINGS_LANG_EN);
        lv_label_set_text(settings_row_labels_[2], Lang::Strings::SETTINGS_LANG_RU);
        SetSettingsRowActive(settings_row_btns_[0], settings_row_labels_[0], std::strcmp(code, "zh-CN") == 0);
        SetSettingsRowActive(settings_row_btns_[1], settings_row_labels_[1], std::strcmp(code, "en-US") == 0);
        SetSettingsRowActive(settings_row_btns_[2], settings_row_labels_[2], std::strcmp(code, "ru-RU") == 0);
        return;
    }

    if (settings_sub_page_ == kSubWifiDetail) {
        auto* dual_board = dynamic_cast<DualNetworkBoard*>(&Board::GetInstance());
        const NetworkType current_network = dual_board != nullptr ? dual_board->GetNetworkType() : NetworkType::WIFI;
        const std::string saved_ssid = GetSavedWifiSsid();
        lv_label_set_text(settings_title_, Lang::Strings::SETTINGS_WIFI_PAGE_TITLE);
        for (int i = 0; i < kSetRowCount; ++i) {
            SetSettingsRowVisible(settings_row_btns_[i], i < 2);
        }
        if (current_network == NetworkType::WIFI) {
            std::string ssid = WifiManager::GetInstance().GetSsid();
            if (ssid.empty()) {
                ssid = saved_ssid.empty() ? Lang::Strings::SETTINGS_NOT_CONNECTED : saved_ssid;
            }
            char buf[128];
            std::snprintf(buf, sizeof(buf), Lang::Strings::SETTINGS_CURRENT_NETWORK_FMT, ssid.c_str());
            lv_label_set_text(settings_row_labels_[0], buf);
        } else if (!saved_ssid.empty()) {
            char buf[128];
            std::snprintf(buf, sizeof(buf), Lang::Strings::SETTINGS_SAVED_NETWORK_FMT, saved_ssid.c_str());
            lv_label_set_text(settings_row_labels_[0], buf);
        } else {
            lv_label_set_text(settings_row_labels_[0], Lang::Strings::SETTINGS_NO_SAVED_WIFI);
        }
        lv_label_set_text(settings_row_labels_[1], Lang::Strings::SETTINGS_RECONFIG_WIFI);
        return;
    }

    if (settings_sub_page_ == kSubWifi) {
        auto* dual_board = dynamic_cast<DualNetworkBoard*>(&Board::GetInstance());
        const bool ml307_available = dual_board != nullptr && dual_board->IsMl307Available();
        const NetworkType current_network = dual_board != nullptr ? dual_board->GetNetworkType() : NetworkType::WIFI;
        lv_label_set_text(settings_title_, Lang::Strings::SETTINGS_NETWORK_PAGE_TITLE);
        for (int i = 0; i < kSetRowCount; ++i) {
            SetSettingsRowVisible(settings_row_btns_[i], i < 2);
        }
        lv_label_set_text(settings_row_labels_[0], Lang::Strings::SETTINGS_WIFI_LABEL);
        lv_label_set_text(settings_row_labels_[1], Lang::Strings::SETTINGS_4G_LABEL);
        SetSettingsRowActive(settings_row_btns_[0], settings_row_labels_[0], current_network == NetworkType::WIFI);
        SetSettingsRowActive(settings_row_btns_[1], settings_row_labels_[1],
                             ml307_available && current_network == NetworkType::ML307);
        if (!ml307_available) {
            lv_obj_set_style_bg_color(settings_row_btns_[1], lv_color_hex(0x171A20), 0);
            lv_obj_set_style_text_color(settings_row_labels_[1], kColTextDim, 0);
        }
        return;
    }

    if (settings_sub_page_ == kSubAbout) {
        lv_label_set_text(settings_title_, Lang::Strings::SETTINGS_ABOUT_PAGE_TITLE);
        for (int i = 0; i < kSetRowCount; ++i) {
            SetSettingsRowVisible(settings_row_btns_[i], i < 7);
        }

#if CONFIG_BOARD_TYPE_CYBER_VOCAT
        const std::string hw_text = "cyber-vocat v2.1";
#else
        const std::string hw_text = "esp-vocat v2.0";
#endif
        const char* fw_ver = Lang::Strings::SETTINGS_UNKNOWN;
        if (const esp_app_desc_t* app_desc = esp_app_get_description();
            app_desc != nullptr && app_desc->version[0] != '\0') {
            fw_ver = app_desc->version;
        }
        std::string fw_text = fw_ver;
        if (fw_text != Lang::Strings::SETTINGS_UNKNOWN) {
            if (!fw_text.empty() && fw_text[0] != 'v' && fw_text[0] != 'V') {
                fw_text.insert(0, "v");
            }
#if CONFIG_BOARD_TYPE_CYBER_VOCAT
            fw_text.insert(0, "cyber-vocat ");
#else
            fw_text.insert(0, "esp-vocat ");
#endif
        }

        std::string module_text = Lang::Strings::SETTINGS_NONE;
        std::string card_text = Lang::Strings::SETTINGS_NONE;
        if (auto* dual_board = dynamic_cast<DualNetworkBoard*>(&Board::GetInstance());
            dual_board != nullptr) {
            const std::string ml307_info_json = dual_board->GetMl307InfoJson();
            const std::string rev = ExtractJsonStringField(ml307_info_json, "revision");
            const std::string card = ExtractJsonStringField(ml307_info_json, "iccid");
            if (!rev.empty()) {
                module_text = rev;
            }
            if (!card.empty()) {
                card_text = card;
            }
        }

        const std::string mac_text = SystemInfo::GetMacAddress();
        SetSettingsRowLabelValue(settings_row_labels_[0], Lang::Strings::SETTINGS_HW_VERSION, hw_text.c_str());
        SetSettingsRowLabelValue(settings_row_labels_[1], Lang::Strings::SETTINGS_FW_VERSION, fw_text.c_str());
        SetSettingsRowLabelValue(settings_row_labels_[2], Lang::Strings::SETTINGS_CHIP, "ESP32-S3");
        SetSettingsRowLabelValue(settings_row_labels_[3], Lang::Strings::SETTINGS_MAC, mac_text.c_str());
        SetSettingsRowLabelValue(settings_row_labels_[4], Lang::Strings::SETTINGS_4G_MODULE, module_text.c_str());
        SetSettingsRowLabelValue(settings_row_labels_[5], Lang::Strings::SETTINGS_ICCID, card_text.c_str());
        SetSettingsRowLabelValue(settings_row_labels_[6], Lang::Strings::SETTINGS_LICENSE,
                                 Lang::Strings::SETTINGS_AUTH_VALUE);
        return;
    }


    lv_label_set_text(settings_title_, Lang::Strings::SETTINGS_TITLE);
    lv_label_set_text(settings_row_labels_[0],
                      EspVocatRealtimeChatEnabled() ? Lang::Strings::SETTINGS_REALTIME_ON
                                                    : Lang::Strings::SETTINGS_REALTIME_OFF);
    lv_label_set_text(settings_row_labels_[1],
                      EspVocatDoaEnabled() ? Lang::Strings::SETTINGS_DOA_ON : Lang::Strings::SETTINGS_DOA_OFF);
    lv_label_set_text(settings_row_labels_[2], Lang::Strings::SETTINGS_NETWORK);
    lv_label_set_text(settings_row_labels_[3], Lang::Strings::SETTINGS_VOLUME_SETTING);
    {
        bool sleep_mode = true;
        {
            Settings s("wifi", false);
            sleep_mode = s.GetBool("sleep_mode", true);
        }
        lv_label_set_text(settings_row_labels_[4],
                          sleep_mode ? Lang::Strings::SETTINGS_POWER_ON : Lang::Strings::SETTINGS_POWER_OFF);
    }
    if (auto* bl = Board::GetInstance().GetBacklight()) {
        char buf[48];
        std::snprintf(buf, sizeof(buf), Lang::Strings::SETTINGS_BRIGHTNESS_FMT, bl->brightness());
        lv_label_set_text(settings_row_labels_[5], buf);
    }
    lv_label_set_text(settings_row_labels_[6],
                      EspVocatGyroEnabled() ? Lang::Strings::SETTINGS_GYRO_ON : Lang::Strings::SETTINGS_GYRO_OFF);
    lv_label_set_text(settings_row_labels_[7],
                      EspVocatHeadTouchEnabled() ? Lang::Strings::SETTINGS_HEAD_ON : Lang::Strings::SETTINGS_HEAD_OFF);
    lv_label_set_text(settings_row_labels_[8], Lang::Strings::SETTINGS_LANGUAGE);
    lv_label_set_text(settings_row_labels_[9], Lang::Strings::SETTINGS_ABOUT);
    SetSettingsRowVisible(settings_row_btns_[10], false);
    SetSettingsRowVisible(settings_row_btns_[11], false);
    if (settings_list_ != nullptr) {
        lv_obj_invalidate(settings_list_);
    }
}

void BrookesiaSubPages::ShowSettings(bool show)
{
    if (show) {
        BuildSettingsUi();
        DismissOthersExcept(settings_page_);
        settings_visible_ = true;
        settings_sub_page_ = kSubNone;
        ResetSettingsTouchGesture();
        ShowPage(settings_sub_panel_, false);
        if (settings_list_ != nullptr) {
            lv_obj_scroll_to_y(settings_list_, 0, LV_ANIM_OFF);
        }
        RefreshSettingsUi();
    } else {
        settings_visible_ = false;
        settings_sub_page_ = kSubNone;
        ResetSettingsTouchGesture();
        ShowPage(settings_sub_panel_, false);
        ShowPage(settings_page_, false);
    }
}

bool BrookesiaSubPages::HandleSettingsBackTap()
{
    if (settings_sub_page_ == kSubWifiDetail) {
        settings_sub_page_ = kSubWifi;
        RefreshSettingsUi();
        return true;
    }
    if (settings_sub_page_ != kSubNone) {
        settings_sub_page_ = kSubNone;
        settings_slider_dragging_ = false;
        SetSettingsSliderValueVisible(false);
        lv_obj_add_flag(settings_volume_slider_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(settings_brightness_slider_, LV_OBJ_FLAG_HIDDEN);
        ShowPage(settings_sub_panel_, false);
        RefreshSettingsUi();
        return true;
    }
    return false;
}

void BrookesiaSubPages::HandleSettingsPress(int x, int y)
{
    if (!settings_visible_) {
        return;
    }
    settings_touch_start_x_ = x;
    settings_touch_start_y_ = y;
    settings_scroll_anchor_y_ = y;
    settings_touch_dragging_ = false;
    settings_touch_suppress_click_ = false;
    settings_slider_dragging_ = false;
    if (settings_sub_page_ == kSubVolume || settings_sub_page_ == kSubBrightness) {
        ApplySettingsSliderFromTouch(x, y, false);
    }
}

bool BrookesiaSubPages::HandleSettingsRelease(int sdx, int sdy, int sx, int sy, int ex, int ey)
{
    if (!settings_visible_) {
        return false;
    }

    const int tx = ex >= 0 ? ex : sx;
    const int ty = ey >= 0 ? ey : sy;
    const int adx = sdx >= 0 ? sdx : -sdx;
    const int ady = sdy >= 0 ? sdy : -sdy;
    const bool vertical_swipe = ady >= kVerticalDragPx && ady > adx;
    // Decide tap vs. scroll purely from the net start->end displacement rather
    // than a latched drag flag. A brief jitter while pressing (common near the
    // round screen's bottom edge) used to permanently mark the gesture as a
    // drag and swallow the click; now, as long as the finger lifts close to
    // where it landed, it still counts as a tap.
    const bool tap_candidate = adx <= kTapSlopPx && ady <= kTapSlopPx && !vertical_swipe;

    if (settings_sub_page_ == kSubVolume || settings_sub_page_ == kSubBrightness) {
        if (tap_candidate && TriggerLvObjClick(settings_sub_back_btn_, tx, ty)) {
            ResetSettingsTouchGesture();
            return true;
        }
        if (settings_slider_dragging_ || ApplySettingsSliderFromTouch(tx, ty, settings_slider_dragging_)) {
            if (settings_sub_page_ == kSubVolume && settings_volume_slider_) {
                const int vol = lv_slider_get_value(settings_volume_slider_);
                Application::GetInstance().Schedule([vol]() {
                    if (auto* codec = Board::GetInstance().GetAudioCodec(); codec != nullptr) {
                        codec->SetOutputVolume(vol);
                    }
                });
            } else if (settings_sub_page_ == kSubBrightness && settings_brightness_slider_) {
                const int bri = lv_slider_get_value(settings_brightness_slider_);
                if (auto* bl = Board::GetInstance().GetBacklight(); bl != nullptr) {
                    bl->SetBrightness(static_cast<uint8_t>(bri), true);
                }
            }
        }
        ResetSettingsTouchGesture();
        return true;
    }

    if (!tap_candidate) {
        if (settings_list_ != nullptr) {
            lv_obj_scroll_to_y(settings_list_, lv_obj_get_scroll_y(settings_list_), LV_ANIM_OFF);
            ClampSettingsScroll();
        }
        ResetSettingsTouchGesture();
        return true;
    }

    if (TriggerLvObjClick(settings_back_btn_, tx, ty)) {
        ResetSettingsTouchGesture();
        return true;
    }
    for (int i = 0; i < kSetRowCount; ++i) {
        if (HitLvObj(settings_row_btns_[i], tx, ty)) {
            OnSettingsRowClicked(i);
            ResetSettingsTouchGesture();
            return true;
        }
    }
    ResetSettingsTouchGesture();
    return true;
}

bool BrookesiaSubPages::HandleSettingsHold(int x, int y)
{
    if (!settings_visible_) {
        return false;
    }
    if (settings_sub_page_ == kSubVolume || settings_sub_page_ == kSubBrightness) {
        return ApplySettingsSliderFromTouch(x, y, settings_slider_dragging_);
    }
    if (settings_touch_start_x_ < 0 || settings_touch_start_y_ < 0) {
        settings_touch_start_x_ = x;
        settings_touch_start_y_ = y;
    }
    if (settings_scroll_anchor_y_ < 0) {
        settings_scroll_anchor_y_ = y;
        return true;
    }

    const int total_dx = x - settings_touch_start_x_;
    const int total_dy = y - settings_touch_start_y_;
    const int total_adx = total_dx >= 0 ? total_dx : -total_dx;
    const int total_ady = total_dy >= 0 ? total_dy : -total_dy;
    if (!settings_touch_dragging_) {
        if (total_ady < kDragStartPx || total_ady <= total_adx) {
            return true;
        }
        settings_touch_dragging_ = true;
        settings_touch_suppress_click_ = true;
    }

    if (settings_list_ != nullptr) {
        const int dy = y - settings_scroll_anchor_y_;
        settings_scroll_anchor_y_ = y;
        if (dy != 0) {
            lv_obj_scroll_by(settings_list_, 0, dy, LV_ANIM_OFF);
            ClampSettingsScroll();
        }
    }
    return true;
}

}  // namespace vocat
