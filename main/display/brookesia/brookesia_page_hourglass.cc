#include "brookesia_subpages.h"

#include "brookesia_display.h"
#include "brookesia_page_common.h"

#include "alarm_pcm_player.h"
#include "application.h"
#include "assets/lang_config.h"

#include <algorithm>
#include <cstdio>

#include <esp_log.h>

namespace vocat {

using namespace brookesia_ui;

namespace {
constexpr int kHgPickerCenterY = 188;
constexpr int kHgPickerRowStep = 36;
constexpr int kHgPickerPreviewDy = 40;  // vertical gap between wheel rows
/* Center-align dy: was 150 (~y330) — too close to round-edge dead zone. */
constexpr int kHgBtnCenterY = 118;    // button center ~y298, clear of bottom chord
}  // namespace

void BrookesiaSubPages::BuildHourglassUi()
{
    if (hourglass_page_ != nullptr) {
        return;
    }
    hourglass_page_ = CreatePageRoot(parent_, width_, height_, lv_color_hex(0x020712));
    hourglass_title_ = CreateTitleLabel(hourglass_page_, Lang::Strings::HG_SETUP_TITLE, 80);
    hourglass_main_label_ = lv_label_create(hourglass_page_);
    lv_obj_set_style_text_font(hourglass_main_label_, DigitFont(), 0);
    lv_obj_set_style_text_color(hourglass_main_label_, kColTextPri, 0);
    lv_obj_align(hourglass_main_label_, LV_ALIGN_CENTER, 0, 0);

    hourglass_sub_label_ = lv_label_create(hourglass_page_);
    StyleBodyLabel(hourglass_sub_label_, width_ - 48, kColAccent);
    lv_obj_align(hourglass_sub_label_, LV_ALIGN_CENTER, 0, 56);

    const int mid_y = kHgPickerCenterY - height_ / 2;
    for (int i = 0; i < 3; ++i) {
        // Dim preview row above (previous value).
        hourglass_picker_top_[i] = lv_label_create(hourglass_page_);
        lv_obj_set_style_text_font(hourglass_picker_top_[i], DigitFont(), 0);
        lv_obj_set_style_text_color(hourglass_picker_top_[i], kColTextDim, 0);
        lv_obj_set_style_opa(hourglass_picker_top_[i], LV_OPA_40, 0);
        lv_obj_align(hourglass_picker_top_[i], LV_ALIGN_CENTER, (i - 1) * 72, mid_y - kHgPickerPreviewDy);
        lv_obj_add_flag(hourglass_picker_top_[i], LV_OBJ_FLAG_HIDDEN);

        // Bright current value in the middle.
        hourglass_picker_cols_[i] = lv_label_create(hourglass_page_);
        lv_obj_set_style_text_font(hourglass_picker_cols_[i], DigitFont(), 0);
        lv_obj_set_style_text_color(hourglass_picker_cols_[i], kColTextPri, 0);
        lv_obj_align(hourglass_picker_cols_[i], LV_ALIGN_CENTER, (i - 1) * 72, mid_y);
        lv_obj_add_flag(hourglass_picker_cols_[i], LV_OBJ_FLAG_HIDDEN);

        // Dim preview row below (next value).
        hourglass_picker_bottom_[i] = lv_label_create(hourglass_page_);
        lv_obj_set_style_text_font(hourglass_picker_bottom_[i], DigitFont(), 0);
        lv_obj_set_style_text_color(hourglass_picker_bottom_[i], kColTextDim, 0);
        lv_obj_set_style_opa(hourglass_picker_bottom_[i], LV_OPA_40, 0);
        lv_obj_align(hourglass_picker_bottom_[i], LV_ALIGN_CENTER, (i - 1) * 72, mid_y + kHgPickerPreviewDy);
        lv_obj_add_flag(hourglass_picker_bottom_[i], LV_OBJ_FLAG_HIDDEN);
    }
    for (int i = 0; i < 2; ++i) {
        hourglass_picker_seps_[i] = lv_label_create(hourglass_page_);
        lv_obj_set_style_text_font(hourglass_picker_seps_[i], DigitFont(), 0);
        lv_obj_set_style_text_color(hourglass_picker_seps_[i], kColTextPri, 0);
        lv_label_set_text(hourglass_picker_seps_[i], ":");
        lv_obj_align(hourglass_picker_seps_[i], LV_ALIGN_CENTER, (i == 0 ? -36 : 36), mid_y);
        lv_obj_add_flag(hourglass_picker_seps_[i], LV_OBJ_FLAG_HIDDEN);
    }

    hourglass_left_btn_ = CreateActionButton(hourglass_page_, Lang::Strings::UI_EXIT, 108, 48, -62, kHgBtnCenterY,
                                              kColBtnNeut, kColTextPri);
    lv_obj_add_event_cb(hourglass_left_btn_, BrookesiaSubPages::HourglassLeftClickEvent, LV_EVENT_CLICKED, this);
    hourglass_right_btn_ = CreateActionButton(hourglass_page_, Lang::Strings::UI_START, 108, 48, 62, kHgBtnCenterY,
                                              kColAccent, lv_color_hex(0x020712));
    lv_obj_add_event_cb(hourglass_right_btn_, BrookesiaSubPages::HourglassRightClickEvent, LV_EVENT_CLICKED, this);

    const esp_timer_create_args_t args = {
        .callback = &BrookesiaSubPages::OnHourglassTick,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "hg_tick",
        .skip_unhandled_events = true,
    };
    esp_timer_create(&args, &hourglass_timer_);
}

void BrookesiaSubPages::RefreshHourglassUi()
{
    if (!hourglass_page_) {
        return;
    }
    char buf[32];
    auto hide_picker = [this]() {
        for (auto* col : hourglass_picker_cols_) {
            lv_obj_add_flag(col, LV_OBJ_FLAG_HIDDEN);
        }
        for (auto* col : hourglass_picker_top_) {
            lv_obj_add_flag(col, LV_OBJ_FLAG_HIDDEN);
        }
        for (auto* col : hourglass_picker_bottom_) {
            lv_obj_add_flag(col, LV_OBJ_FLAG_HIDDEN);
        }
        for (auto* sep : hourglass_picker_seps_) {
            lv_obj_add_flag(sep, LV_OBJ_FLAG_HIDDEN);
        }
    };
    if (hourglass_finished_) {
        lv_label_set_text(hourglass_title_, Lang::Strings::HG_FINISHED);
        lv_label_set_text(hourglass_main_label_, "00:00:00");
        lv_label_set_text(hourglass_sub_label_, Lang::Strings::HG_FINISHED);
        lv_obj_clear_flag(hourglass_main_label_, LV_OBJ_FLAG_HIDDEN);
        hide_picker();
        lv_obj_clear_flag(hourglass_left_btn_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(hourglass_right_btn_, LV_OBJ_FLAG_HIDDEN);
        /* Buttons are lv_button — text lives on the child label, never set on the button itself. */
        if (lv_obj_t* left_lbl = lv_obj_get_child(hourglass_left_btn_, 0)) {
            lv_label_set_text(left_lbl, Lang::Strings::UI_EXIT);
        }
        if (lv_obj_t* right_lbl = lv_obj_get_child(hourglass_right_btn_, 0)) {
            lv_label_set_text(right_lbl, Lang::Strings::UI_START);
        }
        return;
    }

    if (hourglass_running_ || hourglass_paused_) {
        lv_label_set_text(hourglass_title_,
                          hourglass_paused_ ? Lang::Strings::HG_PAUSED : Lang::Strings::HG_TIMING);
        const int rem = std::max(0, hourglass_remaining_sec_);
        std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", rem / 3600, (rem / 60) % 60, rem % 60);
        lv_label_set_text(hourglass_main_label_, buf);
        lv_obj_clear_flag(hourglass_main_label_, LV_OBJ_FLAG_HIDDEN);
        hide_picker();
        lv_obj_clear_flag(hourglass_left_btn_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(hourglass_right_btn_, LV_OBJ_FLAG_HIDDEN);
        if (lv_obj_t* left_lbl = lv_obj_get_child(hourglass_left_btn_, 0)) {
            lv_label_set_text(left_lbl, Lang::Strings::UI_EXIT);
        }
        if (lv_obj_t* right_lbl = lv_obj_get_child(hourglass_right_btn_, 0)) {
            lv_label_set_text(right_lbl,
                              hourglass_paused_ ? Lang::Strings::UI_RESUME : Lang::Strings::UI_PAUSE);
        }
        lv_label_set_text(hourglass_sub_label_, "");
        return;
    }

    lv_label_set_text(hourglass_title_, Lang::Strings::HG_SETUP_TITLE);
    lv_obj_add_flag(hourglass_main_label_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(hourglass_sub_label_, LV_OBJ_FLAG_HIDDEN);
    for (int i = 0; i < 3; ++i) {
        const int val = (i == 0) ? hourglass_pick_h_ : (i == 1 ? hourglass_pick_m_ : hourglass_pick_s_);
        const int max_v = (i == 0) ? 23 : 59;
        const int prev_v = (val - 1 + max_v + 1) % (max_v + 1);
        const int next_v = (val + 1) % (max_v + 1);

        lv_obj_clear_flag(hourglass_picker_cols_[i], LV_OBJ_FLAG_HIDDEN);
        std::snprintf(buf, sizeof(buf), "%02d", val);
        lv_label_set_text(hourglass_picker_cols_[i], buf);

        lv_obj_clear_flag(hourglass_picker_top_[i], LV_OBJ_FLAG_HIDDEN);
        std::snprintf(buf, sizeof(buf), "%02d", prev_v);
        lv_label_set_text(hourglass_picker_top_[i], buf);

        lv_obj_clear_flag(hourglass_picker_bottom_[i], LV_OBJ_FLAG_HIDDEN);
        std::snprintf(buf, sizeof(buf), "%02d", next_v);
        lv_label_set_text(hourglass_picker_bottom_[i], buf);
    }
    for (auto* sep : hourglass_picker_seps_) {
        lv_obj_clear_flag(sep, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_clear_flag(hourglass_left_btn_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(hourglass_right_btn_, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(lv_obj_get_child(hourglass_right_btn_, 0), Lang::Strings::UI_START);
}

void BrookesiaSubPages::StartHourglassTimer()
{
    if (hourglass_timer_) {
        esp_timer_start_periodic(hourglass_timer_, 1000000);
    }
}

void BrookesiaSubPages::StopHourglassTimer()
{
    if (hourglass_timer_) {
        esp_timer_stop(hourglass_timer_);
    }
}

void BrookesiaSubPages::OnHourglassTick(void* arg)
{
    auto* self = static_cast<BrookesiaSubPages*>(arg);
    if (self == nullptr || !self->owner_->Lock(50)) {
        return;
    }
    bool play_alarm = false;
    if (self->hourglass_running_ && !self->hourglass_paused_ && self->hourglass_remaining_sec_ > 0) {
        --self->hourglass_remaining_sec_;
        if (self->hourglass_remaining_sec_ <= 0) {
            self->hourglass_running_ = false;
            self->hourglass_finished_ = true;
            self->StopHourglassTimer();
            play_alarm = true;
        }
        self->RefreshHourglassUi();
    }
    self->owner_->Unlock();
    /* PCM write is blocking — never hold the LVGL lock across it. */
    if (play_alarm) {
        emote::PlayAlarmClipDirect("Hourglass");
    }
}

void BrookesiaSubPages::ShowHourglass(bool show)
{
    if (show) {
        BuildHourglassUi();
        DismissOthersExcept(hourglass_page_);
        hourglass_visible_ = true;
        hourglass_suspended_for_ring_ = false;
        if (!hourglass_running_ && !hourglass_finished_) {
            hourglass_pick_h_ = 0;
            hourglass_pick_m_ = 3;
            hourglass_pick_s_ = 0;
        }
        RefreshHourglassUi();
    } else {
        hourglass_visible_ = false;
        hourglass_suspended_for_ring_ = false;
        hourglass_running_ = false;
        hourglass_paused_ = false;
        hourglass_finished_ = false;
        StopHourglassTimer();
        ShowPage(hourglass_page_, false);
    }
}

bool BrookesiaSubPages::StartCountdownAndShow(int duration_seconds)
{
    if (duration_seconds <= 0) {
        return false;
    }
    ShowHourglass(true);
    hourglass_last_duration_ = duration_seconds;
    hourglass_remaining_sec_ = duration_seconds;
    hourglass_running_ = true;
    hourglass_paused_ = false;
    hourglass_finished_ = false;
    StartHourglassTimer();
    RefreshHourglassUi();
    return true;
}

void BrookesiaSubPages::OpenCountdownApp()
{
    ShowHourglass(true);
}

void BrookesiaSubPages::LeaveHourglassForOtherModule()
{
    if (hourglass_running_ && !hourglass_paused_) {
        hourglass_paused_ = true;
        hourglass_suspended_for_ring_ = true;
    }
}

void BrookesiaSubPages::HourglassLeftClickEvent(lv_event_t* e)
{
    auto* self = static_cast<BrookesiaSubPages*>(lv_event_get_user_data(e));
    if (self != nullptr) {
        self->OnHourglassLeftClicked();
    }
}

void BrookesiaSubPages::HourglassRightClickEvent(lv_event_t* e)
{
    auto* self = static_cast<BrookesiaSubPages*>(lv_event_get_user_data(e));
    if (self != nullptr) {
        self->OnHourglassRightClicked();
    }
}

void BrookesiaSubPages::OnHourglassLeftClicked()
{
    ShowHourglass(false);
    ScheduleReturnToMainMenu(owner_);
}

void BrookesiaSubPages::OnHourglassRightClicked()
{
    if (hourglass_finished_) {
        hourglass_finished_ = false;
        StartCountdownAndShow(hourglass_last_duration_ > 0 ? hourglass_last_duration_ : 180);
        return;
    }
    if (hourglass_running_ || hourglass_paused_) {
        hourglass_paused_ = !hourglass_paused_;
        if (!hourglass_paused_) {
            StartHourglassTimer();
        } else {
            StopHourglassTimer();
        }
        RefreshHourglassUi();
        return;
    }
    const int total = hourglass_pick_h_ * 3600 + hourglass_pick_m_ * 60 + hourglass_pick_s_;
    if (total > 0) {
        StartCountdownAndShow(total);
    }
}

bool BrookesiaSubPages::HandleHourglassTouch(int sdx, int sdy, int sx, int sy, int ex, int ey)
{
    if (!hourglass_visible_) {
        return false;
    }
    const int tx = ex >= 0 ? ex : sx;
    const int ty = ey >= 0 ? ey : sy;
    const int adx = sdx >= 0 ? sdx : -sdx;
    const int ady = sdy >= 0 ? sdy : -sdy;
    /* Was 18 — edge touch jitter often exceeds that and drops the tap. */
    constexpr int kTapSlopPx = 36;
    const bool tap_candidate = adx <= kTapSlopPx && ady <= kTapSlopPx;

    if (tap_candidate) {
        auto hit_btn = [tx, ty](lv_obj_t* btn) -> bool {
            if (btn == nullptr || lv_obj_has_flag(btn, LV_OBJ_FLAG_HIDDEN)) {
                return false;
            }
            lv_area_t area{};
            lv_obj_get_coords(btn, &area);
            constexpr int kPad = 12;
            return tx >= area.x1 - kPad && tx <= area.x2 + kPad &&
                   ty >= area.y1 - kPad && ty <= area.y2 + kPad;
        };
        if (hit_btn(hourglass_left_btn_)) {
            OnHourglassLeftClicked();
            return true;
        }
        if (hit_btn(hourglass_right_btn_)) {
            OnHourglassRightClicked();
            return true;
        }
    }
    return true;
}

void BrookesiaSubPages::HandleHourglassPickerDown(int x, int y)
{
    if (hourglass_running_ || hourglass_finished_) {
        return;
    }
    hourglass_picker_last_y_ = y;
    if (x < width_ / 3) {
        hourglass_picker_focus_ = 0;
    } else if (x < 2 * width_ / 3) {
        hourglass_picker_focus_ = 1;
    } else {
        hourglass_picker_focus_ = 2;
    }
}

bool BrookesiaSubPages::HandleHourglassPickerMove(int x, int y)
{
    (void)x;
    if (hourglass_running_ || hourglass_finished_ || hourglass_picker_last_y_ < 0) {
        return false;
    }
    const int dy = y - hourglass_picker_last_y_;
    constexpr int kStepPx = 18; /* was 36 — easier to dial with finger */
    if (std::abs(dy) < kStepPx / 2) {
        return false;
    }
    const int steps = dy / kStepPx;
    if (steps == 0) {
        return false;
    }
    hourglass_picker_last_y_ = y;
    int* val = (hourglass_picker_focus_ == 0) ? &hourglass_pick_h_
             : (hourglass_picker_focus_ == 1 ? &hourglass_pick_m_ : &hourglass_pick_s_);
    const int max_v = (hourglass_picker_focus_ == 0) ? 23 : 59;
    *val = (*val - steps + max_v + 1) % (max_v + 1);
    ESP_LOGD("RingPageHourglass", "picker focus=%d -> %02d (steps=%d)", hourglass_picker_focus_, *val, steps);
    RefreshHourglassUi();
    return true;
}

}  // namespace vocat
