#pragma once

#include "vocat_ui_display.h"
#include <array>
#include <memory>
#include <string>
#include <vector>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include "expression_emote.h"
#include "gfx.h"
#include "device_state.h"
#include "widget/gfx_label.h"
#include "widget/gfx_img.h"

namespace emote {

class EmoteDisplay : public vocat::VocatUiDisplay {
public:
    EmoteDisplay(esp_lcd_panel_handle_t panel, esp_lcd_panel_io_handle_t panel_io, int width, int height);
    virtual ~EmoteDisplay();

    virtual void SetEmotion(const char* emotion) override;
    virtual void SetStatus(const char* status) override;
    virtual void SetChatMessage(const char* role, const char* content) override;
    virtual void SetTheme(Theme* theme) override;
    virtual void ShowNotification(const char* notification, int duration_ms = 3000) override;
    virtual void ShowSuccessScreen(const char* message) override;
    virtual void ShowOtaProgress(int progress, size_t speed, const char* message = nullptr) override;
    virtual void HideOtaProgress() override;
    bool ShowBootAnimation();
    void ShowPowerOverlay(const char* message, int hold_ms = 2000) override;
    void HidePowerOverlay();
    virtual void ShowQRCode(const char* url, const char* device_name = nullptr) override;
    virtual void HideQRCode() override;
    virtual void ReleaseWifiQrUi() override;
    virtual void UpdateStatusBar(bool update_all = false) override;
    virtual void SetPowerSaveMode(bool on) override;
    virtual void SetPreviewImage(const void* image);
    virtual void SetupUI() override;

    bool StopAnimDialog();
    bool InsertAnimDialog(const char* emoji_name, uint32_t duration_ms);
    void ShowMusicPage(bool show);
    void ShowPicturePage(bool show);
    void SetMusicTracks(const std::vector<std::string>& tracks);
    /** Re-scan SD card and refresh the in-memory track list + UI if music page is open. */
    void RefreshMusicTracksFromSd();
    /** Play current SD track; shows notice when SD missing or empty. Returns true on success. */
    bool TryStartLocalMusicPlayback();
    std::string GetCurrentMusicTrackName() const;
    void SyncMusicPlayback(const std::string& song_name, int duration_seconds, bool is_playing);
    bool IsHomeChatVisible() const { return home_chat_visible_; }
    bool IsMusicPageVisible() const { return music_page_visible_; }
    bool IsMusicPlaylistVisible() const { return music_playlist_visible_; }
    bool IsMusicMoreMenuVisible() const { return music_more_menu_visible_; }
    bool IsMusicDownloadProgressVisible() const { return music_download_progress_visible_; }
    void ToggleMusicPlaylist();
    void ToggleMusicMoreMenu();
    // 在音乐页内优先处理歌单层的滑动/点击。返回 true 表示事件已被处理。
    bool HandleMusicPlaylistTouchRelease(int sdy, int sx, int sy, int ex, int ey);
    // 在音乐页内优先处理“更多/下载”弹层的点击。返回 true 表示事件已被处理。
    bool HandleMusicMoreMenuTouchRelease(int sx, int sy, int ex, int ey);
    bool HandleMusicDownloadProgressTouchRelease(int sx, int sy, int ex, int ey);
    // 加载与本地 MP3 同名 / 同目录的 .lrc 歌词文件。返回是否成功解析到至少一行。
    // 加载失败或文件不存在时，调用方应当显式 ClearMusicLyrics() 进入“暂无歌词”状态。
    bool LoadMusicLyricsFromFile(const std::string& lrc_path);
    // 在线歌词：直接下发 (timestamp_ms, text) 列表到音乐页显示。
    // 传空或解析后为空时会自动进入“暂无歌词”。
    void SetMusicLyricsFromTimestampedLines(const std::vector<std::pair<int, std::string>>& lines);
    void ClearMusicLyrics();
    // Intimacy page (currently reached from "video" ring icon)
    
    void ShowIntimacyPage(bool show);
    bool IsIntimacyPageVisible() const {
        return intimacy_page_visible_ || intimacy_ui_on_screen_;
    }
    void SetIntimacy(int value);     // 0..100 (clamped)
    void SetIntimacyTier(const char* tier);
    void SetIntimacyUpdatedAt(const char* iso_time);
    /** Pet metrics (layout A): emotion + vitality + device id from same API as intimacy. */
    void SetPetEmotion(int show, const char* tier);
    void SetPetVitality(int value);
    void SetPetDeviceId(const char* device_id);
    int GetIntimacy() const { return intimacy_value_; }
    bool IsPicturePageVisible() const { return picture_page_visible_; }
    bool HandlePictureTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey);

    bool IsRingMenuVisible() const { return ring_menu_visible_; }
    /** 圆环主菜单或圆环子页（非 Home 对话）时不响应摸头/摇晃等系统手势。 */
    bool ShouldIgnoreHeadTouchForMenuUi() const;
    void TriggerRingMenuFromBottom(bool animate_from_bottom = true);

    /** 配网模式持续提示:即使圆环菜单弹出仍把 SSID/URL 文字保留在屏幕。
     *  status 显示在顶部状态区,hint 显示为系统气泡。 */
    void SetWifiConfigHint(const char* status, const char* hint);
    /** 退出配网模式时清掉持续提示与文字。 */
    void ClearWifiConfigHint();
    bool IsWifiConfigHintActive() const { return wifi_config_hint_active_; }
    bool IsWifiQrPageVisible() const { return wifi_qr_page_visible_; }
    /** Animated slide-out (e.g. swipe down). */
    void HideRingMenu();
    /** Hide ring + icons immediately (no animation). Use when opening another fullscreen page. */
    void HideRingMenuImmediate();
    /** 主菜单：收起各全屏页并弹出圆环菜单（开机与各页「返回主页」共用）。 */
    void ReturnToMainMenu();
    /** 强制退回圆环菜单（兜底逃生）。内部会切到 gfx 线程执行，避免触摸任务死锁。 */
    void ForceShowRingMenuNow();
    /** 圆环 Home：收起圆环与其它全屏页，恢复喵伴表情主界面（无 toast）。 */
    void EnterHomeChatFromRing();
    void SetRingMenuPressedSegment(int segment);
    void ClearRingMenuPressedSegment();
    void MusicPrevious();
    void MusicNext();
    void MusicTogglePause();
    int MusicCycleVolumeLevel();
    void UpdateMusicPlaylistUi();

    void RefreshAll();

    // Clock / alarm page
    struct AlarmItem {
        uint8_t weekday_mask = 0; // bit0=Mon ... bit6=Sun
        uint8_t hour = 0;
        uint8_t minute = 0;
    };
    void ShowClockPage(bool show) override;
    /** MCP/语音：后台添加闹钟并持久化，不切换界面。weekday_mask: bit0=周一…bit6=周日；0=仅今天一次。 */
    size_t AlarmCount() const override { return alarms_.size(); }
    size_t AlarmCapacity() const override { return kClockMaxAlarms; }
    bool AddAlarm(uint8_t hour, uint8_t minute, uint8_t weekday_mask = 0) override;
    /** 手动入口：添加闹钟、持久化并切到闹钟列表页。weekday_mask: bit0=周一…bit6=周日；0=仅今天一次。 */
    bool AddAlarmAndShow(uint8_t hour, uint8_t minute, uint8_t weekday_mask = 0) override;
    /** MCP：仅打开闹钟列表页。 */
    void OpenAlarmApp() override;
    bool IsClockPageVisible() const { return clock_page_visible_; }
    bool IsAlarmRinging() const { return alarm_ringing_; }
    /** 关闭当前响铃（与全屏「停止」一致；可由头顶电容触摸等调用）。 */
    void DismissAlarmRinging();
    bool TryDismissAlarmFromHeadTouch() override;
    // Returns true if the event was consumed by clock UI.
    bool HandleClockTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey);
    /** Picker drag: call on TOUCH_PRESS / TOUCH_HOLD while新建闹钟 overlay may be visible. */
    void HandleClockPickerFingerDown(int x, int y);
    bool HandleClockPickerFingerMove(int x, int y);
    void HandleClockPickerFingerUp();
    // Returns true if the event was consumed by intimacy (qin) page UI.
    bool HandleIntimacyTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey);

    // Settings page
    void ShowSettingsPage(bool show);
    void RefreshSettingsPageUi() override;
    bool IsSettingsPageVisible() const { return settings_page_visible_; }
    void HandleSettingsTouchPress(int x, int y);
    bool HandleSettingsTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey);
    bool HandleSettingsTouchHold(int x, int y);

    /** Fullscreen PC dictation (Telnet): hold finger to stream STT to computer. */
    /** @param return_to_home 仅用户点「返回主页」时为 true，切到其他圆环项时勿改主界面 */
    void ShowTelnetDictationPage(bool show, bool return_to_home = false);
    bool IsTelnetDictationPageVisible() const { return telnet_dictation_page_visible_; }
    /** Returns true if consumed (back / toggle). */
    bool HandleTelnetDictationTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey);
    void RefreshTelnetDictationTransmissionUi(DeviceState state);

    /** Fullscreen OpenClaw entry page (with back button). */
    /** @param return_to_home 仅用户点「返回主页」时为 true */
    void ShowOpenClawPage(bool show, bool return_to_home = false);
    bool IsOpenClawPageVisible() const { return openclaw_page_visible_; }
    /** OpenClaw 全屏：聆听态显示波纹，播报态在 hint 区显示字幕并关波纹。 */
    void RefreshOpenClawConversationUi(DeviceState state);
    bool HandleOpenClawTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey);

    // Countdown / hourglass page
    void ShowHourglassPage(bool show);
    /** MCP/语音：设置时长、切到倒计时页并立即开始计时。duration_seconds 范围 1..86399。 */
    bool StartCountdownAndShow(int duration_seconds);
    /** MCP：仅打开倒计时页（设置界面，不自动开始）。 */
    void OpenCountdownApp();
    bool IsHourglassPageVisible() const { return hourglass_page_visible_; }
    /** 倒计时 UI 因圆环菜单暂隐(页顶进菜单),尚未退出倒计时页。 */
    bool IsHourglassSuspendedForRingMenu() const { return hourglass_ui_hidden_for_ring_; }
    /** 圆环选中非倒计时模块前调用:退出倒计时栈,避免 OnRingMenuHidden 误恢复倒计时层。 */
    void LeaveHourglassForOtherRingModule();
    bool HandleHourglassTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey);
    void HandleHourglassPickerFingerDown(int x, int y);
    bool HandleHourglassPickerFingerMove(int x, int y);

    // Get emote handle for internal use
    emote_handle_t GetEmoteHandle() const { return emote_handle_; }

private:
    void BuildMusicUi();
    void ApplyMusicIconLayout();
    void EnsureMusicIconsLoadedUnderLock();
    void SyncMusicIconVisibilityUnderLock(bool page_visible, bool main_visible);
    void UpdateMusicUi();
    void UpdateMusicDownloadUi();
    void ShowMusicDownloadProgress(bool show);
    void ShowMusicNotice(const char* text, int duration_ms);
    void UpdateMusicLyricLine();
    void SetDefaultEmoteUiVisible(bool visible);
    void ShowStartupStatus(const char* text);
    void HideStartupStatus();
    void EnsureStartupStatusUiUnderLock();
    void PaintStartupStatusLabelUnderLock(const char* text);
    /** 仅表情主界面（home_chat）显示右上角电量图标。 */
    bool ShouldShowBatteryIconUi() const { return home_chat_visible_ && !success_screen_visible_; }
    void HideBatteryIconUi();
    /** 读取板级电量并刷新 battery_full_icon / battery_charging_icon（互斥显示）。 */
    void RefreshBatteryIconUi();
    void SetBatteryIconsLayerVisible(bool visible);
    void BuildBatteryLevelIndicatorUi();
    void UpdateBatteryLevelIndicator(int percent, bool charging, bool has_battery);
    void BuildNetworkStatusUi();
    void RefreshNetworkStatusUi(bool update_signal = false);
    void SetNetworkStatusUiVisible(bool visible);
    void ReclaimNetworkStatusSlot(bool update_signal = false);
    /** Hide eye/listen/default emote widgets while music page is foreground. Requires emote_lock. */
    void HideDefaultEmoteForMusicPageUnderLock();
    void ClearDefaultEmoteUiTransientText();
    void BuildIntimacyUi();
    void UpdateIntimacyUi();
    void SetIntimacyUiVisible(bool visible);
    /** Turn off intimacy layer. If restore_main_emote_ui, show default emote again (main/home). */
    void DismissIntimacyPageInternal(bool restore_main_emote_ui = true);
    /** Hide music UI timers/widgets only; caller sets default emote / status bar. Requires emote_lock. */
    void DismissMusicPageLayerInternal();
    /** Hide alarm clock fullscreen UI only; caller restores default emote. Requires emote_lock. */
    void DismissClockPageLayerInternal();
    void BuildRingMenuUi();
    /** Caller must hold emote_lock. */
    void TriggerRingMenuFromBottomUnderLock(bool animate_from_bottom);
    void RetryShowRingMenuSoon(bool animate_from_bottom);
    void ScheduleReturnToMainMenu();
    void BuildRingMenuImage();
    void RefreshRingMenuImage();
    bool BuildRingMenuIcons();
    void BuildRingMenuCenterClockUi();
    void RefreshRingMenuCenterClock();
    void SetRingMenuCenterClockPosition(int ring_x, int ring_y);
    void SetRingMenuCenterClockVisible(bool visible);
    void SetRingMenuPosition(int x, int y);
    void SetRingMenuVisible(bool visible);
    void StartRingMenuAnimation(int from_y, int to_y, bool hiding);
    void OnRingMenuShown();
    void OnRingMenuHidden();
    /** Same as HideRingMenuImmediate but caller already holds emote_lock (no nested lock). */
    void HideRingMenuImmediateUnderLock();
    static void OnMusicTick(void* arg);
    static void OnMusicUiGuardTick(void* arg);
    static void OnMusicNoticeTimer(void* arg);
    static void OnRingAnimTick(void* arg);
    static void OnSettingsScrollInertiaTick(void* arg);
    static void OnSettingsBtScanTick(void* arg);
    static void DeferredBuildMusicUiCallback(void* user_data);

    virtual bool Lock(int timeout_ms = 0) override;
    virtual void Unlock() override;

    void BuildClockUi();
    void UpdateClockListUi();
    void SetClockUiVisible(bool visible);
    void SetClockCreateUiVisible(bool visible);
    void UpdateClockCreateUi();
    void AddAlarmFromSelection();
    void ApplyClockPickerStepDelta(int step_count);
    bool IsYInClockPickerBand(int y) const;
    void BuildWifiQrUi();
    void SetWifiQrUiVisible(bool visible);
    void BuildSuccessScreenUi();
    void SetSuccessScreenUiVisible(bool visible);
    void BuildOtaProgressUi();
    void SetOtaProgressUiVisible(bool visible);
    void PrepareExclusiveOtaProgressUnderLock();
    void BuildPowerOverlayUi();
    void ClearPowerOverlayUnderLock();
    void SetPowerOverlayVisible(bool visible);
    void ClearPanelResidualFrame();
    bool IsDefaultEmoteAllowed() const;
    bool IsAnyNonChatUiVisible() const;
    void SuppressDefaultEmoteUi();
    void SuppressDefaultEmoteUiUnderLock();
    void HideBatteryIconUiUnderLock();
    static void BootAnimationTask(void* arg);
    /** Returns the SPIFFS-loaded text font (full CJK), or the basic builtin
     *  ASCII font as a fallback. The returned pointer is owned elsewhere.
     *  音乐页/时钟页等需要 CJK 完整字形的标签应统一走这个访问器。 */
    const void* GetClockCjkFont() const;

    // Alarm scheduler (runs in the background regardless of which page is up).
    void StartAlarmTicker();
    void StopAlarmTicker();
    void CheckAlarmsTick();
    void TriggerAlarm(const AlarmItem& alarm);
    static void OnAlarmTick(void* arg);

    // NVS persistence — alarms survive reboots.
    void LoadAlarmsFromNvs();
    void SaveAlarmsToNvs();

    // Full-screen "stop alarm" overlay & re-ringing loop.
    void BuildAlarmRingingUi();
    void ShowAlarmRingingOverlay(const AlarmItem& alarm);
    void RingingTick();
    static void OnRingingTick(void* arg);


    void BuildHourglassUi();
    void SetHourglassUiVisible(bool visible);
    /** Hide countdown layer and clear label text (requires emote_lock when called from display.cc). */
    void DismissHourglassPageLayerInternal();
    void UpdateHourglassUi();
    void StartHourglassCountdown();
    void StopHourglassCountdown(bool finished);
    void CloseHourglassPage();
    bool IsYInHourglassPickerBand(int y) const;
    void ApplyHourglassPickerStepDelta(int step_count);
    void HandleHourglassPickerFingerUp();
    static void OnHourglassTick(void* arg);

    // Settings UI
    void BuildSettingsUi();
    void RefreshSettingsUi();
    void AlignSettingsRows();
    void ApplySettingsListLayout();
    bool IsSettingsScrollableList() const;
    bool ApplySettingsScrollDeltaUnderLock(int dy);
    void StartSettingsScrollInertia(float velocity_px_s);
    void StopSettingsScrollInertia();
    void ResetSettingsTouchGesture();
    void SetSettingsRowActive(gfx_obj_t* row, bool active);

    void BuildPictureUi();
    bool RefreshSdPictureList();
    bool LoadSdPictureAt(size_t index, size_t slot);
    bool ShowPictureAt(size_t index);
    bool StartPictureSwitch(bool next);
    void ShowPictureLoadFailedUi();
    void SetPictureLayerVisible(bool visible);
    void SetPictureInfoVisible(bool visible);
    void RefreshPictureInfoUi();
    static void OnPictureAnimTick(void* arg);
    static void OnPictureLoopTick(void* arg);
    static void DeferredForceShowRingMenuCallback(void* user_data);

    void BuildBatteryWarningPopupUi();
    void ShowBatteryWarningPopup(const char* text, int duration_ms);
    void HideBatteryWarningPopupUnderLock();
    static void OnBatteryWarningTimer(void* arg);
    void BuildNotificationPopupUi();
    void ShowNotificationPopup(const char* text, int duration_ms);
    void HideNotificationPopupUnderLock();
    static void OnNotificationPopupTimer(void* arg);

    emote_handle_t emote_handle_ = nullptr;
    gfx_handle_t gfx_core_handle_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    bool boot_animation_running_ = false;
    bool boot_animation_finished_ = false;
    bool boot_pending_connecting_status_ = false;
    std::string startup_status_text_;
    gfx_obj_t* boot_anim_ = nullptr;
    gfx_timer_handle_t music_ui_defer_timer_ = nullptr;
    gfx_obj_t* music_back_menu_label_ = nullptr;
    gfx_obj_t* music_title_label_ = nullptr;
    gfx_obj_t* music_time_label_ = nullptr;
    gfx_obj_t* music_ctrl_label_ = nullptr;
    gfx_obj_t* music_bottom_label_ = nullptr;
    // 歌词（来自本地 .lrc）。加载失败/为空时显示“暂无歌词”。
    gfx_obj_t* music_lyric_prev_label_ = nullptr;
    gfx_obj_t* music_lyric_label_ = nullptr;
    gfx_obj_t* music_lyric_next_label_ = nullptr;
    std::vector<std::pair<int, std::string>> music_lyrics_;
    int music_lyric_index_ = -1;
    bool music_lyrics_loaded_ = false;
    // 歌单弹层（SD 卡歌曲列表，可滚动，点击播放）
    bool music_playlist_visible_ = false;
    gfx_obj_t* music_playlist_mask_ = nullptr;  // 全屏遮罩，遮住播放界面
    gfx_obj_t* music_playlist_bg_ = nullptr;
    gfx_obj_t* music_playlist_title_ = nullptr;
    gfx_obj_t* music_playlist_list_ = nullptr;
    gfx_obj_t* music_playlist_back_btn_ = nullptr;  // 歌单页底部居中「返回」
    std::vector<std::string> music_playlist_tracks_;
    int music_playlist_scroll_ = 0;   // 当前窗口起始 index
    int music_playlist_window_ = 7;   // 每屏显示条目数
    // “更多”弹层（在线播放：下载歌词到 SD 卡）
    bool music_more_menu_visible_ = false;
    gfx_obj_t* music_more_bg_ = nullptr;
    gfx_obj_t* music_more_download_btn_ = nullptr;
    gfx_obj_t* music_more_progress_btn_ = nullptr;
    bool music_download_progress_visible_ = false;
    gfx_obj_t* music_download_mask_ = nullptr;
    gfx_obj_t* music_download_bg_ = nullptr;
    gfx_obj_t* music_download_title_ = nullptr;
    gfx_obj_t* music_download_progress_ = nullptr;
    gfx_obj_t* music_download_hint_ = nullptr;
    gfx_obj_t* music_download_cancel_btn_ = nullptr;
    gfx_obj_t* music_download_exit_btn_ = nullptr;
    gfx_obj_t* music_notice_bg_ = nullptr;
    gfx_obj_t* music_notice_label_ = nullptr;
    gfx_obj_t* music_icon_last_ = nullptr;
    gfx_obj_t* music_icon_next_ = nullptr;
    gfx_obj_t* music_icon_start_ = nullptr;
    gfx_obj_t* music_icon_stop_ = nullptr;
    gfx_obj_t* music_icon_menu_ = nullptr;
    gfx_obj_t* music_icon_more_ = nullptr;
    gfx_obj_t* music_icon_volume_ = nullptr;
    std::array<gfx_obj_t*, 4> music_icon_volume_objs_ = {nullptr, nullptr, nullptr, nullptr};
    gfx_image_dsc_t music_icon_dsc_last_ = {};
    gfx_image_dsc_t music_icon_dsc_next_ = {};
    gfx_image_dsc_t music_icon_dsc_start_ = {};
    gfx_image_dsc_t music_icon_dsc_stop_ = {};
    gfx_image_dsc_t music_icon_dsc_menu_ = {};
    gfx_image_dsc_t music_icon_dsc_more_ = {};
    gfx_image_dsc_t music_icon_dsc_volume_ = {};
    void* music_icon_cache_last_ = nullptr;
    void* music_icon_cache_next_ = nullptr;
    void* music_icon_cache_start_ = nullptr;
    void* music_icon_cache_stop_ = nullptr;
    void* music_icon_cache_menu_ = nullptr;
    void* music_icon_cache_more_ = nullptr;
    void* music_icon_cache_volume_ = nullptr;
    bool music_icon_last_ready_ = false;
    bool music_icon_next_ready_ = false;
    bool music_icon_start_ready_ = false;
    bool music_icon_stop_ready_ = false;
    bool music_icon_menu_ready_ = false;
    bool music_icon_more_ready_ = false;
    std::array<bool, 4> music_volume_icon_ready_ = {};
    std::array<gfx_image_dsc_t, 4> music_volume_icon_dscs_ = {};
    std::array<void*, 4> music_volume_icon_caches_ = {nullptr, nullptr, nullptr, nullptr};
    esp_timer_handle_t music_tick_timer_ = nullptr;
    esp_timer_handle_t music_ui_guard_timer_ = nullptr;
    esp_timer_handle_t music_notice_timer_ = nullptr;
    std::vector<std::string> music_tracks_;
    size_t music_track_index_ = 0;
    int music_progress_seconds_ = 0;
    int music_duration_seconds_ = 0;
    bool music_paused_ = false;
    int music_volume_level_index_ = 0; // 0/1/2/3 -> 0/25/60/100
    /** Set only after every music UI object was created and laid out; avoids partial-build deadlock. */
    bool music_ui_built_ = false;
    bool music_page_visible_ = false;

    // BuildMusicUi 是 deferred 1ms 异步触发的，可能比 emote_apply_fonts 还早。
    // 那时 emote_get_text_font 返回 NULL，title/lyric 会用回退的 basic 子集字体，
    // 导致"毛/易/名/人"等非常用字缺失。这里用一个"直到真字体可用才置位"的
    // 标志，每次 ShowMusicPage(true) 重试一次，拿到真字体后立即 apply 到
    // title/lyric 两个 label 上。
    bool music_label_font_applied_ = false;

    // Pet status page (intimacy + emotion + vitality)
    bool intimacy_page_visible_ = false;
    /** Gfx layer still drawn (may stay true if dismiss failed while flag cleared). */
    bool intimacy_ui_on_screen_ = false;
    int intimacy_value_ = 0;
    std::string intimacy_tier_;
    std::string intimacy_updated_at_;
    int pet_emotion_show_ = -1;
    std::string pet_emotion_tier_;
    int pet_vitality_value_ = -1;
    std::string pet_device_id_;
    gfx_obj_t* intimacy_title_label_ = nullptr;
    gfx_obj_t* intimacy_back_label_ = nullptr;
    /** Pet metrics: icon + title / percent / bar / subtitle per row (intimacy, emotion, vitality). */
    static constexpr size_t kPetMetricRows = 3;
    std::array<gfx_obj_t*, kPetMetricRows> pet_metric_icon_img_ = {nullptr, nullptr, nullptr};
    std::array<gfx_obj_t*, kPetMetricRows> pet_metric_title_label_ = {nullptr, nullptr, nullptr};
    std::array<gfx_obj_t*, kPetMetricRows> pet_metric_pct_label_ = {nullptr, nullptr, nullptr};
    /** Solid progress strip: dark track + accent fill (gfx label backgrounds — no ASCII bar). */
    std::array<gfx_obj_t*, kPetMetricRows> pet_metric_bar_track_ = {nullptr, nullptr, nullptr};
    std::array<gfx_obj_t*, kPetMetricRows> pet_metric_bar_fill_ = {nullptr, nullptr, nullptr};
    std::array<gfx_obj_t*, kPetMetricRows> pet_metric_sub_label_ = {nullptr, nullptr, nullptr};
    std::array<void*, kPetMetricRows> pet_metric_icon_cache_ = {nullptr, nullptr, nullptr};
    std::array<gfx_image_dsc_t, kPetMetricRows> pet_metric_icon_dsc_ = {};
    gfx_obj_t* intimacy_device_label_ = nullptr;
    gfx_obj_t* intimacy_hint_label_ = nullptr;
    bool picture_page_visible_ = false;

    std::array<gfx_obj_t*, 2> picture_imgs_ = {nullptr, nullptr};
    std::array<gfx_image_dsc_t, 2> picture_image_dscs_ = {};
    std::array<uint8_t*, 2> picture_image_data_ = {nullptr, nullptr};
    std::array<size_t, 2> picture_image_data_size_ = {0, 0};
    std::vector<std::string> picture_files_;
    size_t picture_index_ = 0;
    size_t picture_active_slot_ = 0;
    bool picture_info_visible_ = false;
    bool picture_load_failed_ = false;
    bool picture_loop_play_ = false;
    bool picture_random_play_ = false;
    int picture_loop_interval_sec_ = 5;
    esp_timer_handle_t picture_anim_timer_ = nullptr;
    esp_timer_handle_t picture_loop_timer_ = nullptr;
    int picture_anim_step_ = 0;
    int picture_anim_total_steps_ = 12;
    int picture_anim_direction_ = 1; // 1: next enters from right, -1: previous enters from left
    gfx_obj_t* picture_back_label_ = nullptr;
    gfx_obj_t* picture_name_label_ = nullptr;
    /** 循环 / 间隔 / 顺序 合并为一行 */
    gfx_obj_t* picture_settings_label_ = nullptr;

    bool ring_menu_visible_ = false;
    /** 圆环 Home 进入的喵伴表情对话主界面（非圆环、非全屏子页）。 */
    bool home_chat_visible_ = false;
    /** 配网模式持续提示态:仅聊天主界面允许显示；圆环/全屏应用仍隐藏默认层。 */
    bool wifi_config_hint_active_ = false;
    bool wifi_qr_page_visible_ = false;
    bool success_screen_visible_ = false;
    gfx_obj_t* startup_status_label_ = nullptr;
    gfx_obj_t* network_status_icon_label_ = nullptr;
    gfx_obj_t* network_status_4g_label_ = nullptr;
    const char* network_status_cached_icon_ = nullptr;
    bool network_status_cached_is_4g_ = false;
    int64_t network_status_last_refresh_us_ = 0;
    gfx_obj_t* battery_level_frame_ = nullptr;
    gfx_obj_t* battery_level_fill_ = nullptr;
    gfx_obj_t* wifi_qr_bg_ = nullptr;
    gfx_obj_t* wifi_qr_title_ = nullptr;
    gfx_obj_t* wifi_qrcode_ = nullptr;
    gfx_obj_t* wifi_qr_device_ = nullptr;
    gfx_obj_t* wifi_qr_hint_ = nullptr;
    gfx_obj_t* success_screen_bg_ = nullptr;
    gfx_obj_t* success_screen_icon_ = nullptr;
    gfx_obj_t* success_screen_label_ = nullptr;
    gfx_obj_t* ota_progress_bg_ = nullptr;
    gfx_obj_t* ota_progress_title_ = nullptr;
    gfx_obj_t* ota_progress_percent_ = nullptr;
    gfx_obj_t* ota_progress_track_ = nullptr;
    gfx_obj_t* ota_progress_fill_ = nullptr;
    gfx_obj_t* ota_progress_detail_ = nullptr;
    gfx_obj_t* power_overlay_bg_ = nullptr;
    gfx_obj_t* power_overlay_label_ = nullptr;
    gfx_obj_t* battery_warning_bg_ = nullptr;
    gfx_obj_t* battery_warning_label_ = nullptr;
    esp_timer_handle_t battery_warning_timer_ = nullptr;
    gfx_obj_t* notification_popup_bg_ = nullptr;
    gfx_obj_t* notification_popup_label_ = nullptr;
    esp_timer_handle_t notification_popup_timer_ = nullptr;
    /** ReturnToMainMenu 过程中禁止 Show*Page(false) 短暂恢复表情待机层。 */
    bool suppress_idle_emote_restore_ = false;
    bool return_to_main_menu_scheduled_ = false;

    // Ring menu show retry (when emote_lock is busy at swipe time)
    bool ring_menu_show_pending_ = false;
    bool ring_menu_pending_animate_from_bottom_ = true;
    esp_timer_handle_t ring_menu_retry_timer_ = nullptr;
    /** Force-show ring menu via gfx_timer (runs on gfx task; avoids emote_lock deadlocks). */
    gfx_timer_handle_t ring_menu_force_timer_ = nullptr;
    gfx_obj_t* ring_center_date_label_ = nullptr;
    gfx_obj_t* ring_center_time_label_ = nullptr;
    gfx_obj_t* ring_menu_img_ = nullptr;
    gfx_image_dsc_t ring_menu_image_dsc_ = {};
    std::vector<uint8_t> ring_menu_image_data_;
    static constexpr size_t kRingIconCount = 9;
    std::array<gfx_obj_t*, kRingIconCount> ring_icon_objs_ = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    std::array<gfx_image_dsc_t, kRingIconCount> ring_icon_dscs_ = {};
    std::array<void*, kRingIconCount> ring_icon_caches_ = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    esp_timer_handle_t ring_anim_timer_ = nullptr;
    int ring_anim_from_y_ = 0;
    int ring_anim_to_y_ = 0;
    int ring_anim_step_ = 0;
    int ring_anim_total_steps_ = 10;
    bool ring_anim_hiding_ = false;
    int ring_pressed_segment_ = -1;

    // Clock page state
    bool clock_page_visible_ = false;
    bool clock_create_visible_ = false;
    gfx_obj_t* clock_page_bg_ = nullptr;
    gfx_obj_t* clock_title_label_ = nullptr;
    gfx_obj_t* clock_back_label_ = nullptr;
    gfx_obj_t* clock_add_label_ = nullptr;
    static constexpr size_t kClockListRows  = 4;  // visible rows on the round disc
    static constexpr size_t kClockMaxAlarms = 16; // total alarms allowed (NVS-backed)
    std::array<gfx_obj_t*, kClockListRows> clock_alarm_rows_ = {nullptr, nullptr, nullptr, nullptr};
    int clock_list_scroll_ = 0;                   // index of the topmost visible alarm
    gfx_obj_t* clock_empty_hint_ = nullptr;

    // Create-alarm overlay
    gfx_obj_t* clock_create_bg_ = nullptr;
    gfx_obj_t* clock_create_title_ = nullptr;
    gfx_obj_t* clock_create_cancel_ = nullptr;
    gfx_obj_t* clock_create_ok_ = nullptr;
    gfx_obj_t* clock_create_delete_ = nullptr;
    static constexpr int kPickerCols = 2; // hour / minute (weekday is a button row)
    static constexpr int kPickerRows = 3; // show 3 rows on round disc; middle is selected
    std::array<std::array<gfx_obj_t*, kPickerRows>, kPickerCols> clock_picker_labels_ = {};
    std::array<gfx_obj_t*, 7> clock_weekday_btns_ = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    gfx_obj_t* clock_picker_label_hour_  = nullptr; // "时"
    gfx_obj_t* clock_picker_label_minute_ = nullptr; // "分"
    int clock_picker_focus_col_ = 0;
    int clock_picker_weekday_ = 0; // 0..6 (Mon..Sun)
    uint8_t clock_picker_weekday_mask_ = 0; // multi-select weekday mask
    int clock_picker_hour_ = 8;    // 0..23
    int clock_picker_minute_ = 0;  // 0..59
    bool clock_edit_mode_ = false;
    int clock_edit_index_ = -1;

    // Time-picker finger drag (TOUCH_HOLD) — avoids "only moves on release" feeling.
    bool clock_picker_drag_made_change_ = false;
    int clock_picker_drag_last_y_ = -1;
    int clock_picker_drag_acc_ = 0;

    std::vector<AlarmItem> alarms_;

    // Alarm scheduler — fires periodically to check whether any saved alarm
    // matches the current local time; deduplicates so each alarm rings at
    // most once per minute.
    esp_timer_handle_t alarm_check_timer_ = nullptr;
    int last_alarm_fired_minute_key_ = -1;        // year_day*1440 + hour*60 + minute
    std::vector<int> alarm_last_fired_keys_;      // parallel to alarms_

    // Full-screen "stop alarm" overlay
    bool alarm_ringing_ = false;
    AlarmItem ringing_alarm_ = {};
    int ringing_elapsed_sec_ = 0;
    int alarm_prev_output_volume_ = -1; // restore after alarm stops
    static constexpr int kRingingMaxSeconds = 15; // auto-dismiss after 15 sec
    esp_timer_handle_t alarm_ringing_timer_ = nullptr;
    gfx_obj_t* alarm_ring_bg_ = nullptr;
    gfx_obj_t* alarm_ring_title_ = nullptr;
    gfx_obj_t* alarm_ring_time_ = nullptr;
    gfx_obj_t* alarm_ring_stop_btn_ = nullptr;


    bool hourglass_page_visible_ = false;
    bool hourglass_ui_hidden_for_ring_ = false;
    bool hourglass_running_ = false;
    bool hourglass_paused_ = false;
    bool hourglass_finished_ = false;
    int hourglass_focus_col_ = 2; // 0 hour, 1 minute, 2 second
    int hourglass_hours_ = 0;
    int hourglass_minutes_ = 5;
    int hourglass_seconds_ = 0;
    int hourglass_total_seconds_ = 5 * 60;
    int hourglass_remaining_seconds_ = 5 * 60;
    int hourglass_last_total_seconds_ = 5 * 60;
    int hourglass_drag_last_y_ = -1;
    int hourglass_drag_acc_ = 0;
    bool hourglass_drag_made_change_ = false;
    esp_timer_handle_t hourglass_timer_ = nullptr;
    gfx_obj_t* hourglass_bg_ = nullptr;
    gfx_obj_t* hourglass_title_ = nullptr;
    gfx_obj_t* hourglass_main_ = nullptr;
    gfx_obj_t* hourglass_sub_ = nullptr;
    gfx_obj_t* hourglass_top_ = nullptr;
    gfx_obj_t* hourglass_bottom_ = nullptr;
    std::array<gfx_obj_t*, 3> hourglass_picker_top_cols_ = {nullptr, nullptr, nullptr};
    std::array<gfx_obj_t*, 3> hourglass_picker_main_cols_ = {nullptr, nullptr, nullptr};
    std::array<gfx_obj_t*, 2> hourglass_picker_main_seps_ = {nullptr, nullptr};
    std::array<gfx_obj_t*, 3> hourglass_picker_bottom_cols_ = {nullptr, nullptr, nullptr};
    gfx_obj_t* hourglass_ok_btn_ = nullptr;
    gfx_obj_t* hourglass_left_btn_ = nullptr;
    gfx_obj_t* hourglass_right_btn_ = nullptr;

    bool settings_page_visible_ = false;
    bool settings_about_visible_ = false;
    bool settings_wifi_visible_ = false;
    bool settings_wifi_detail_visible_ = false;
    bool settings_volume_visible_ = false;
    bool settings_brightness_visible_ = false;
    bool settings_language_visible_ = false;
    bool settings_bluetooth_visible_ = false;
    bool settings_bluetooth_speaker_visible_ = false;
    bool settings_bluetooth_source_visible_ = false;
    bool settings_bluetooth_source_results_visible_ = false;
    bool settings_bluetooth_source_saved_visible_ = false;
    bool settings_bluetooth_source_scanning_ = false;
    bool settings_bluetooth_source_connect_refresh_ = false;
    int64_t settings_bluetooth_scan_start_us_ = 0;
    int settings_list_scroll_y_ = 0;
    int settings_touch_start_x_ = -1;
    int settings_touch_start_y_ = -1;
    bool settings_touch_dragging_ = false;
    bool settings_touch_suppress_click_ = false;
    int settings_scroll_hold_anchor_y_ = -1;
    int settings_scroll_last_y_ = -1;
    int64_t settings_scroll_last_time_us_ = 0;
    float settings_scroll_velocity_px_s_ = 0.0f;
    bool settings_scroll_inertia_active_ = false;
    esp_timer_handle_t settings_scroll_timer_ = nullptr;
    esp_timer_handle_t settings_bluetooth_scan_timer_ = nullptr;
    std::array<bool, 12> settings_row_enabled_ = {};
    gfx_obj_t* settings_page_bg_ = nullptr;
    gfx_obj_t* settings_title_label_ = nullptr;
    gfx_obj_t* settings_back_label_ = nullptr;

    // Rows are clickable; refresh updates both text + active styling.
    gfx_obj_t* settings_realtime_row_label_ = nullptr;
    gfx_obj_t* settings_doa_row_label_ = nullptr;
    gfx_obj_t* settings_wifi_row_label_ = nullptr;
    gfx_obj_t* settings_mute_row_label_ = nullptr;
    gfx_obj_t* settings_power_save_row_label_ = nullptr;
    gfx_obj_t* settings_brightness_row_label_ = nullptr;
    gfx_obj_t* settings_gyro_row_label_ = nullptr;
    gfx_obj_t* settings_head_touch_row_label_ = nullptr;
    gfx_obj_t* settings_language_row_label_ = nullptr;
    gfx_obj_t* settings_bluetooth_row_label_ = nullptr;
    gfx_obj_t* settings_shutdown_row_label_ = nullptr;
    gfx_obj_t* settings_about_row_label_ = nullptr;
    gfx_obj_t* settings_battery_label_ = nullptr;
    gfx_obj_t* settings_hint_label_ = nullptr;
    gfx_obj_t* settings_volume_track_ = nullptr;
    gfx_obj_t* settings_volume_indicator_ = nullptr;
    gfx_obj_t* settings_volume_knob_ = nullptr;
    // 设备信息页：属性值单独标签（激活样式）
    gfx_obj_t* settings_info_value_0_ = nullptr;
    gfx_obj_t* settings_info_value_1_ = nullptr;
    gfx_obj_t* settings_info_value_2_ = nullptr;
    gfx_obj_t* settings_info_value_3_ = nullptr;
    gfx_obj_t* settings_info_value_4_ = nullptr;
    gfx_obj_t* settings_info_value_5_ = nullptr;
    gfx_obj_t* settings_info_value_6_ = nullptr;

    void BuildTelnetDictationUi();
    void DestroyTelnetDictationUi();
    void RefreshTelnetDictationActionChrome();
    /** Create `gfx_anim` and bind the built-in `"listen"` wave asset; caller sets align. */
    bool CreateBindListenAnim(gfx_obj_t** out, const char* unique_name);
    void SetListenAnimTransmitting(gfx_obj_t* anim, bool on);
    bool telnet_dictation_page_visible_ = false;
    gfx_obj_t* telnet_dictation_bg_ = nullptr;
    gfx_obj_t* telnet_dictation_hint_ = nullptr;
    gfx_obj_t* telnet_dictation_target_ = nullptr;
    gfx_obj_t* telnet_dictation_title_ = nullptr;
    gfx_obj_t* telnet_dictation_back_ = nullptr;
    gfx_obj_t* telnet_dictation_toggle_ = nullptr;
    gfx_obj_t* telnet_dictation_mode_sub_ = nullptr;
    gfx_obj_t* telnet_dictation_mode_inj_ = nullptr;
    gfx_obj_t* telnet_dictation_enter_ = nullptr;
    gfx_obj_t* telnet_dictation_clear_ = nullptr;
    gfx_obj_t* telnet_dictation_listen_anim_ = nullptr;
    bool telnet_dictation_listening_ = false;
    bool telnet_dictation_has_content_ = false;

    void BuildOpenClawUi();
    bool openclaw_page_visible_ = false;
    gfx_obj_t* openclaw_bg_ = nullptr;
    gfx_obj_t* openclaw_title_ = nullptr;
    gfx_obj_t* openclaw_back_ = nullptr;
    gfx_obj_t* openclaw_hint_ = nullptr;
    std::string openclaw_hint_text_;
    gfx_obj_t* openclaw_toggle_ = nullptr;
    gfx_obj_t* openclaw_listen_anim_ = nullptr;
    /** 用户点击「开始对话」后处于拾音，至聆听结束或再次点击波纹为止。 */
    bool openclaw_mic_active_ = false;

};

} // namespace emote
