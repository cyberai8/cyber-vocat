#pragma once

#include "settings.h"

namespace {

constexpr const char* kEspVocatSettingsNs = "esp_vocat";
constexpr bool kDefaultGyroEnabled = false;
constexpr bool kDefaultHeadTouchEnabled = false;
constexpr bool kDefaultRealtimeChatEnabled = false;

} // namespace

inline bool EspVocatGyroEnabled()
{
    Settings settings(kEspVocatSettingsNs, false);
    return settings.GetBool("gyro_enabled", kDefaultGyroEnabled);
}

inline void EspVocatSetGyroEnabled(bool enabled)
{
    Settings settings(kEspVocatSettingsNs, true);
    settings.SetBool("gyro_enabled", enabled);
}

/** 头顶触摸互动（含摸头话术）；NVS 键 head_touch（≤15 字符限制）。 */
inline bool EspVocatHeadTouchEnabled()
{
    Settings settings(kEspVocatSettingsNs, false);
    return settings.GetBool("head_touch", kDefaultHeadTouchEnabled);
}

inline void EspVocatSetHeadTouchEnabled(bool enabled)
{
    Settings settings(kEspVocatSettingsNs, true);
    settings.SetBool("head_touch", enabled);
}

inline bool EspVocatHeadTouchPositionEnabled()
{
    return EspVocatHeadTouchEnabled();
}

inline void EspVocatSetHeadTouchPositionEnabled(bool enabled)
{
    EspVocatSetHeadTouchEnabled(enabled);
}

/** 声源定位（DOA）：默认关闭，与设备端 AEC 互斥。 */
inline bool EspVocatDoaEnabled()
{
    Settings settings(kEspVocatSettingsNs, false);
    return settings.GetBool("doa_enabled", false);
}

inline void EspVocatSetDoaEnabled(bool enabled)
{
    Settings settings(kEspVocatSettingsNs, true);
    settings.SetBool("doa_enabled", enabled);
}

/** 实时聊天（设备端 AEC）：首次开机默认关闭；用户设置后从 NVS 恢复。 */
inline bool EspVocatRealtimeChatEnabled()
{
    Settings settings(kEspVocatSettingsNs, false);
    return settings.GetBool("realtime_chat", kDefaultRealtimeChatEnabled);
}

inline void EspVocatSetRealtimeChatEnabled(bool enabled)
{
    Settings settings(kEspVocatSettingsNs, true);
    settings.SetBool("realtime_chat", enabled);
}
