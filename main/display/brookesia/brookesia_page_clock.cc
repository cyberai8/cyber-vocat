#include "brookesia_subpages.h"

#include "brookesia_display.h"
#include "brookesia_page_common.h"

#include "alarm_pcm_player.h"
#include "alarm_icon.h"
#include "application.h"
#include "assets/lang_config.h"
#include "settings.h"

#include <algorithm>
#include <cstdio>
#include <ctime>

#include <esp_log.h>

namespace vocat {

using namespace brookesia_ui;

namespace {
constexpr const char* kNvsNamespace = "clock";
constexpr const char* kNvsKeyAlarms = "alarms";
constexpr int kMaxAlarms = 16;

std::string SerializeAlarms(const std::vector<VocatUiDisplay::AlarmItem>& alarms)
{
    std::string out;
    for (size_t i = 0; i < alarms.size(); ++i) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%u:%u:%u", alarms[i].weekday_mask, alarms[i].hour, alarms[i].minute);
        if (i > 0) {
            out += ',';
        }
        out += buf;
    }
    return out;
}

std::vector<VocatUiDisplay::AlarmItem> DeserializeAlarms(const std::string& raw, int max_count)
{
    std::vector<VocatUiDisplay::AlarmItem> out;
    size_t pos = 0;
    while (pos < raw.size() && static_cast<int>(out.size()) < max_count) {
        const size_t end = raw.find(',', pos);
        const std::string token = raw.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        unsigned mask = 0;
        unsigned hour = 0;
        unsigned minute = 0;
        if (std::sscanf(token.c_str(), "%u:%u:%u", &mask, &hour, &minute) == 3) {
            VocatUiDisplay::AlarmItem item;
            item.weekday_mask = static_cast<uint8_t>(mask);
            item.hour = static_cast<uint8_t>(hour);
            item.minute = static_cast<uint8_t>(minute);
            out.push_back(item);
        }
        if (end == std::string::npos) {
            break;
        }
        pos = end + 1;
    }
    return out;
}

const char* WeekdayShort(int idx)
{
    static const char* kDays[] = {
        Lang::Strings::CLOCK_WD_MON_SHORT, Lang::Strings::CLOCK_WD_TUE_SHORT,
        Lang::Strings::CLOCK_WD_WED_SHORT, Lang::Strings::CLOCK_WD_THU_SHORT,
        Lang::Strings::CLOCK_WD_FRI_SHORT, Lang::Strings::CLOCK_WD_SAT_SHORT,
        Lang::Strings::CLOCK_WD_SUN_SHORT,
    };
    if (idx < 0 || idx > 6) {
        return kDays[0];
    }
    return kDays[idx];
}
}  // namespace

void BrookesiaSubPages::BuildClockUi()
{
    if (clock_page_ != nullptr) {
        return;
    }
    clock_page_ = CreatePageRoot(parent_, width_, height_);
    CreateTitleLabel(clock_page_, Lang::Strings::CLOCK_TITLE, 20);
    clock_back_btn_ = CreateBackButton(clock_page_, Lang::Strings::UI_BACK_MENU, 70);

    for (int i = 0; i < 4; ++i) {
        clock_row_btns_[i] = lv_button_create(clock_page_);
        lv_obj_set_size(clock_row_btns_[i], width_ - 48, 40);
        lv_obj_set_style_bg_color(clock_row_btns_[i], kColBtnNeut, 0);
        lv_obj_set_style_radius(clock_row_btns_[i], 8, 0);
        lv_obj_align(clock_row_btns_[i], LV_ALIGN_TOP_MID, 0, 116 + i * 48);
        lv_obj_t* label = lv_label_create(clock_row_btns_[i]);
        lv_obj_set_style_text_font(label, TextFont(), 0);
        lv_obj_set_style_text_color(label, kColTextPri, 0);
        lv_label_set_text(label, "--:--");
        lv_obj_center(label);
    }

    clock_add_btn_ = CreateActionButton(clock_page_, Lang::Strings::CLOCK_ADD, 200, 48, 0,
                                        height_ / 2 - 22, kColAccent, kColBg);

    clock_create_panel_ = lv_obj_create(clock_page_);
    lv_obj_remove_style_all(clock_create_panel_);
    lv_obj_set_size(clock_create_panel_, width_, height_);
    lv_obj_set_style_bg_color(clock_create_panel_, kColBg, 0);
    lv_obj_set_style_bg_opa(clock_create_panel_, LV_OPA_COVER, 0);
    lv_obj_add_flag(clock_create_panel_, LV_OBJ_FLAG_HIDDEN);
    CreateTitleLabel(clock_create_panel_, Lang::Strings::CLOCK_CREATE_TITLE, 20);

    for (int i = 0; i < 7; ++i) {
        clock_weekday_btns_[i] = lv_button_create(clock_create_panel_);
        lv_obj_set_size(clock_weekday_btns_[i], 36, 36);
        lv_obj_align(clock_weekday_btns_[i], LV_ALIGN_TOP_MID, (i - 3) * 42, 84);
        lv_obj_t* label = lv_label_create(clock_weekday_btns_[i]);
        lv_obj_set_style_text_font(label, TextFont(), 0);
        lv_label_set_text(label, WeekdayShort(i));
        lv_obj_center(label);
    }

    // Time picker as a 3-row wheel: hour column on the left, minute column on
    // the right, and a bright colon in the middle. clock_picker_cols_[0]=hour,
    // [1]=minute, [2]=":".
    constexpr int kClkPickerMidY = 20;
    constexpr int kClkPickerPreviewDy = 38;
    const int col_x[2] = {-60, 60};
    for (int c = 0; c < 2; ++c) {
        clock_picker_top_[c] = lv_label_create(clock_create_panel_);
        lv_obj_set_style_text_font(clock_picker_top_[c], DigitFont(), 0);
        lv_obj_set_style_text_color(clock_picker_top_[c], kColTextDim, 0);
        lv_obj_set_style_opa(clock_picker_top_[c], LV_OPA_40, 0);
        lv_obj_align(clock_picker_top_[c], LV_ALIGN_CENTER, col_x[c], kClkPickerMidY - kClkPickerPreviewDy);

        clock_picker_cols_[c] = lv_label_create(clock_create_panel_);
        lv_obj_set_style_text_font(clock_picker_cols_[c], DigitFont(), 0);
        lv_obj_set_style_text_color(clock_picker_cols_[c], kColTextPri, 0);
        lv_obj_align(clock_picker_cols_[c], LV_ALIGN_CENTER, col_x[c], kClkPickerMidY);

        clock_picker_bottom_[c] = lv_label_create(clock_create_panel_);
        lv_obj_set_style_text_font(clock_picker_bottom_[c], DigitFont(), 0);
        lv_obj_set_style_text_color(clock_picker_bottom_[c], kColTextDim, 0);
        lv_obj_set_style_opa(clock_picker_bottom_[c], LV_OPA_40, 0);
        lv_obj_align(clock_picker_bottom_[c], LV_ALIGN_CENTER, col_x[c], kClkPickerMidY + kClkPickerPreviewDy);
    }
    clock_picker_cols_[2] = lv_label_create(clock_create_panel_);
    lv_obj_set_style_text_font(clock_picker_cols_[2], DigitFont(), 0);
    lv_obj_set_style_text_color(clock_picker_cols_[2], kColTextPri, 0);
    lv_obj_align(clock_picker_cols_[2], LV_ALIGN_CENTER, 0, kClkPickerMidY);

    /* Center-align dy was 138 (~y318), then 108 (~y288); nudge further from round bottom. */
    constexpr int kClkCreateBtnDy = 92; // button center ~y272
    clock_cancel_btn_ = CreateActionButton(clock_create_panel_, Lang::Strings::UI_CANCEL, 78, 41, -90, kClkCreateBtnDy,
                                           kColBtnNeut, kColTextPri);
    clock_delete_btn_ = CreateActionButton(clock_create_panel_, Lang::Strings::UI_DELETE, 78, 41, 0, kClkCreateBtnDy,
                                           kColDanger, kColTextPri);
    clock_confirm_btn_ = CreateActionButton(clock_create_panel_, Lang::Strings::UI_OK, 78, 41, 90, kClkCreateBtnDy,
                                            kColAccent, kColBg);

    alarm_ring_page_ = lv_obj_create(parent_);
    lv_obj_remove_style_all(alarm_ring_page_);
    lv_obj_set_size(alarm_ring_page_, width_, height_);
    lv_obj_set_style_bg_color(alarm_ring_page_, lv_color_hex(0x2A0A0A), 0);
    lv_obj_set_style_bg_opa(alarm_ring_page_, LV_OPA_COVER, 0);
    lv_obj_add_flag(alarm_ring_page_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(alarm_ring_page_, LV_OBJ_FLAG_SCROLLABLE);

    alarm_ring_icon_ = lv_image_create(alarm_ring_page_);
    lv_image_set_src(alarm_ring_icon_, &alarm_icon);
    lv_obj_align(alarm_ring_icon_, LV_ALIGN_TOP_MID, 0, 34);

    CreateTitleLabel(alarm_ring_page_, Lang::Strings::CLOCK_ALARM_RING, 160);
    alarm_ring_time_label_ = lv_label_create(alarm_ring_page_);
    lv_obj_set_style_text_font(alarm_ring_time_label_, DigitFont(), 0);
    lv_obj_set_style_text_color(alarm_ring_time_label_, kColAccent, 0);
    lv_label_set_text(alarm_ring_time_label_, "00:00");
    lv_obj_align(alarm_ring_time_label_, LV_ALIGN_CENTER, 0, 38);
    alarm_ring_stop_btn_ = CreateActionButton(alarm_ring_page_, Lang::Strings::UI_STOP, 200, 48, 0, 124, kColDanger,
                                              kColTextPri);
    lv_obj_add_flag(alarm_ring_stop_btn_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(alarm_ring_stop_btn_, BrookesiaSubPages::AlarmStopClickEvent, LV_EVENT_CLICKED, this);

    const esp_timer_create_args_t check_args = {
        .callback = &BrookesiaSubPages::OnAlarmCheckTick,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "alarm_chk",
        .skip_unhandled_events = true,
    };
    esp_timer_create(&check_args, &alarm_check_timer_);

    const esp_timer_create_args_t ring_args = {
        .callback = &BrookesiaSubPages::OnAlarmRingTick,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "alarm_ring",
        .skip_unhandled_events = true,
    };
    esp_timer_create(&ring_args, &alarm_ring_timer_);
}

void BrookesiaSubPages::SaveAlarmsToNvs()
{
    Settings s(kNvsNamespace, true);
    s.SetString(kNvsKeyAlarms, SerializeAlarms(alarms_));
}

void BrookesiaSubPages::LoadAlarmsFromNvs()
{
    Settings s(kNvsNamespace, false);
    alarms_ = DeserializeAlarms(s.GetString(kNvsKeyAlarms, ""), kMaxAlarms);
    alarm_last_fired_keys_.assign(alarms_.size(), -1);
}

void BrookesiaSubPages::RefreshClockListUi()
{
    if (!clock_page_) {
        return;
    }
    char buf[64];
    for (int i = 0; i < 4; ++i) {
        lv_obj_t* label = lv_obj_get_child(clock_row_btns_[i], 0);
        if (static_cast<size_t>(i) >= alarms_.size()) {
            lv_label_set_text(label, "--:--");
            lv_obj_add_flag(clock_row_btns_[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_clear_flag(clock_row_btns_[i], LV_OBJ_FLAG_HIDDEN);
        const auto& a = alarms_[static_cast<size_t>(i)];
        std::snprintf(buf, sizeof(buf), "%02u:%02u", a.hour, a.minute);
        lv_label_set_text(label, buf);
    }
}

void BrookesiaSubPages::ShowClockCreateOverlay(bool show)
{
    clock_create_visible_ = show;
    if (clock_create_panel_) {
        ShowPage(clock_create_panel_, show);
    }
    if (show) {
        RefreshClockPickerUi();
    }
}

void BrookesiaSubPages::RefreshClockPickerUi()
{
    char buf[8];
    const int hour_max = 23;
    const int min_max = 59;
    std::snprintf(buf, sizeof(buf), "%02d", clock_picker_hour_);
    lv_label_set_text(clock_picker_cols_[0], buf);
    std::snprintf(buf, sizeof(buf), "%02d", clock_picker_minute_);
    lv_label_set_text(clock_picker_cols_[1], buf);
    lv_label_set_text(clock_picker_cols_[2], ":");

    std::snprintf(buf, sizeof(buf), "%02d", (clock_picker_hour_ - 1 + hour_max + 1) % (hour_max + 1));
    lv_label_set_text(clock_picker_top_[0], buf);
    std::snprintf(buf, sizeof(buf), "%02d", (clock_picker_hour_ + 1) % (hour_max + 1));
    lv_label_set_text(clock_picker_bottom_[0], buf);
    std::snprintf(buf, sizeof(buf), "%02d", (clock_picker_minute_ - 1 + min_max + 1) % (min_max + 1));
    lv_label_set_text(clock_picker_top_[1], buf);
    std::snprintf(buf, sizeof(buf), "%02d", (clock_picker_minute_ + 1) % (min_max + 1));
    lv_label_set_text(clock_picker_bottom_[1], buf);
    for (int i = 0; i < 7; ++i) {
        const bool on = (clock_picker_weekday_mask_ & (1 << i)) != 0;
        lv_obj_set_style_bg_color(clock_weekday_btns_[i], on ? kColAccent : kColBtnNeut, 0);
    }
}

void BrookesiaSubPages::ShowClock(bool show)
{
    if (show) {
        BuildClockUi();
        DismissOthersExcept(clock_page_);
        clock_visible_ = true;
        ShowClockCreateOverlay(false);
        RefreshClockListUi();
    } else {
        clock_visible_ = false;
        ShowClockCreateOverlay(false);
        ShowPage(clock_page_, false);
    }
}

bool BrookesiaSubPages::AddAlarm(uint8_t hour, uint8_t minute, uint8_t weekday_mask)
{
    if (hour > 23 || minute > 59) {
        return false;
    }
    if (alarms_.size() >= kMaxAlarms) {
        return false;
    }
    AlarmItem item;
    item.hour = hour;
    item.minute = minute;
    if (weekday_mask == 0) {
        time_t now = time(nullptr);
        struct tm ti {};
        localtime_r(&now, &ti);
        const int wday = (ti.tm_wday + 6) % 7;
        item.weekday_mask = static_cast<uint8_t>(1u << wday);
    } else {
        item.weekday_mask = static_cast<uint8_t>(weekday_mask & 0x7F);
    }
    alarms_.push_back(item);
    alarm_last_fired_keys_.push_back(-1);
    SaveAlarmsToNvs();
    return true;
}

size_t BrookesiaSubPages::AlarmCapacity() const
{
    return static_cast<size_t>(kMaxAlarms);
}

bool BrookesiaSubPages::AddAlarmAndShow(uint8_t hour, uint8_t minute, uint8_t weekday_mask)
{
    if (!AddAlarm(hour, minute, weekday_mask)) {
        return false;
    }
    ShowClock(true);
    RefreshClockListUi();
    return true;
}

void BrookesiaSubPages::OpenAlarmApp()
{
    ShowClock(true);
}

void BrookesiaSubPages::ShowAlarmRingOverlay(const AlarmItem& alarm)
{
    BuildClockUi();
    alarm_ringing_ = true;
    alarm_ring_elapsed_sec_ = 0;
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02u:%02u", alarm.hour, alarm.minute);
    lv_label_set_text(alarm_ring_time_label_, buf);
    lv_obj_move_foreground(alarm_ring_page_);
    ShowPage(alarm_ring_page_, true);
    if (parent_ != nullptr) {
        lv_obj_clear_flag(parent_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(parent_);
    }
    lv_obj_move_foreground(alarm_ring_page_);
    ESP_LOGI("BrookesiaPages", "alarm ring overlay shown: %s", buf);
    if (alarm_ring_timer_) {
        esp_timer_stop(alarm_ring_timer_);
        esp_timer_start_periodic(alarm_ring_timer_,
                                 static_cast<uint64_t>(kAlarmRingRepeatSec) * 1000000ULL);
    }
}

void BrookesiaSubPages::HideAlarmRingOverlay()
{
    ESP_LOGI("BrookesiaPages", "alarm ring overlay hidden");
    alarm_ringing_ = false;
    ShowPage(alarm_ring_page_, false);
    if (alarm_ring_timer_) {
        esp_timer_stop(alarm_ring_timer_);
    }
}

void BrookesiaSubPages::DismissAlarmRinging()
{
    HideAlarmRingOverlay();
}

void BrookesiaSubPages::AlarmStopClickEvent(lv_event_t* e)
{
    auto* self = static_cast<BrookesiaSubPages*>(lv_event_get_user_data(e));
    if (self == nullptr || self->owner_ == nullptr || !self->alarm_ringing_) {
        return;
    }
    ESP_LOGI("BrookesiaPages", "alarm stop button clicked");
    Application::GetInstance().Schedule([display = self->owner_]() {
        display->DismissAlarmRinging();
    });
}

void BrookesiaSubPages::StartAlarmScheduler()
{
    /* Alarm ring overlay + check timer live in BuildClockUi. */
    if (parent_ != nullptr) {
        BuildClockUi();
    }
    if (alarm_check_timer_) {
        esp_timer_start_periodic(alarm_check_timer_, 15ULL * 1000000ULL);
    }
}

void BrookesiaSubPages::OnAlarmCheckTick(void* arg)
{
    auto* self = static_cast<BrookesiaSubPages*>(arg);
    if (self) {
        self->AlarmCheckTick();
    }
}

void BrookesiaSubPages::OnAlarmRingTick(void* arg)
{
    auto* self = static_cast<BrookesiaSubPages*>(arg);
    if (self == nullptr || !self->alarm_ringing_) {
        return;
    }
    self->alarm_ring_elapsed_sec_ += kAlarmRingRepeatSec;
    if (self->alarm_ring_elapsed_sec_ >= kAlarmRingMaxSeconds) {
        Application::GetInstance().Schedule([self]() {
            if (self != nullptr && self->owner_ != nullptr) {
                self->owner_->DismissAlarmRinging();
            }
        });
        return;
    }
    emote::PlayAlarmClipDirect("clock");
}

void BrookesiaSubPages::TriggerAlarmOnAppTask(const AlarmItem& alarm)
{
    if (alarm_ringing_) {
        return;
    }
    const DeviceState state = Application::GetInstance().GetDeviceState();
    ESP_LOGI("BrookesiaPages", "alarm trigger: %02u:%02u state=%d", alarm.hour, alarm.minute,
             static_cast<int>(state));
    if (state == kDeviceStateSpeaking || state == kDeviceStateListening || state == kDeviceStateConnecting) {
        Application::GetInstance().SwitchToIdle();
    }
    owner_->ShowAlarmRingingFromScheduler(alarm);
    emote::PlayAlarmClipDirect("clock");
}

void BrookesiaSubPages::ShowAlarmRingingFromScheduler(const AlarmItem& alarm)
{
    ShowAlarmRingOverlay(alarm);
}

void BrookesiaSubPages::AlarmCheckTick()
{
    if (alarm_ringing_ || alarms_.empty()) {
        return;
    }
    time_t now;
    struct tm ti;
    time(&now);
    localtime_r(&now, &ti);
    const int wday = (ti.tm_wday + 6) % 7;
    const int key = ti.tm_yday * 10000 + ti.tm_hour * 100 + ti.tm_min;

    for (size_t i = 0; i < alarms_.size(); ++i) {
        const auto& a = alarms_[i];
        if (a.hour != static_cast<uint8_t>(ti.tm_hour) || a.minute != static_cast<uint8_t>(ti.tm_min)) {
            continue;
        }
        if (a.weekday_mask != 0 && (a.weekday_mask & (1 << wday)) == 0) {
            continue;
        }
        if (alarm_last_fired_keys_[i] == key) {
            continue;
        }
        alarm_last_fired_keys_[i] = key;
        ESP_LOGI("BrookesiaPages", "alarm matched: %02u:%02u mask=0x%02x", a.hour, a.minute,
                 a.weekday_mask);
        Application::GetInstance().Schedule([this, a]() {
            TriggerAlarmOnAppTask(a);
        });
        break;
    }
}

bool BrookesiaSubPages::HandleClockTouch(int sdx, int sdy, int sx, int sy, int ex, int ey)
{
    if (alarm_ringing_) {
        if (owner_ != nullptr) {
            owner_->DismissAlarmRingingLocked();
        } else {
            DismissAlarmRinging();
        }
        return true;
    }
    if (!clock_visible_) {
        return false;
    }
    const int tx = ex >= 0 ? ex : sx;
    const int ty = ey >= 0 ? ey : sy;

    if (clock_create_visible_) {
        constexpr int kClkCreateBtnDy = 92;
        constexpr int kClkCreateBtnHitW = 96;
        constexpr int kClkCreateBtnHitH = 52;
        const int btn_cy = height_ / 2 + kClkCreateBtnDy;
        if (HitRect(tx, ty, width_ / 2 - 90, btn_cy, kClkCreateBtnHitW, kClkCreateBtnHitH) ||
            TriggerLvObjClick(clock_cancel_btn_, tx, ty)) {
            ShowClockCreateOverlay(false);
            return true;
        }
        if (HitRect(tx, ty, width_ / 2 + 90, btn_cy, kClkCreateBtnHitW, kClkCreateBtnHitH) ||
            TriggerLvObjClick(clock_confirm_btn_, tx, ty)) {
            if (clock_edit_index_ >= 0 && static_cast<size_t>(clock_edit_index_) < alarms_.size()) {
                alarms_[static_cast<size_t>(clock_edit_index_)].hour = static_cast<uint8_t>(clock_picker_hour_);
                alarms_[static_cast<size_t>(clock_edit_index_)].minute = static_cast<uint8_t>(clock_picker_minute_);
                alarms_[static_cast<size_t>(clock_edit_index_)].weekday_mask = clock_picker_weekday_mask_;
            } else if (alarms_.size() < kMaxAlarms) {
                AlarmItem item;
                item.hour = static_cast<uint8_t>(clock_picker_hour_);
                item.minute = static_cast<uint8_t>(clock_picker_minute_);
                item.weekday_mask = clock_picker_weekday_mask_;
                alarms_.push_back(item);
                alarm_last_fired_keys_.push_back(-1);
            }
            SaveAlarmsToNvs();
            ShowClockCreateOverlay(false);
            RefreshClockListUi();
            return true;
        }
        if ((HitRect(tx, ty, width_ / 2, btn_cy, kClkCreateBtnHitW, kClkCreateBtnHitH) ||
             TriggerLvObjClick(clock_delete_btn_, tx, ty)) &&
            clock_edit_index_ >= 0) {
            alarms_.erase(alarms_.begin() + clock_edit_index_);
            alarm_last_fired_keys_.erase(alarm_last_fired_keys_.begin() + clock_edit_index_);
            SaveAlarmsToNvs();
            ShowClockCreateOverlay(false);
            RefreshClockListUi();
            return true;
        }
        for (int i = 0; i < 7; ++i) {
            if (HitRect(tx, ty, width_ / 2 + (i - 3) * 42, 102, 36, 36)) {
                clock_picker_weekday_mask_ ^= static_cast<uint8_t>(1 << i);
                RefreshClockPickerUi();
                return true;
            }
        }
        return true;
    }

    if (HitRect(tx, ty, width_ / 2, 89, 220, 50)) {
        ScheduleReturnToMainMenu(owner_);
        return true;
    }
    if (HitRect(tx, ty, width_ / 2, height_ - 22, 200, 56)) {
        clock_edit_index_ = -1;
        clock_picker_hour_ = 8;
        clock_picker_minute_ = 0;
        clock_picker_weekday_mask_ = 0x7F;
        ShowClockCreateOverlay(true);
        return true;
    }
    for (int i = 0; i < 4 && static_cast<size_t>(i) < alarms_.size(); ++i) {
        if (HitRect(tx, ty, width_ / 2, 136 + i * 48, width_ - 48, 40)) {
            clock_edit_index_ = i;
            clock_picker_hour_ = alarms_[static_cast<size_t>(i)].hour;
            clock_picker_minute_ = alarms_[static_cast<size_t>(i)].minute;
            clock_picker_weekday_mask_ = alarms_[static_cast<size_t>(i)].weekday_mask;
            ShowClockCreateOverlay(true);
            return true;
        }
    }
    return true;
}

void BrookesiaSubPages::HandleClockPickerDown(int x, int y)
{
    if (!clock_create_visible_) {
        return;
    }
    clock_picker_last_y_ = y;
    clock_picker_focus_ = (x < width_ / 2) ? 0 : 1;
}

bool BrookesiaSubPages::HandleClockPickerMove(int x, int y)
{
    (void)x;
    if (!clock_create_visible_ || clock_picker_last_y_ < 0) {
        return false;
    }
    const int dy = y - clock_picker_last_y_;
    if (std::abs(dy) < 6) {
        return false;
    }
    const int steps = dy / 6;
    if (steps == 0) {
        return false;
    }
    clock_picker_last_y_ = y;
    if (clock_picker_focus_ == 0) {
        clock_picker_hour_ = (clock_picker_hour_ - steps + 24) % 24;
    } else {
        clock_picker_minute_ = (clock_picker_minute_ - steps + 60) % 60;
    }
    ESP_LOGD("RingPageClock", "picker focus=%d -> %02d:%02d (steps=%d)", clock_picker_focus_,
             clock_picker_hour_, clock_picker_minute_, steps);
    RefreshClockPickerUi();
    return true;
}

}  // namespace vocat
