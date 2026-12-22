#pragma once

#include "display/vocat_ui_display.h"

#include <array>
#include <string>
#include <vector>

#include <esp_timer.h>
#include <lvgl.h>

namespace vocat {

class BrookesiaDisplay;

/** LVGL 子页面集合：由 BrookesiaDisplay 委托调用。 */
class BrookesiaSubPages {
public:
    explicit BrookesiaSubPages(BrookesiaDisplay* owner);

    void Init(lv_obj_t* parent, int width, int height);
    void HideAll();

    // OpenClaw
    void ShowOpenClaw(bool show, bool return_to_home = false);
    bool IsOpenClawVisible() const { return openclaw_visible_; }
    void RefreshOpenClawUi(DeviceState state);
    bool HandleOpenClawTouch(int sdx, int sdy, int sx, int sy, int ex, int ey);
    void SetOpenClawBridgeStatus(bool connector_online, const char* pair_code);
    void SetOpenClawAssistantHint(const char* content);

    // Telnet dictation
    void ShowTelnet(bool show, bool return_to_home = false);
    bool IsTelnetVisible() const { return telnet_visible_; }
    void RefreshTelnetUi(DeviceState state);
    bool HandleTelnetTouch(int sdx, int sdy, int sx, int sy, int ex, int ey);

    // Intimacy / pet
    void ShowIntimacy(bool show);
    bool IsIntimacyVisible() const { return intimacy_visible_; }
    void SetIntimacy(int value);
    void SetIntimacyTier(const char* tier);
    void SetIntimacyUpdatedAt(const char* iso_time);
    void SetPetEmotion(int show, const char* tier);
    void SetPetVitality(int value);
    void SetPetDeviceId(const char* device_id);
    int GetIntimacy() const { return intimacy_value_; }
    bool HandleIntimacyTouch(int sdx, int sdy, int sx, int sy, int ex, int ey);

    // Hourglass
    void ShowHourglass(bool show);
    bool IsHourglassVisible() const { return hourglass_visible_; }
    bool IsHourglassSuspendedForRing() const { return hourglass_suspended_for_ring_; }
    void LeaveHourglassForOtherModule();
    bool StartCountdownAndShow(int duration_seconds);
    void OpenCountdownApp();
    bool HandleHourglassTouch(int sdx, int sdy, int sx, int sy, int ex, int ey);
    void HandleHourglassPickerDown(int x, int y);
    bool HandleHourglassPickerMove(int x, int y);

    // Clock / alarms
    void ShowClock(bool show);
    bool IsClockVisible() const { return clock_visible_; }
    bool IsAlarmRinging() const { return alarm_ringing_; }
    size_t AlarmCount() const { return alarms_.size(); }
    size_t AlarmCapacity() const;
    void ShowAlarmRingingFromScheduler(const VocatUiDisplay::AlarmItem& alarm);
    bool AddAlarm(uint8_t hour, uint8_t minute, uint8_t weekday_mask);
    bool AddAlarmAndShow(uint8_t hour, uint8_t minute, uint8_t weekday_mask);
    void OpenAlarmApp();
    void DismissAlarmRinging();
    bool HandleClockTouch(int sdx, int sdy, int sx, int sy, int ex, int ey);
    void HandleClockPickerDown(int x, int y);
    bool HandleClockPickerMove(int x, int y);
    void StartAlarmScheduler();

    // Music
    void ShowMusic(bool show);
    bool IsMusicVisible() const { return music_visible_; }
    bool IsMusicPlaylistVisible() const { return music_playlist_visible_; }
    bool IsMusicMoreMenuVisible() const { return music_more_visible_; }
    bool IsMusicDownloadProgressVisible() const { return music_download_visible_; }
    bool IsMusicVolumePopupVisible() const { return music_volume_popup_visible_; }
    void SetMusicTracks(const std::vector<std::string>& tracks);
    void RefreshMusicTracksFromSd();
    bool TryStartLocalMusicPlayback();
    std::string GetCurrentMusicTrackName() const;
    void SyncMusicPlayback(const std::string& song_name, int duration_seconds, bool is_playing);
    bool HandleMusicCoverLyricsSwipe(int sdx);
    void MusicPrevious();
    void MusicNext();
    void MusicTogglePause();
    int MusicCycleVolumeLevel();
    void ShowMusicVolumePopup(bool show);
    bool HandleMusicVolumeTouchPress(int x, int y);
    bool HandleMusicVolumeTouchMove(int x, int y);
    bool HandleMusicVolumeTouchRelease(int sx, int sy, int ex, int ey, int sdx, int sdy);
    void ToggleMusicPlaylist();
    void ToggleMusicMoreMenu();
    bool HandleMusicPlaylistTouch(int sdy, int sx, int sy, int ex, int ey);
    bool HandleMusicMoreMenuTouch(int sx, int sy, int ex, int ey);
    bool HandleMusicDownloadTouch(int sx, int sy, int ex, int ey);
    bool LoadMusicLyricsFromFile(const std::string& lrc_path);
    void SetMusicLyricsFromTimestampedLines(const std::vector<std::pair<int, std::string>>& lines);
    void ClearMusicLyrics();
    void UpdateMusicUi();

    // Picture
    bool RefreshPictureList();
    void ShowPicture(bool show);
    bool IsPictureVisible() const { return picture_visible_; }
    bool HandlePictureTouch(int sdx, int sdy, int sx, int sy, int ex, int ey);

    // Settings
    void ShowSettings(bool show);
    bool IsSettingsVisible() const { return settings_visible_; }
    void RefreshSettingsUi();
    void HandleSettingsPress(int x, int y);
    bool HandleSettingsRelease(int sdx, int sdy, int sx, int sy, int ex, int ey);
    bool HandleSettingsHold(int x, int y);

private:
    using AlarmItem = VocatUiDisplay::AlarmItem;

    BrookesiaDisplay* owner_ = nullptr;
    lv_obj_t* parent_ = nullptr;
    int width_ = 360;
    int height_ = 360;

    void ShowPage(lv_obj_t* page, bool show);
    void DismissOthersExcept(lv_obj_t* keep);

    // --- openclaw ---
    void BuildOpenClawUi();
    void UpdateOpenClawUi();
    lv_obj_t* openclaw_page_ = nullptr;
    lv_obj_t* openclaw_back_btn_ = nullptr;
    lv_obj_t* openclaw_toggle_btn_ = nullptr;
    lv_obj_t* openclaw_hint_label_ = nullptr;
    lv_obj_t* openclaw_pair_label_ = nullptr;
    lv_obj_t* openclaw_listen_spinner_ = nullptr;
    bool openclaw_visible_ = false;
    bool openclaw_mic_active_ = false;
    bool openclaw_return_home_ = false;
    bool openclaw_connector_online_ = false;
    std::string openclaw_hint_;
    std::string openclaw_pair_code_;

    // --- telnet ---
    void BuildTelnetUi();
    void UpdateTelnetUi();
    lv_obj_t* telnet_page_ = nullptr;
    lv_obj_t* telnet_back_btn_ = nullptr;
    lv_obj_t* telnet_toggle_btn_ = nullptr;
    lv_obj_t* telnet_clear_btn_ = nullptr;
    lv_obj_t* telnet_send_btn_ = nullptr;
    lv_obj_t* telnet_listen_spinner_ = nullptr;
    lv_obj_t* telnet_pair_label_ = nullptr;
    bool telnet_visible_ = false;
    bool telnet_listening_ = false;
    bool telnet_has_content_ = false;
    bool telnet_return_home_ = false;

    // --- intimacy ---
    void BuildIntimacyUi();
    void RefreshIntimacyUi();
    void LoadIntimacyFromNvs();
    lv_obj_t* intimacy_page_ = nullptr;
    lv_obj_t* intimacy_back_btn_ = nullptr;
    std::array<lv_obj_t*, 3> intimacy_row_icons_{};
    std::array<lv_obj_t*, 3> intimacy_title_labels_{};
    std::array<lv_image_dsc_t, 3> intimacy_row_icon_dscs_{};
    std::array<std::vector<uint8_t>, 3> intimacy_row_icon_bufs_{};
    std::array<bool, 3> intimacy_row_icon_ready_{};
    std::array<lv_obj_t*, 3> intimacy_pct_labels_{};
    std::array<lv_obj_t*, 3> intimacy_bars_{};
    std::array<lv_obj_t*, 3> intimacy_sub_labels_{};
    lv_obj_t* intimacy_updated_label_ = nullptr;
    lv_obj_t* intimacy_device_label_ = nullptr;
    bool intimacy_visible_ = false;
    int intimacy_value_ = 0;
    std::string intimacy_tier_;
    std::string intimacy_updated_at_;
    int pet_emotion_show_ = 0;
    std::string pet_emotion_tier_;
    int pet_vitality_ = 0;
    std::string pet_device_id_;

    // --- hourglass ---
    void BuildHourglassUi();
    void RefreshHourglassUi();
    void StartHourglassTimer();
    void StopHourglassTimer();
    static void OnHourglassTick(void* arg);
    lv_obj_t* hourglass_page_ = nullptr;
    lv_obj_t* hourglass_title_ = nullptr;
    lv_obj_t* hourglass_main_label_ = nullptr;
    lv_obj_t* hourglass_sub_label_ = nullptr;
    lv_obj_t* hourglass_left_btn_ = nullptr;
    lv_obj_t* hourglass_right_btn_ = nullptr;
    std::array<lv_obj_t*, 3> hourglass_picker_cols_{};
    std::array<lv_obj_t*, 3> hourglass_picker_top_{};
    std::array<lv_obj_t*, 3> hourglass_picker_bottom_{};
    std::array<lv_obj_t*, 2> hourglass_picker_seps_{};
    bool hourglass_visible_ = false;
    bool hourglass_suspended_for_ring_ = false;
    bool hourglass_running_ = false;
    bool hourglass_paused_ = false;
    bool hourglass_finished_ = false;
    int hourglass_pick_h_ = 0;
    int hourglass_pick_m_ = 0;
    int hourglass_pick_s_ = 0;
    int hourglass_remaining_sec_ = 0;
    int hourglass_last_duration_ = 0;
    int hourglass_picker_focus_ = 1;
    int hourglass_picker_last_y_ = -1;
    esp_timer_handle_t hourglass_timer_ = nullptr;

    // --- clock ---
    void BuildClockUi();
    void RefreshClockListUi();
    void ShowClockCreateOverlay(bool show);
    void RefreshClockPickerUi();
    void SaveAlarmsToNvs();
    void LoadAlarmsFromNvs();
    void ShowAlarmRingOverlay(const AlarmItem& alarm);
    void HideAlarmRingOverlay();
    void TriggerAlarmOnAppTask(const AlarmItem& alarm);
    static void AlarmStopClickEvent(lv_event_t* e);
    static void OnAlarmCheckTick(void* arg);
    static void OnAlarmRingTick(void* arg);
    void AlarmCheckTick();
    lv_obj_t* clock_page_ = nullptr;
    lv_obj_t* clock_back_btn_ = nullptr;
    lv_obj_t* clock_add_btn_ = nullptr;
    std::array<lv_obj_t*, 4> clock_row_btns_{};
    lv_obj_t* clock_create_panel_ = nullptr;
    std::array<lv_obj_t*, 7> clock_weekday_btns_{};
    std::array<lv_obj_t*, 3> clock_picker_cols_{};
    std::array<lv_obj_t*, 2> clock_picker_top_{};
    std::array<lv_obj_t*, 2> clock_picker_bottom_{};
    lv_obj_t* clock_cancel_btn_ = nullptr;
    lv_obj_t* clock_delete_btn_ = nullptr;
    lv_obj_t* clock_confirm_btn_ = nullptr;
    lv_obj_t* alarm_ring_page_ = nullptr;
    lv_obj_t* alarm_ring_icon_ = nullptr;
    lv_obj_t* alarm_ring_time_label_ = nullptr;
    lv_obj_t* alarm_ring_stop_btn_ = nullptr;
    bool clock_visible_ = false;
    bool clock_create_visible_ = false;
    bool alarm_ringing_ = false;
    int alarm_ring_elapsed_sec_ = 0;
    static constexpr int kAlarmRingRepeatSec = 1;
    static constexpr int kAlarmRingMaxSeconds = 15;
    int clock_edit_index_ = -1;
    int clock_picker_hour_ = 8;
    int clock_picker_minute_ = 0;
    uint8_t clock_picker_weekday_mask_ = 0x7F;
    int clock_picker_focus_ = 0;
    int clock_picker_last_y_ = -1;
    std::vector<AlarmItem> alarms_;
    std::vector<int> alarm_last_fired_keys_;
    esp_timer_handle_t alarm_check_timer_ = nullptr;
    esp_timer_handle_t alarm_ring_timer_ = nullptr;

    // --- music ---
    void BuildMusicUi();
    void RefreshMusicMainUi();
    void RefreshMusicPlaylistUi();
    void RefreshMusicControlIcons(bool allow_icon_load = true);
    void ApplyMusicIconLayout();
    void ScheduleNextMusicIconLoad();
    void ApplyMusicCoverLayout();
    void RefreshMusicCoverFromPlayer();
    void ResetMusicCoverToDefault();
    void ScheduleMusicCoverDownload(const std::string& url);
    void FreeMusicCoverSpinBuffers();
    void StartMusicCoverSpin();
    void StopMusicCoverSpin();
    void UpdateMusicCoverSpinState();
    static void MusicCoverApplyAsyncCb(void* user_data);
    static void MusicCoverSpinLvTimerCb(lv_timer_t* timer);
    void SetMusicMainContentVisible(bool visible, bool allow_icon_load = false);
    void UpdateMusicDownloadUi();
    void ShowMusicDownloadProgress(bool show);
    void ApplyMusicVolumePopupUi(int percent, bool apply_codec);
    void PersistMusicVolumeFromPopup();
    int MusicVolumePercentFromTouchX(int x) const;
    bool HitMusicVolumeTrack(int x, int y) const;
    bool HitMusicVolumeBackButton(int x, int y) const;
    bool HitMusicVolumeCard(int x, int y) const;
    lv_obj_t* music_page_ = nullptr;
    lv_obj_t* music_back_btn_ = nullptr;
    lv_obj_t* music_title_label_ = nullptr;
    lv_obj_t* music_time_label_ = nullptr;
    std::array<lv_obj_t*, 7> music_lyric_labels_{};
    /** Default / album cover in the lyric zone (EMBED in app/OTA partition). */
    lv_obj_t* music_cover_clip_ = nullptr;
    lv_obj_t* music_cover_img_ = nullptr;
    bool music_show_cover_ = true; /* true=cover, false=lyrics; swipe switch later */
    bool music_cover_spinning_ = false;
    int music_cover_spin_index_ = 0;
    int music_cover_spin_frame_count_ = 0;
    lv_timer_t* music_cover_spin_lv_timer_ = nullptr;
    uint8_t* music_cover_spin_frames_ = nullptr; /* pre-rotated frames, contiguous */
    std::string music_cover_url_;
    std::string music_cover_loading_url_;
    std::string music_cover_failed_url_;
    lv_image_dsc_t music_cover_dsc_{};
    lv_draw_buf_t music_cover_sync_buf_{};
    uint8_t* music_cover_frame_buf_ = nullptr;
    size_t music_cover_frame_size_ = 0;
    uint32_t music_cover_generation_ = 0;
    bool music_cover_downloading_ = false;
    bool music_cover_ready_ = false;
    lv_obj_t* music_img_last_ = nullptr;
    lv_obj_t* music_img_next_ = nullptr;
    lv_obj_t* music_img_start_ = nullptr;
    lv_obj_t* music_img_stop_ = nullptr;
    lv_obj_t* music_img_menu_ = nullptr;
    lv_obj_t* music_img_more_ = nullptr;
    /** Circular backplates behind transport icons (no new asset files). */
    lv_obj_t* music_ctrl_bg_last_ = nullptr;
    lv_obj_t* music_ctrl_bg_next_ = nullptr;
    lv_obj_t* music_ctrl_bg_play_ = nullptr;
    std::array<lv_obj_t*, 4> music_img_volume_{};
    lv_image_dsc_t music_dsc_last_{};
    lv_image_dsc_t music_dsc_next_{};
    lv_image_dsc_t music_dsc_start_{};
    lv_image_dsc_t music_dsc_stop_{};
    lv_image_dsc_t music_dsc_menu_{};
    lv_image_dsc_t music_dsc_more_{};
    std::array<lv_image_dsc_t, 4> music_volume_dscs_{};
    std::vector<uint8_t> music_buf_last_{};
    std::vector<uint8_t> music_buf_next_{};
    std::vector<uint8_t> music_buf_start_{};
    std::vector<uint8_t> music_buf_stop_{};
    std::vector<uint8_t> music_buf_menu_{};
    std::vector<uint8_t> music_buf_more_{};
    std::array<std::vector<uint8_t>, 4> music_volume_bufs_{};
    bool music_icon_last_ready_ = false;
    bool music_icon_next_ready_ = false;
    bool music_icon_start_ready_ = false;
    bool music_icon_stop_ready_ = false;
    bool music_icon_menu_ready_ = false;
    bool music_icon_more_ready_ = false;
    std::array<bool, 4> music_volume_icon_ready_{};
    bool music_icons_warmed_ = false;
    bool music_icon_load_pending_ = false;
    lv_obj_t* music_playlist_panel_ = nullptr;
    lv_obj_t* music_playlist_list_ = nullptr;
    lv_obj_t* music_playlist_title_ = nullptr;
    lv_obj_t* music_playlist_back_btn_ = nullptr;
    lv_obj_t* music_more_panel_ = nullptr;
    lv_obj_t* music_more_playlist_btn_ = nullptr;
    lv_obj_t* music_more_download_btn_ = nullptr;
    lv_obj_t* music_more_progress_btn_ = nullptr;
    lv_obj_t* music_download_panel_ = nullptr;
    lv_obj_t* music_download_title_label_ = nullptr;
    lv_obj_t* music_download_progress_label_ = nullptr;
    lv_obj_t* music_download_hint_label_ = nullptr;
    lv_obj_t* music_download_cancel_btn_ = nullptr;
    lv_obj_t* music_download_exit_btn_ = nullptr;
    lv_obj_t* music_volume_panel_ = nullptr;
    lv_obj_t* music_volume_card_ = nullptr;
    lv_obj_t* music_volume_title_label_ = nullptr;
    lv_obj_t* music_volume_value_label_ = nullptr;
    lv_obj_t* music_volume_track_ = nullptr;
    lv_obj_t* music_volume_fill_ = nullptr;
    lv_obj_t* music_volume_back_btn_ = nullptr;
    bool music_visible_ = false;
    bool music_playlist_visible_ = false;
    bool music_more_visible_ = false;
    bool music_download_visible_ = false;
    bool music_volume_popup_visible_ = false;
    bool music_volume_dragging_ = false;
    bool music_paused_ = true;
    int music_volume_percent_ = 66;
    int music_volume_index_ = 3; /* fixed: always show volumeHigh entry icon */
    int music_track_index_ = 0;
    int music_playlist_scroll_ = 0;
    int music_playlist_window_ = 6;
    int music_duration_sec_ = -1;
    std::vector<std::string> music_tracks_;
    std::string music_current_track_;
    std::vector<std::pair<int, std::string>> music_lyrics_;
    int music_lyric_index_ = 0;
    esp_timer_handle_t music_tick_timer_ = nullptr;
    static void OnMusicTick(void* arg);

    // --- picture ---
    void BuildPictureUi();
    void RefreshPictureInfoUi();
    void SetPictureInfoVisible(bool visible);
    bool DecodeAndApplyPictureFile(size_t index, uint32_t generation, uint8_t* file_data, size_t file_len,
                                   bool* out_memory_error);
    void SchedulePictureLoadAt(size_t index, bool auto_load = false);
    void RunPictureLoadOnMainTask(size_t index, uint32_t generation, bool auto_load);
    bool FindNextPictureCandidate(size_t start, size_t* out_index) const;
    bool IsPictureBlacklisted(size_t index) const;
    void MarkPictureBlacklisted(size_t index);
    void ResetPictureFailureBlacklist();
    static void PictureDecodeAsyncCb(void* user_data);
    void OnPictureDecodeDone(bool ok, bool memory_error);
    void ApplyPictureFrameToUiUnlocked(uint8_t slot);
    void ShowPictureBackButtonUnlocked(bool show);
    void DetachPictureImageFromUiUnlocked();
    void RequestPictureUiApplyFrame(uint8_t slot);
    void RequestPictureUiShowBack(bool show);
    void RequestPictureUiReleaseFrameBuf();
    void MaybeStartPictureLoop();
    void StopPictureLoopOnFailure(bool memory_error);
    static void PictureUiAsyncCb(void* user_data);
    void EnsurePictureFrameSlot(uint8_t slot);
    void FreePictureFrameMemory();
    void FreePictureFrameBuf();
    lv_obj_t* picture_page_ = nullptr;
    lv_obj_t* picture_img_ = nullptr;
    lv_obj_t* picture_name_label_ = nullptr;
    lv_obj_t* picture_back_btn_ = nullptr;
    lv_obj_t* picture_info_label_ = nullptr;
    lv_obj_t* picture_settings_label_ = nullptr;
    bool picture_visible_ = false;
    bool picture_info_visible_ = false;
    bool picture_loop_ = false;
    bool picture_random_ = false;
    int picture_interval_sec_ = 5;
    size_t picture_index_ = 0;
    size_t picture_files_count_ = 0;
    std::string picture_current_name_;
    std::vector<std::string> picture_files_;
    static constexpr int kPictureFrameSlots = 2;
    std::array<uint8_t*, kPictureFrameSlots> picture_frame_bufs_{};
    size_t picture_frame_size_ = 0;
    uint32_t picture_frame_stride_ = 0;
    std::array<lv_image_dsc_t, kPictureFrameSlots> picture_dscs_{};
    std::array<lv_draw_buf_t, kPictureFrameSlots> picture_sync_bufs_{};
    uint8_t picture_active_slot_ = 0;
    uint8_t picture_ready_slot_ = 0;
    bool picture_decode_ui_async_pending_ = false;
    esp_timer_handle_t picture_loop_timer_ = nullptr;
    size_t picture_pending_index_ = 0;
    size_t picture_attempt_index_ = 0;
    bool picture_decode_busy_ = false;
    bool picture_current_load_auto_ = false;
    bool picture_free_buf_pending_ = false;
    bool picture_loop_started_ = false;
    uint32_t picture_ui_generation_ = 0;
    int picture_decode_fail_streak_ = 0;
    std::vector<uint8_t> picture_failed_this_round_;
    static void OnPictureLoopTick(void* arg);

    // --- settings ---
    void BuildSettingsUi();
    lv_obj_t* settings_page_ = nullptr;
    lv_obj_t* settings_title_ = nullptr;
    lv_obj_t* settings_back_btn_ = nullptr;
    lv_obj_t* settings_list_ = nullptr;
    std::array<lv_obj_t*, 12> settings_row_btns_{};
    std::array<lv_obj_t*, 12> settings_row_labels_{};
    lv_obj_t* settings_sub_panel_ = nullptr;
    lv_obj_t* settings_sub_title_ = nullptr;
    lv_obj_t* settings_sub_back_btn_ = nullptr;
    lv_obj_t* settings_volume_slider_ = nullptr;
    lv_obj_t* settings_brightness_slider_ = nullptr;
    lv_obj_t* settings_slider_value_label_ = nullptr;
    bool settings_visible_ = false;
    int settings_sub_page_ = 0;
    bool settings_slider_dragging_ = false;
    int settings_touch_start_x_ = -1;
    int settings_touch_start_y_ = -1;
    int settings_scroll_anchor_y_ = -1;
    bool settings_touch_dragging_ = false;
    bool settings_touch_suppress_click_ = false;
    void ResetSettingsTouchGesture();
    void ResetSettingsListScroll();
    void OnSettingsRowClicked(int row);
    void OnSettingsSubBackClicked();
    static void SettingsBackClickEvent(lv_event_t* e);
    static void SettingsSubBackClickEvent(lv_event_t* e);
    static void SettingsRowClickEvent(lv_event_t* e);
    void ClampSettingsScroll();
    bool HandleSettingsBackTap();
    void SetSettingsSliderValueVisible(bool visible);
    void UpdateSettingsSliderValueLabel(int value, bool volume);
    bool ApplySettingsSliderFromTouch(int x, int y, bool force);
    void OnHourglassLeftClicked();
    void OnHourglassRightClicked();
    static void HourglassLeftClickEvent(lv_event_t* e);
    static void HourglassRightClickEvent(lv_event_t* e);
};

}  // namespace vocat
