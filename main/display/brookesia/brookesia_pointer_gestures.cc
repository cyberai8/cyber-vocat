#include "brookesia_display.h"

#include "application.h"
#include "board.h"
#include "boards/common/TF_menthod.h"
#include "device_state.h"
#include "dual_network_board.h"
#include "ring_menu_modules/ring_menu_dispatcher.h"
#include "wifi_board.h"
#include "wifi_manager.h"

#include <cmath>
#include <string>

#include <esp_log.h>
#include <esp_timer.h>

#define TAG "BrookesiaTouch"

namespace vocat {

bool BrookesiaDisplay::RegisterTouch(esp_lcd_touch_handle_t touch)
{
    if (!lvgl_.RegisterTouch(touch)) {
        return false;
    }
    InstallPointerGestures();
    return true;
}

void BrookesiaDisplay::InstallPointerGestures()
{
    if (pointer_gestures_installed_) {
        return;
    }
    if (lvgl_.touch_indev == nullptr) {
        return;
    }
    /* Indev-level events cover the whole screen even when child widgets are clickable.
     * Buttons that use TriggerLvObjClick must not also emit native CLICKED (clear CLICKABLE).
     *
     * LVGL 9 only forwards PRESSED/RELEASED/CLICKED/... to indev callbacks — NOT PRESSING.
     * Drag/scroll (clock & hourglass pickers, settings) therefore needs a drag poll timer. */
    lv_indev_add_event_cb(lvgl_.touch_indev, &BrookesiaDisplay::OnRootPointerEvent, LV_EVENT_PRESSED, this);
    lv_indev_add_event_cb(lvgl_.touch_indev, &BrookesiaDisplay::OnRootPointerEvent, LV_EVENT_RELEASED, this);
    if (root_screen_ != nullptr) {
        lv_obj_add_flag(root_screen_, LV_OBJ_FLAG_CLICKABLE);
    }
    if (pointer_drag_timer_ == nullptr) {
        pointer_drag_timer_ = lv_timer_create(&BrookesiaDisplay::OnPointerDragTimer, 16, this);
        if (pointer_drag_timer_ != nullptr) {
            lv_timer_pause(pointer_drag_timer_);
        }
    }
    pointer_gestures_installed_ = true;
    ESP_LOGI(TAG, "Pointer gestures installed on touch indev (drag poll)");
}

void BrookesiaDisplay::OnPointerDragTimer(lv_timer_t* t)
{
    auto* self = static_cast<BrookesiaDisplay*>(lv_timer_get_user_data(t));
    if (self == nullptr || !self->pointer_tracking_) {
        return;
    }
    lv_indev_t* indev = self->lvgl_.touch_indev;
    if (indev == nullptr) {
        return;
    }
    lv_point_t pt{};
    lv_indev_get_point(indev, &pt);
    self->OnPointerPressing(pt.x, pt.y);
}

void BrookesiaDisplay::ShowHappyTouchFeedback()
{
    static int64_t s_last_us = 0;
    constexpr int64_t kCooldownUs = 1200000;
    const int64_t now = esp_timer_get_time();
    if ((now - s_last_us) < kCooldownUs) {
        return;
    }
    s_last_us = now;
    /* Never open EAF / mutate emotion from the LVGL task (16KB stack). */
    Application::GetInstance().Schedule([this]() {
        if (!home_chat_visible_) {
            return;
        }
        SetEmotion("happy");
    });
}

int BrookesiaDisplay::CalcRingSegment(int x, int y) const
{
    const float cx = width_ * 0.5f;
    const float cy = height_ * 0.5f;
    const float dx = static_cast<float>(x) - cx;
    const float dy = static_cast<float>(y) - cy;
    const float r2 = dx * dx + dy * dy;
    const float outer_r = kRingOuterDiameter * 0.5f;
    const float inner_r = kRingInnerDiameter * 0.5f;
    if (x < 0 || y < 0 || r2 > outer_r * outer_r || r2 < inner_r * inner_r) {
        return -1;
    }
    return MapAtan2ToRingSegment(dy, dx);
}

bool BrookesiaDisplay::HandleMusicMainIconTouch(int tx, int ty)
{
    if (!IsMusicPageVisible() || IsMusicPlaylistVisible() || IsMusicDownloadProgressVisible() ||
        IsMusicMoreMenuVisible() || IsMusicVolumePopupVisible()) {
        return false;
    }
    auto hit_rect = [tx, ty](int cx, int cy, int w, int h) -> bool {
        const int half_w = w / 2;
        const int half_h = h / 2;
        return tx >= (cx - half_w) && tx <= (cx + half_w) && ty >= (cy - half_h) && ty <= (cy + half_h);
    };
    if (hit_rect(180, 26, 200, 44)) {
        ESP_LOGI(TAG, "Music back menu pressed");
        Application::GetInstance().Schedule([this]() { ReturnToMainMenu(); });
        return true;
    }
    /* Volume / more flanks — handled on release; avoid stealing prev/next press. */
    constexpr int kMusicVolCx = 52;
    constexpr int kMusicMoreCx = 308;
    constexpr int kMusicFlankCy = 276;
    constexpr int kMusicFlankHitSize = 64;
    if (hit_rect(kMusicVolCx, kMusicFlankCy, kMusicFlankHitSize, kMusicFlankHitSize) ||
        hit_rect(kMusicMoreCx, kMusicFlankCy, kMusicFlankHitSize, kMusicFlankHitSize)) {
        return false;
    }
    auto& board = Board::GetInstance();
    constexpr int kMusicCtrlCy = 296;
    if (hit_rect(102, kMusicCtrlCy, 56, 56)) {
        ESP_LOGI(TAG, "Music previous icon pressed");
        MusicPrevious();
        const std::string selected_track = GetCurrentMusicTrackName();
        if (!selected_track.empty()) {
            TF_Music_play_async(selected_track);
        }
        return true;
    }
    if (hit_rect(258, kMusicCtrlCy, 56, 56)) {
        ESP_LOGI(TAG, "Music next icon pressed");
        MusicNext();
        const std::string selected_track = GetCurrentMusicTrackName();
        if (!selected_track.empty()) {
            TF_Music_play_async(selected_track);
        }
        return true;
    }
    if (hit_rect(180, kMusicCtrlCy, 72, 64)) {
        auto* music_player = board.GetMusic();
        if (music_player != nullptr && music_player->MusicPlaying() && !music_player->IsPaused()) {
            music_player->Pause();
            SyncMusicPlayback(music_player->Get_song_name(), -1, false);
        } else if (music_player != nullptr && music_player->MusicPlaying() && music_player->IsPaused()) {
            music_player->Resume();
            SyncMusicPlayback(music_player->Get_song_name(), -1, true);
        } else if (music_player != nullptr) {
            (void)TryStartLocalMusicPlayback();
        }
        ESP_LOGI(TAG, "Music play icon pressed");
        return true;
    }
    return false;
}

void BrookesiaDisplay::OnRootPointerEvent(lv_event_t* e)
{
    auto* self = static_cast<BrookesiaDisplay*>(lv_event_get_user_data(e));
    if (self == nullptr) {
        return;
    }
    lv_indev_t* indev = lv_indev_active();
    if (indev == nullptr) {
        indev = lv_event_get_indev(e);
    }
    if (indev == nullptr) {
        return;
    }
    lv_point_t pt{};
    lv_indev_get_point(indev, &pt);
    const lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        self->OnPointerPressed(pt.x, pt.y);
    } else if (code == LV_EVENT_RELEASED) {
        self->OnPointerReleased(pt.x, pt.y);
    }
}

void BrookesiaDisplay::OnPointerPressed(int x, int y)
{
    suppress_music_release_ = false;
    pointer_tracking_ = true;
    pointer_start_x_ = x;
    pointer_start_y_ = y;
    pointer_last_x_ = x;
    pointer_last_y_ = y;
    ESP_LOGD(TAG, "pointer press x=%d y=%d", x, y);

    if (pointer_drag_timer_ != nullptr) {
        lv_timer_resume(pointer_drag_timer_);
        lv_timer_reset(pointer_drag_timer_);
    }

    /* Music playback / Schedule work must leave the LVGL task. */
    if (IsMusicPageVisible()) {
        if (IsMusicVolumePopupVisible()) {
            HandleMusicVolumeTouchPress(x, y);
        } else {
            Application::GetInstance().Schedule([this, x, y]() {
                if (HandleMusicMainIconTouch(x, y)) {
                    suppress_music_release_ = true;
                    ShowHappyTouchFeedback();
                }
            });
        }
    }

    if (IsRingMenuVisible()) {
        const int segment = CalcRingSegment(x, y);
        if (segment >= 0) {
            SetRingMenuPressedSegment(segment);
        } else {
            ClearRingMenuPressedSegment();
        }
    }
    if (IsHourglassPageVisible()) {
        HandleHourglassPickerFingerDown(x, y);
    }
    if (IsClockPageVisible()) {
        HandleClockPickerFingerDown(x, y);
    }
    if (IsSettingsPageVisible()) {
        HandleSettingsTouchPress(x, y);
    }
}

void BrookesiaDisplay::OnPointerPressing(int x, int y)
{
    if (!pointer_tracking_) {
        return;
    }
    pointer_last_x_ = x;
    pointer_last_y_ = y;

    if (IsMusicPageVisible() && IsMusicVolumePopupVisible()) {
        if (HandleMusicVolumeTouchMove(x, y)) {
            return;
        }
    }
    if (IsClockPageVisible() && !IsAlarmRinging()) {
        if (HandleClockPickerFingerMove(x, y)) {
            return;
        }
    }
    if (IsSettingsPageVisible()) {
        if (HandleSettingsTouchHold(x, y)) {
            return;
        }
    }
    if (IsHourglassPageVisible()) {
        if (HandleHourglassPickerFingerMove(x, y)) {
            return;
        }
    }
}

void BrookesiaDisplay::OnPointerReleased(int x, int y)
{
    if (!pointer_tracking_) {
        return;
    }
    pointer_tracking_ = false;
    if (pointer_drag_timer_ != nullptr) {
        lv_timer_pause(pointer_drag_timer_);
    }
    pointer_last_x_ = x;
    pointer_last_y_ = y;
    ESP_LOGD(TAG, "pointer release x=%d y=%d", x, y);

    const int sx = pointer_start_x_;
    const int sy = pointer_start_y_;
    const int ex = x;
    const int ey = y;
    const int sdx = ex - sx;
    const int sdy = ey - sy;
    const bool suppress = suppress_music_release_;
    suppress_music_release_ = false;

    /* Heavy release routing (ring open, page handlers, music, chat toggle) on main loop. */
    Application::GetInstance().Schedule([this, sx, sy, ex, ey, sdx, sdy, suppress]() {
        ProcessPointerRelease(sx, sy, ex, ey, sdx, sdy, suppress);
    });
}

void BrookesiaDisplay::ProcessPointerRelease(int sx, int sy, int ex, int ey, int sdx, int sdy, bool suppress_music)
{
    if (suppress_music) {
        return;
    }

    auto& app = Application::GetInstance();
    auto& board = Board::GetInstance();

    if (IsIntimacyPageVisible()) {
        if (HandleIntimacyTouchRelease(sdx, sdy, sx, sy, ex, ey)) {
            ShowHappyTouchFeedback();
            return;
        }
    }
    if (IsClockPageVisible() || IsAlarmRinging()) {
        if (HandleClockTouchRelease(sdx, sdy, sx, sy, ex, ey)) {
            ShowHappyTouchFeedback();
            return;
        }
    }
    if (IsSettingsPageVisible()) {
        if (HandleSettingsTouchRelease(sdx, sdy, sx, sy, ex, ey)) {
            ShowHappyTouchFeedback();
            return;
        }
    }
    if (IsHourglassPageVisible()) {
        if (HandleHourglassTouchRelease(sdx, sdy, sx, sy, ex, ey)) {
            ShowHappyTouchFeedback();
            return;
        }
    }
    if (IsTelnetDictationPageVisible()) {
        if (HandleTelnetDictationTouchRelease(sdx, sdy, sx, sy, ex, ey)) {
            ShowHappyTouchFeedback();
            return;
        }
    }
    if (IsOpenClawPageVisible()) {
        if (HandleOpenClawTouchRelease(sdx, sdy, sx, sy, ex, ey)) {
            ShowHappyTouchFeedback();
            return;
        }
    }

    constexpr int kMinSwipePx = 55;
    const int adx = sdx >= 0 ? sdx : -sdx;
    const int ady = sdy >= 0 ? sdy : -sdy;
    const bool horizontal_swipe = (adx >= kMinSwipePx) && (adx > ady);
    constexpr int kMinUpSwipePx = 70;
    const bool upward_swipe = (sdy <= -kMinUpSwipePx) && (ady > adx);
    constexpr int kMinDownSwipePx = 70;
    const bool downward_swipe = (sdy >= kMinDownSwipePx) && (ady > adx);
    constexpr int kTapSlopPx = 18;
    const bool tap_candidate = adx <= kTapSlopPx && ady <= kTapSlopPx;
    const bool from_bottom = (sy >= 280);

    if (upward_swipe && from_bottom && IsMusicPageVisible()) {
        ESP_LOGI(TAG, "Music page bottom swipe ignored");
        return;
    }
    /* Picker scrolls are vertical — do not steal them to reopen the ring menu. */
    if (upward_swipe && from_bottom && ShouldIgnoreHeadTouchForMenuUi()) {
        ESP_LOGD(TAG, "Bottom-up swipe ignored on module page");
        return;
    }
    if (upward_swipe && from_bottom) {
        ESP_LOGI(TAG, "Bottom-up swipe -> ring menu (sx=%d sy=%d sdy=%d)", sx, sy, sdy);
        TriggerRingMenuFromBottom(true);
        return;
    }
    if (downward_swipe && IsRingMenuVisible()) {
        ESP_LOGI(TAG, "Ring menu downward swipe ignored");
        return;
    }
    if (IsRingMenuVisible()) {
        const int segment = CalcRingSegment(ex, ey);
        ClearRingMenuPressedSegment();
        if (segment >= 0) {
            RingMenuActionContext ring_ctx{app, board, this, ex, ey, segment};
            if (!DispatchRingMenuSegmentAction(segment, ring_ctx)) {
                ESP_LOGW(TAG, "Ring menu click: no handler for segment=%d", segment + 1);
            }
        } else {
            ESP_LOGI(TAG, "Ring menu click: out of ring (x=%d,y=%d)", ex, ey);
        }
        return;
    }
    if (IsPicturePageVisible()) {
        HandlePictureTouchRelease(sdx, sdy, sx, sy, ex, ey);
        ShowHappyTouchFeedback();
        return;
    }
    if (IsMusicPageVisible() && IsMusicVolumePopupVisible()) {
        if (HandleMusicVolumeTouchRelease(sx, sy, ex, ey, sdx, sdy)) {
            ShowHappyTouchFeedback();
        }
        return;
    }
    if (IsMusicPageVisible() &&
        (IsMusicDownloadProgressVisible() || IsMusicPlaylistVisible() || IsMusicMoreMenuVisible())) {
        if (IsMusicDownloadProgressVisible()) {
            (void)HandleMusicDownloadProgressTouchRelease(sx, sy, ex, ey);
        } else if (IsMusicPlaylistVisible()) {
            (void)HandleMusicPlaylistTouchRelease(sdy, sx, sy, ex, ey);
        } else if (IsMusicMoreMenuVisible()) {
            (void)HandleMusicMoreMenuTouchRelease(sx, sy, ex, ey);
        }
        ShowHappyTouchFeedback();
        return;
    }
    if (horizontal_swipe) {
        bool music_handled = false;
        if (IsMusicPageVisible() && HandleMusicCoverLyricsSwipe(sdx)) {
            music_handled = true;
            ESP_LOGI(TAG, "Music online cover/lyrics swipe");
        } else if (sdx < 0) {
            if (IsMusicPageVisible()) {
                MusicPrevious();
                music_handled = true;
                ESP_LOGI(TAG, "Music swipe previous");
            }
        } else if (IsMusicPageVisible()) {
            ESP_LOGI(TAG, "Music page right swipe ignored");
            music_handled = true;
        }
        if (music_handled) {
            ShowHappyTouchFeedback();
        }
        return;
    }
    if (IsMusicPageVisible()) {
        const int tx = (ex >= 0) ? ex : sx;
        const int ty = (ey >= 0) ? ey : sy;
        auto hit_rect = [tx, ty](int cx, int cy, int w, int h) -> bool {
            const int half_w = w / 2;
            const int half_h = h / 2;
            return tx >= (cx - half_w) && tx <= (cx + half_w) && ty >= (cy - half_h) && ty <= (cy + half_h);
        };
        bool handled = false;
        auto* music_player = board.GetMusic();
        if (tap_candidate && hit_rect(180, 26, 200, 44)) {
            ESP_LOGI(TAG, "Music back menu clicked");
            ReturnToMainMenu();
            handled = true;
        }
        if (IsMusicDownloadProgressVisible()) {
            if (HandleMusicDownloadProgressTouchRelease(sx, sy, ex, ey)) {
                ShowHappyTouchFeedback();
                return;
            }
        }
        if (!handled && IsMusicPlaylistVisible()) {
            if (HandleMusicPlaylistTouchRelease(sdy, sx, sy, ex, ey)) {
                handled = true;
            }
        }
        /* Flanks: volume (left of prev) / more (right of next). Playlist is inside more panel. */
        constexpr int kMusicVolCx = 52;
        constexpr int kMusicMoreCx = 308;
        constexpr int kMusicFlankCy = 276;
        constexpr int kMusicFlankHitSize = 64;
        constexpr int kMusicCtrlCy = 296;
        if (!handled && tap_candidate && !IsMusicPlaylistVisible() &&
            hit_rect(kMusicVolCx, kMusicFlankCy, kMusicFlankHitSize, kMusicFlankHitSize)) {
            ShowMusicVolumePopup(true);
            ESP_LOGI(TAG, "Music volume icon clicked -> popup");
            handled = true;
        } else if (!handled && tap_candidate && !IsMusicPlaylistVisible() &&
                   hit_rect(kMusicMoreCx, kMusicFlankCy, kMusicFlankHitSize, kMusicFlankHitSize)) {
            ESP_LOGI(TAG, "Music more icon clicked");
            ToggleMusicMoreMenu();
            handled = true;
        }
        if (!handled && IsMusicMoreMenuVisible()) {
            if (HandleMusicMoreMenuTouchRelease(sx, sy, ex, ey)) {
                handled = true;
            }
        }
        if (!handled && hit_rect(102, kMusicCtrlCy, 56, 56)) {
            MusicPrevious();
            const std::string selected_track = GetCurrentMusicTrackName();
            if (!selected_track.empty()) {
                TF_Music_play_async(selected_track);
            }
            handled = true;
        } else if (!handled && hit_rect(258, kMusicCtrlCy, 56, 56)) {
            MusicNext();
            const std::string selected_track = GetCurrentMusicTrackName();
            if (!selected_track.empty()) {
                TF_Music_play_async(selected_track);
            }
            handled = true;
        } else if (!handled && hit_rect(180, kMusicCtrlCy, 72, 64)) {
            if (music_player != nullptr && music_player->MusicPlaying() && !music_player->IsPaused()) {
                music_player->Pause();
                SyncMusicPlayback(music_player->Get_song_name(), -1, false);
            } else if (music_player != nullptr && music_player->MusicPlaying() && music_player->IsPaused()) {
                music_player->Resume();
                SyncMusicPlayback(music_player->Get_song_name(), -1, true);
            } else if (music_player != nullptr) {
                (void)TryStartLocalMusicPlayback();
            }
            handled = true;
        }
        if (handled) {
            ShowHappyTouchFeedback();
        }
        return;
    }

    const auto state = app.GetDeviceState();
    if (state == kDeviceStateStarting || state == kDeviceStateConnecting || state == kDeviceStateActivating) {
        static int click_count = 0;
        static int64_t last_click_time = 0;
        const int64_t now = esp_timer_get_time();
        if (now - last_click_time < 1000000) {
            click_count++;
        } else {
            click_count = 1;
        }
        last_click_time = now;
        if (click_count >= 3) {
            ESP_LOGI(TAG, "Screen triple-click: enter WiFi configuration mode");
            auto* dual = dynamic_cast<DualNetworkBoard*>(&board);
            if (dual != nullptr && dual->GetNetworkType() == NetworkType::WIFI &&
                state == kDeviceStateStarting && !WifiManager::GetInstance().IsConnected()) {
                auto& wifi_board = static_cast<WifiBoard&>(dual->GetCurrentBoard());
                wifi_board.ResetWifiConfiguration();
            }
            click_count = 0;
        }
        return;
    }
    app.ToggleChatState();
}

}  // namespace vocat
