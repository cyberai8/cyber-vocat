#pragma once

#include "display/vocat_ui_display.h"
#include "brookesia/brookesia_subpages.h"
#include "brookesia/vocat_lvgl_port.h"
#include "brookesia/vocat_emotion_map.h"
#include "brookesia/vocat_eaf_player.h"

#include <array>
#include <memory>
#include <string>
#include <vector>

#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_touch.h>
#include <esp_mmap_assets.h>
#include <esp_timer.h>
#include <lvgl.h>

#include <esp_lv_fs.h>

class LvglGif;
class Backlight;

namespace vocat {

class BrookesiaDisplay : public VocatUiDisplay {
public:
    BrookesiaDisplay(esp_lcd_panel_handle_t panel, esp_lcd_panel_io_handle_t panel_io, int width, int height);
    ~BrookesiaDisplay() override;

    void SetEmotion(const char* emotion) override;
    void SetStatus(const char* status) override;
    void SetChatMessage(const char* role, const char* content) override;
    void ClearChatMessages() override;
    void ShowNotification(const char* notification, int duration_ms = 3000) override;
    void ShowSuccessScreen(const char* message) override;
    void ShowOtaProgress(int progress, size_t speed, const char* message = nullptr) override;
    void HideOtaProgress() override;
    void UpdateStatusBar(bool update_all = false) override;
    void SetupUI() override;
    void SetStartupBacklight(Backlight* backlight) { startup_backlight_ = backlight; }

    /** Register LCD touch with LVGL indev and install root gesture routing. */
    bool RegisterTouch(esp_lcd_touch_handle_t touch);

    bool ShowBootAnimation() override;
    void ShowPowerOverlay(const char* message, int hold_ms = 2000) override;
    void HidePowerOverlay() override;
    void SealPowerOffUi() override;

    bool IsHomeChatVisible() const override { return home_chat_visible_; }
    bool IsModuleSubPageVisible() const override;
    bool IsRingMenuVisible() const override { return ring_menu_visible_; }
    bool ShouldIgnoreHeadTouchForMenuUi() const override;
    void TriggerRingMenuFromBottom(bool animate_from_bottom = true) override;
    void HideRingMenuImmediate() override;
    void ReturnToMainMenu() override;
    void ForceShowRingMenuNow() override;
    void EnterHomeChatFromRing() override;
    void SetRingMenuPressedSegment(int segment) override;
    void ClearRingMenuPressedSegment() override;
    void RefreshAll() override;

    void ShowMusicPage(bool show) override;
    void ShowPicturePage(bool show) override;
    void ShowClockPage(bool show) override;
    void ShowSettingsPage(bool show) override;
    void RefreshSettingsPageUi() override;
    void ShowHourglassPage(bool show) override;
    void ShowIntimacyPage(bool show) override;
    void ShowOpenClawPage(bool show, bool return_to_home = false) override;
    void ShowTelnetDictationPage(bool show, bool return_to_home = false) override;

    void SetMusicTracks(const std::vector<std::string>& tracks) override;
    void RefreshMusicTracksFromSd() override;
    bool TryStartLocalMusicPlayback() override;
    std::string GetCurrentMusicTrackName() const override;
    void SyncMusicPlayback(const std::string& song_name, int duration_seconds, bool is_playing) override;
    bool IsMusicPageVisible() const override;
    bool IsMusicPlaylistVisible() const override;
    bool IsMusicMoreMenuVisible() const override;
    bool IsMusicDownloadProgressVisible() const override;
    bool IsMusicVolumePopupVisible() const override;
    void ToggleMusicPlaylist() override;
    void ToggleMusicMoreMenu() override;
    void ShowMusicVolumePopup(bool show) override;
    bool HandleMusicVolumeTouchPress(int x, int y) override;
    bool HandleMusicVolumeTouchMove(int x, int y) override;
    bool HandleMusicVolumeTouchRelease(int sx, int sy, int ex, int ey, int sdx, int sdy) override;
    bool HandleMusicPlaylistTouchRelease(int sdy, int sx, int sy, int ex, int ey) override;
    bool HandleMusicMoreMenuTouchRelease(int sx, int sy, int ex, int ey) override;
    bool HandleMusicDownloadProgressTouchRelease(int sx, int sy, int ex, int ey) override;
    bool LoadMusicLyricsFromFile(const std::string& lrc_path) override;
    void SetMusicLyricsFromTimestampedLines(const std::vector<std::pair<int, std::string>>& lines) override;
    void ClearMusicLyrics() override;
    bool HandleMusicCoverLyricsSwipe(int sdx) override;
    void MusicPrevious() override;
    void MusicNext() override;
    void MusicTogglePause() override;
    int MusicCycleVolumeLevel() override;
    void UpdateMusicPlaylistUi() override;

    void SetIntimacy(int value) override;
    void SetIntimacyTier(const char* tier) override;
    void SetIntimacyUpdatedAt(const char* iso_time) override;
    void SetPetEmotion(int show, const char* tier) override;
    void SetPetVitality(int value) override;
    void SetPetDeviceId(const char* device_id) override;
    int GetIntimacy() const override;
    bool IsIntimacyPageVisible() const override;
    bool HandleIntimacyTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey) override;

    bool IsPicturePageVisible() const override;
    bool HandlePictureTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey) override;

    size_t AlarmCount() const override;
    size_t AlarmCapacity() const override;
    bool AddAlarm(uint8_t hour, uint8_t minute, uint8_t weekday_mask = 0) override;
    bool AddAlarmAndShow(uint8_t hour, uint8_t minute, uint8_t weekday_mask = 0) override;
    void ShowAlarmRingingFromScheduler(const VocatUiDisplay::AlarmItem& alarm);
    bool DismissAlarmRingingLocked();
    void OpenAlarmApp() override;
    bool IsClockPageVisible() const override;
    bool IsAlarmRinging() const override;
    void DismissAlarmRinging() override;
    bool HandleClockTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey) override;
    void HandleClockPickerFingerDown(int x, int y) override;
    bool HandleClockPickerFingerMove(int x, int y) override;

    bool IsSettingsPageVisible() const override;
    void HandleSettingsTouchPress(int x, int y) override;
    bool HandleSettingsTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey) override;
    bool HandleSettingsTouchHold(int x, int y) override;

    bool IsTelnetDictationPageVisible() const override;
    void RefreshTelnetDictationTransmissionUi(DeviceState state) override;
    bool HandleTelnetDictationTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey) override;

    bool IsOpenClawPageVisible() const override;
    void RefreshOpenClawConversationUi(DeviceState state) override;
    void SetOpenClawBridgeStatus(bool connector_online, const char* pair_code) override;
    bool HandleOpenClawTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey) override;

    bool StartCountdownAndShow(int duration_seconds) override;
    void OpenCountdownApp() override;
    bool IsHourglassPageVisible() const override;
    bool IsHourglassSuspendedForRingMenu() const override;
    void LeaveHourglassForOtherRingModule() override;
    bool HandleHourglassTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey) override;
    void HandleHourglassPickerFingerDown(int x, int y) override;
    bool HandleHourglassPickerFingerMove(int x, int y) override;

    bool Lock(int timeout_ms = 0) override;
    void Unlock() override;
    bool TryDismissAlarmFromHeadTouch() override;

    void ShowQRCode(const char* url, const char* device_name = nullptr) override;
    void HideQRCode() override;
    void ReleaseWifiQrUi() override;
    void SetWifiConfigHint(const char* status, const char* hint) override;
    void ClearWifiConfigHint() override;
    bool IsWifiConfigHintActive() const override { return wifi_config_hint_active_; }
    bool IsWifiQrPageVisible() const override { return wifi_qr_page_visible_; }

    bool TrimForBlufiProvisioning() override;
    bool SuspendForBlufiProvisioning() override;
    bool ResumeProvisioningUi() override;
    void ShowNetworkRestartHint(const char* message, int hold_ms = 2000) override;
    void ShowTemporaryFullscreenHint(const char* message, int hold_ms = 2000) override;

    bool LoadMmapIcon(const char* icon_name, lv_image_dsc_t* out_dsc, std::vector<uint8_t>* cache);

private:
    /** 切网络 / 关机共用：先关功放，再画深蓝全屏提示并停留 hold_ms。
     *  keep_barrier：关机后保持屏蔽，防止放闩后到掉电前其它 UI 再刷出来。 */
    void ShowFullscreenActionHint(const char* message, const char* subtitle, int hold_ms,
                                  bool keep_barrier = false);
    static constexpr int kRingSegmentCount = 9;
    static constexpr int kRingIconCount = 9;
    static constexpr int kRingOuterDiameter = 360;
    static constexpr int kRingInnerDiameter = 220;
    /** qin3 / pet sits near 12 o'clock; the rest follow clockwise. */
    static constexpr int kRingPetIconIndex = 6;
    /** Extra counterclockwise rotation from exact 12 o'clock, in degrees. */
    static constexpr float kRingCcWNudgeDeg = 2.0F;
    static float RingIconCenterAngleRad(size_t index);
    static int MapAtan2ToRingSegment(float dy, float dx);

    bool MountEafAssets();
    void BuildScreens();
    void BuildHomeScreen();
    void BuildRingMenuUi();
    void BuildRingMenuImage();
    void RefreshRingMenuImage();
    void ReleaseRingMenuImage();
    void BuildRingCenterClock(lv_obj_t* parent);
    void LoadRingIcons();
    void PlaceRingIcons();
    void EnsureRingIconsLoaded();
    void ReleaseRingIconPixelCaches();
    void UpdateRingMenuGeometry(int offset_y);
    void UpdateRingCenterClock(const struct tm& timeinfo);
    void SetRingMenuVisible(bool visible, int anim_from_y = 0, int anim_to_y = 0);
    /** Caller must hold display lock. Show ring over current subpage, then hide pages. */
    void ShowRingMenuOverSubpages();
    void SetHomeLayerVisible(bool visible);
    void HideAllSubPages();
    void PrepareSubPageForeground();
    void PrepareAlarmForeground();
    void RestoreHomeAfterAlarmDismiss();
    void EnsureSubPagesReady();
    void EnsureToastOverlay();
    void BuildOtaProgressUi();
    void SetOtaProgressUiVisible(bool visible);
    void PrepareExclusiveOtaProgressUnderLock();
    void PresentToast(const char* text);
    void DismissStatusMirroredToast();
    void ApplyEmotionIcon(const char* emotion);
    void StopEmotionEaf();
    void SyncIdleEmotionRotation();
    void StopIdleEmotionRotation();
    void RestartIdleEmotionTimer();
    void SyncIdleEmotionIndexFromCurrent();
    void AdvanceIdleEmotion();
    static void OnIdleEmotionTimer(void* arg);
    bool EnsureBootAnimationOverlayLocked();
    void HideBootAnimationOverlayLocked();
    bool StartBootLogoPlaybackLocked();
    bool StartBootGifPlaybackLocked();
    void StopBootGifPlaybackLocked(bool hide_overlay = true);
    void RaiseHomeChrome();
    void SetStatusIconsVisible(bool visible);
    void RefreshNetworkStatusIcon(bool force_update);
    void RefreshBatteryStatusIcon();
    void PaintPanelSolid(uint16_t rgb565);
    void PaintPanelRect(int x, int y, int w, int h, uint16_t rgb565);
    /** LVGL 已卸载时：改挂独占直写 color-done（同步 wait），勿置空以免撕裂。 */
    void DetachLvglPanelIoCallbacks();
    /** 量测/绘制一行 UTF-8 文字到面板（用内嵌大号字体，不依赖 LVGL 显示）。 */
    int MeasurePanelUtf8Width(const char* utf8) const;
    void PaintPanelUtf8Centered(const char* utf8, int center_y, uint16_t fg_rgb565, uint16_t bg_rgb565);
    int PaintPanelUtf8WrappedCentered(const char* utf8, int first_center_y, int max_width, int max_lines,
                                      int line_step, uint16_t fg_rgb565, uint16_t bg_rgb565);
    /** 关机/切网络：直写深蓝全屏提示（不依赖 SetupUI / root_screen / LVGL 对象树）。 */
    void PaintFullscreenActionHintPanel(const char* message, const char* subtitle);
    /** SetupUI 前：用 LVGL 默认 screen 画最小全屏提示，不触碰 Board::GetInstance。 */
    bool PaintEarlyLvglActionHint(const char* message, const char* subtitle);
    void EnsureActionHintBacklightOn();
    /** 先停 LVGL 再独占直写（避免 40 行 DMA 半屏）。 */
    void StopLvglForExclusivePanelPaint();
    /** LVGL 未恢复时：深色底 + 对勾 + 文字，避免配网成功停在默认白屏。 */
    void PaintProvisioningSuccessPanel(const char* message = nullptr);
    void ShowProvisioningFallbackMessage(const char* message);
    void PaintSuccessUiWithLvgl(const char* message);
    bool UpdateEmotionEafFramebuffer(uint32_t token);
    void RequestEmotionEafInvalidate();
    void PresentEmotionEafFrameLocked();
    bool EnsureEmotionRgb565Buffer(int index, size_t bytes);
    void FreeEmotionRgb565Buffers();
    void SyncEmotionRgb565Cache(const uint8_t* data, size_t bytes);
    bool ShouldAnimateEmotionEaf() const;
    void ConfigureEmotionImageLayout(int pair_w, int pair_h);
    void ConfigureEmotionImageLayoutCentered(int frame_w, int frame_h);
    bool ComposeMirroredEmotionFrame(const uint16_t* eye_rgb565, int eye_w, int eye_h, uint16_t* pair_rgb565,
                                     int pair_w, int pair_h) const;
    void ShowEmotionFallbackIcon(const char* emotion);
    bool StartBootEafPlaybackLocked();
    void FinishBootAnimation();
    static void BootAnimationTask(void* arg);
    static void OnEmotionEafInvalidateAsync(void* user_data);
    void RefreshStatusLabels();
    void BuildWifiQrUi();
    void SetWifiQrUiVisible(bool visible);
    void InstallPointerGestures();
    void ShowHappyTouchFeedback();
    int CalcRingSegment(int x, int y) const;
    bool HandleMusicMainIconTouch(int tx, int ty);
    void OnPointerPressed(int x, int y);
    void OnPointerPressing(int x, int y);
    void OnPointerReleased(int x, int y);
    void ProcessPointerRelease(int sx, int sy, int ex, int ey, int sdx, int sdy, bool suppress_music);
    static void OnRootPointerEvent(lv_event_t* e);
    /** LVGL9 does not deliver LV_EVENT_PRESSING to indev callbacks — poll while down. */
    static void OnPointerDragTimer(lv_timer_t* t);
    static void OnRingAnimTick(void* arg);
    static void OnNotificationTimer(void* arg);

    VocatLvglPort lvgl_;
    BrookesiaSubPages pages_;
    esp_lcd_panel_handle_t panel_;
    esp_lcd_panel_io_handle_t panel_io_;

    mmap_assets_handle_t assets_ = nullptr;
    esp_lv_fs_handle_t fs_handle_ = nullptr;

    lv_obj_t* root_screen_ = nullptr;
    lv_obj_t* home_screen_ = nullptr;
    lv_obj_t* ring_screen_ = nullptr;
    lv_obj_t* subpage_screen_ = nullptr;

    lv_obj_t* emotion_box_ = nullptr;
    lv_obj_t* emotion_img_ = nullptr;
    lv_obj_t* boot_overlay_ = nullptr;
    lv_obj_t* boot_img_ = nullptr;
    lv_obj_t* status_label_ = nullptr;
    lv_obj_t* toast_label_ = nullptr;
    lv_obj_t* chat_label_ = nullptr;
    lv_obj_t* clock_label_ = nullptr;
    lv_obj_t* power_overlay_label_ = nullptr;
    lv_obj_t* network_label_ = nullptr;
    lv_obj_t* network_4g_label_ = nullptr;
    lv_obj_t* battery_label_ = nullptr;
    lv_obj_t* ota_progress_overlay_ = nullptr;
    lv_obj_t* ota_progress_title_ = nullptr;
    lv_obj_t* ota_progress_percent_ = nullptr;
    lv_obj_t* ota_progress_bar_ = nullptr;
    lv_obj_t* ota_progress_detail_ = nullptr;
    const char* network_icon_ = nullptr;
    const char* battery_icon_ = nullptr;

    lv_obj_t* wifi_qr_screen_ = nullptr;
    lv_obj_t* wifi_qr_title_ = nullptr;
    lv_obj_t* wifi_qrcode_ = nullptr;
    lv_obj_t* wifi_qr_device_ = nullptr;
    lv_obj_t* wifi_qr_hint_ = nullptr;
    bool wifi_qr_page_visible_ = false;
    bool wifi_qr_ui_built_ = false;
    bool wifi_config_hint_active_ = false;

    lv_obj_t* ring_panel_ = nullptr;
    lv_obj_t* ring_menu_img_ = nullptr;
    lv_image_dsc_t ring_menu_image_dsc_{};
    std::vector<uint8_t> ring_menu_image_data_;
    std::array<lv_obj_t*, kRingIconCount> ring_icon_objs_{};
    std::array<lv_image_dsc_t, kRingIconCount> ring_icon_dscs_{};
    std::array<std::vector<uint8_t>, kRingIconCount> ring_icon_bufs_{};
    bool ring_icons_loaded_ = false;
    lv_image_dsc_t emotion_icon_dsc_{};
    std::vector<uint8_t> emotion_icon_buf_{};
    VocatEafPlayer emotion_eaf_player_;
    lv_image_dsc_t emotion_eaf_display_dsc_{};
    static constexpr size_t kEmotionEafCacheLine = 64;
    /** Matches 360_360/layout.json eye_anim x offset used by gfx auto-mirror. */
    static constexpr int kEmotionEyeLeftX = 10;
    uint8_t* emotion_eaf_rgb565_buf_[2] = {nullptr, nullptr};
    size_t emotion_eaf_rgb565_cap_[2] = {0, 0};
    uint8_t* emotion_eye_scratch_ = nullptr;
    size_t emotion_eye_scratch_cap_ = 0;
    int emotion_pair_w_ = 0;
    int emotion_pair_h_ = 0;
    int emotion_eaf_display_buf_ = 0;
    int emotion_eaf_ready_buf_ = -1;
    bool emotion_eaf_invalidate_scheduled_ = false;
    uint32_t emotion_eaf_token_ = 0;
    /** false for boot animation (centered, no eye mirror); true for normal emotions. */
    bool emotion_eaf_mirror_ = true;
    lv_image_dsc_t boot_logo_dsc_{};
    std::vector<uint8_t> boot_logo_buf_;
    bool boot_logo_showing_ = false;
    std::unique_ptr<LvglGif> boot_gif_player_;
    uint32_t boot_animation_token_ = 0;
    bool boot_animation_running_ = false;
    bool boot_animation_finished_ = false;
    Backlight* startup_backlight_ = nullptr;
    lv_obj_t* ring_clock_face_ = nullptr;
    std::array<lv_obj_t*, 60> ring_clock_ticks_{};
    std::array<std::array<lv_point_precise_t, 2>, 60> ring_clock_tick_points_{};
    std::array<lv_obj_t*, 4> ring_clock_digits_{};
    std::array<lv_obj_t*, 3> ring_clock_hands_{};
    std::array<std::array<lv_point_precise_t, 2>, 3> ring_clock_hand_points_{};

    esp_timer_handle_t ring_anim_timer_ = nullptr;
    esp_timer_handle_t notification_timer_ = nullptr;
    esp_timer_handle_t idle_emotion_timer_ = nullptr;
    size_t idle_emotion_index_ = 0;
    bool idle_emotion_rotation_active_ = false;
    bool idle_emotion_advancing_ = false;

    bool home_chat_visible_ = true;
    bool ring_menu_visible_ = false;
    bool subpages_initialized_ = false;
    bool lvgl_suspended_ = false;
    /** ResumeProvisioningUi 曾失败：避免再次 Init 卡住 LVGL 锁并刷屏报错。 */
    bool provisioning_resume_abandoned_ = false;
    /** 全屏操作提示（切网络 / 关机）展示期间：屏蔽 toast / 子页 / 圆环叠加。 */
    bool fullscreen_action_hint_active_ = false;
    lv_obj_t* fullscreen_action_overlay_ = nullptr;
    std::string last_action_hint_title_;
    std::string last_action_hint_subtitle_;

    int ring_pressed_segment_ = -1;
    int ring_anim_from_y_ = 0;
    int ring_anim_to_y_ = 0;
    int ring_anim_step_ = 0;
    int ring_anim_total_steps_ = 0;

    std::string current_emotion_file_ = "neutral";
    std::string pending_notification_;
    /** 开机阶段最近一次状态文案，用于开机动画结束后在中间连贯地续显，避免黑屏空窗。 */
    std::string last_startup_status_;
    bool status_toast_active_ = false;
    uint32_t picture_page_open_seq_ = 0;

    bool pointer_gestures_installed_ = false;
    bool suppress_music_release_ = false;
    bool pointer_tracking_ = false;
    int pointer_start_x_ = -1;
    int pointer_start_y_ = -1;
    int pointer_last_x_ = -1;
    int pointer_last_y_ = -1;
    lv_timer_t* pointer_drag_timer_ = nullptr;
};

}  // namespace vocat
