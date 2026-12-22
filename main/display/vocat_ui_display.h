#pragma once

#include "display.h"
#include "device_state.h"

#include <cstdint>
#include <string>
#include <vector>

namespace vocat {

/** VoCat 圆环 UI 抽象接口：EmoteDisplay 与 BrookesiaDisplay 共用。 */
class VocatUiDisplay : public Display {
public:
    struct AlarmItem {
        uint8_t weekday_mask = 0;
        uint8_t hour = 0;
        uint8_t minute = 0;
    };

    virtual ~VocatUiDisplay() = default;

    virtual bool ShowBootAnimation() { return false; }
    virtual bool StopAnimDialog() { return false; }
    virtual bool InsertAnimDialog(const char* emoji_name, uint32_t duration_ms) { return false; }
    /** 全屏关机提示；hold_ms 展示结束后返回（调用方再做硬件断电）。 */
    virtual void ShowPowerOverlay(const char* message, int hold_ms = 2000) {
        (void)message;
        (void)hold_ms;
    }
    virtual void HidePowerOverlay() {}
    /** 关机流程：在 ShowPowerOverlay 之后闩住 UI，直到掉电，避免其它界面刷回。 */
    virtual void SealPowerOffUi() {}

    virtual bool TrimForBlufiProvisioning() { return false; }
    virtual bool SuspendForBlufiProvisioning() { return false; }
    virtual bool ResumeProvisioningUi() { return false; }

    /** 切换网络 / 重新配网重启前：全屏提示约 hold_ms，并确保功放已关。 */
    virtual void ShowNetworkRestartHint(const char* message, int hold_ms = 2000) {
        (void)message;
        (void)hold_ms;
    }
    /** 启动等待充电等：临时全屏提示，结束后仍可继续使用 LVGL。 */
    virtual void ShowTemporaryFullscreenHint(const char* message, int hold_ms = 2000) {
        (void)message;
        (void)hold_ms;
    }

    virtual void ShowMusicPage(bool show) {}
    virtual void ShowPicturePage(bool show) {}
    virtual void SetMusicTracks(const std::vector<std::string>& tracks) {}
    virtual void RefreshMusicTracksFromSd() {}
    virtual bool TryStartLocalMusicPlayback() { return false; }
    virtual std::string GetCurrentMusicTrackName() const { return {}; }
    virtual void SyncMusicPlayback(const std::string& song_name, int duration_seconds, bool is_playing) {}
    virtual bool HandleMusicCoverLyricsSwipe(int sdx) { return false; }

    virtual bool IsHomeChatVisible() const { return false; }
    virtual bool IsModuleSubPageVisible() const { return false; }
    virtual bool IsMusicPageVisible() const { return false; }
    virtual bool IsMusicPlaylistVisible() const { return false; }
    virtual bool IsMusicMoreMenuVisible() const { return false; }
    virtual bool IsMusicDownloadProgressVisible() const { return false; }
    virtual bool IsMusicVolumePopupVisible() const { return false; }
    virtual void ToggleMusicPlaylist() {}
    virtual void ToggleMusicMoreMenu() {}
    virtual void ShowMusicVolumePopup(bool show) { (void)show; }
    virtual bool HandleMusicVolumeTouchPress(int x, int y) {
        (void)x;
        (void)y;
        return false;
    }
    virtual bool HandleMusicVolumeTouchMove(int x, int y) {
        (void)x;
        (void)y;
        return false;
    }
    virtual bool HandleMusicVolumeTouchRelease(int sx, int sy, int ex, int ey, int sdx, int sdy) {
        (void)sx;
        (void)sy;
        (void)ex;
        (void)ey;
        (void)sdx;
        (void)sdy;
        return false;
    }
    virtual bool HandleMusicPlaylistTouchRelease(int sdy, int sx, int sy, int ex, int ey) { return false; }
    virtual bool HandleMusicMoreMenuTouchRelease(int sx, int sy, int ex, int ey) { return false; }
    virtual bool HandleMusicDownloadProgressTouchRelease(int sx, int sy, int ex, int ey) { return false; }
    virtual bool LoadMusicLyricsFromFile(const std::string& lrc_path) { return false; }
    virtual void SetMusicLyricsFromTimestampedLines(const std::vector<std::pair<int, std::string>>& lines) {}
    virtual void ClearMusicLyrics() {}

    virtual void ShowIntimacyPage(bool show) {}
    virtual bool IsIntimacyPageVisible() const { return false; }
    virtual void SetIntimacy(int value) {}
    virtual void SetIntimacyTier(const char* tier) {}
    virtual void SetIntimacyUpdatedAt(const char* iso_time) {}
    virtual void SetPetEmotion(int show, const char* tier) {}
    virtual void SetPetVitality(int value) {}
    virtual void SetPetDeviceId(const char* device_id) {}
    virtual int GetIntimacy() const { return -1; }
    virtual bool IsPicturePageVisible() const { return false; }
    virtual bool HandlePictureTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey) { return false; }

    virtual bool IsRingMenuVisible() const { return false; }
    virtual bool ShouldIgnoreHeadTouchForMenuUi() const { return false; }
    virtual void TriggerRingMenuFromBottom(bool animate_from_bottom = true) {}
    virtual void SetWifiConfigHint(const char* status, const char* hint) {}
    virtual void ClearWifiConfigHint() {}
    virtual bool IsWifiConfigHintActive() const { return false; }
    virtual bool IsWifiQrPageVisible() const { return false; }
    virtual void HideRingMenu() {}
    virtual void HideRingMenuImmediate() {}
    virtual void ReturnToMainMenu() {}
    virtual void ForceShowRingMenuNow() {}
    virtual void EnterHomeChatFromRing() {}
    virtual void SetRingMenuPressedSegment(int segment) {}
    virtual void ClearRingMenuPressedSegment() {}
    virtual void MusicPrevious() {}
    virtual void MusicNext() {}
    virtual void MusicTogglePause() {}
    virtual int MusicCycleVolumeLevel() { return 0; }
    virtual void UpdateMusicPlaylistUi() {}
    virtual void RefreshAll() {}

    virtual void ShowClockPage(bool show) {}
    virtual size_t AlarmCount() const { return 0; }
    virtual size_t AlarmCapacity() const { return 0; }
    virtual bool AddAlarm(uint8_t hour, uint8_t minute, uint8_t weekday_mask = 0) { return false; }
    virtual bool AddAlarmAndShow(uint8_t hour, uint8_t minute, uint8_t weekday_mask = 0) { return false; }
    virtual void OpenAlarmApp() {}
    virtual bool IsClockPageVisible() const { return false; }
    virtual bool IsAlarmRinging() const { return false; }
    virtual void DismissAlarmRinging() {}
    virtual bool HandleClockTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey) { return false; }
    virtual void HandleClockPickerFingerDown(int x, int y) {}
    virtual bool HandleClockPickerFingerMove(int x, int y) { return false; }
    virtual void HandleClockPickerFingerUp() {}
    virtual bool HandleIntimacyTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey) { return false; }

    virtual void ShowSettingsPage(bool show) {}
    virtual bool IsSettingsPageVisible() const { return false; }
    virtual void RefreshSettingsPageUi() {}
    virtual void HandleSettingsTouchPress(int x, int y) {}
    virtual bool HandleSettingsTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey) { return false; }
    virtual bool HandleSettingsTouchHold(int x, int y) { return false; }

    virtual void ShowTelnetDictationPage(bool show, bool return_to_home = false) {}
    virtual bool IsTelnetDictationPageVisible() const { return false; }
    virtual bool HandleTelnetDictationTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey) { return false; }
    virtual void RefreshTelnetDictationTransmissionUi(DeviceState state) {}

    virtual void ShowOpenClawPage(bool show, bool return_to_home = false) {}
    virtual bool IsOpenClawPageVisible() const { return false; }
    virtual void RefreshOpenClawConversationUi(DeviceState state) {}
    virtual void SetOpenClawBridgeStatus(bool connector_online, const char* pair_code) {}
    virtual bool HandleOpenClawTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey) { return false; }

    virtual void ShowHourglassPage(bool show) {}
    virtual bool StartCountdownAndShow(int duration_seconds) { return false; }
    virtual void OpenCountdownApp() {}
    virtual bool IsHourglassPageVisible() const { return false; }
    virtual bool IsHourglassSuspendedForRingMenu() const { return false; }
    virtual void LeaveHourglassForOtherRingModule() {}
    virtual bool HandleHourglassTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey) { return false; }
    virtual void HandleHourglassPickerFingerDown(int x, int y) {}
    virtual bool HandleHourglassPickerFingerMove(int x, int y) { return false; }
};

inline VocatUiDisplay* GetVocatUiDisplay(Display* display)
{
    return dynamic_cast<VocatUiDisplay*>(display);
}

}  // namespace vocat
