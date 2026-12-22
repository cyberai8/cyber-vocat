#pragma once

#include <atomic>
#include <cstring>
#include <memory>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "settings.h"

/*
 * IMPORTANT: Do NOT put these caches in an anonymous namespace.
 * This header is included from multiple .cc files; anonymous-namespace
 * statics would create a separate cache per TU, so settings UI and
 * Application would disagree after a toggle.
 */
namespace esp_vocat_settings {

constexpr const char* kNs = "esp_vocat";

inline std::atomic<bool>& GyroCache()
{
    static std::atomic<bool> v{false};
    return v;
}

inline std::atomic<bool>& HeadTouchCache()
{
    static std::atomic<bool> v{false};
    return v;
}

inline std::atomic<bool>& DoaCache()
{
    static std::atomic<bool> v{false};
    return v;
}

inline std::atomic<bool>& RealtimeChatCache()
{
    static std::atomic<bool> v{false};
    return v;
}

inline std::atomic<bool>& SettingsWarmed()
{
    static std::atomic<bool> v{false};
    return v;
}

/** Persist on a short internal-SRAM task — never call NVS from PSRAM-stack callers. */
inline void PersistBoolAsync(const char* key, bool value)
{
    struct PersistArg {
        char key[16];
        bool value;
    };
    auto* arg = new PersistArg{};
    std::memset(arg, 0, sizeof(*arg));
    std::strncpy(arg->key, key, sizeof(arg->key) - 1);
    arg->value = value;
    if (xTaskCreate(
            [](void* p) {
                std::unique_ptr<PersistArg> a(static_cast<PersistArg*>(p));
                Settings settings(kNs, true);
                settings.SetBool(a->key, a->value);
                vTaskDelete(nullptr);
            },
            "esp_vocat_nvs", 3072, arg, 2, nullptr) != pdPASS) {
        delete arg;
    }
}

}  // namespace esp_vocat_settings

/** Load NVS into RAM caches. Call once from an internal-stack task before any PSRAM-stack work. */
inline void EspVocatSettingsWarmup()
{
    if (esp_vocat_settings::SettingsWarmed().exchange(true)) {
        return;
    }
    Settings settings(esp_vocat_settings::kNs, false);
    esp_vocat_settings::GyroCache().store(settings.GetBool("gyro_enabled", false));
    const bool legacy_default = settings.GetBool("head_touch_pos", false);
    esp_vocat_settings::HeadTouchCache().store(settings.GetBool("head_touch", legacy_default));
    esp_vocat_settings::DoaCache().store(settings.GetBool("doa_enabled", false));
    esp_vocat_settings::RealtimeChatCache().store(settings.GetBool("realtime_chat", false));
}

inline bool EspVocatGyroEnabled()
{
    return esp_vocat_settings::GyroCache().load();
}

inline void EspVocatSetGyroEnabled(bool enabled)
{
    esp_vocat_settings::GyroCache().store(enabled);
    esp_vocat_settings::PersistBoolAsync("gyro_enabled", enabled);
}

/** 头顶触摸互动（含摸头话术）；NVS 键 head_touch（≤15 字符限制）。 */
inline bool EspVocatHeadTouchEnabled()
{
    return esp_vocat_settings::HeadTouchCache().load();
}

inline void EspVocatSetHeadTouchEnabled(bool enabled)
{
    esp_vocat_settings::HeadTouchCache().store(enabled);
    esp_vocat_settings::PersistBoolAsync("head_touch", enabled);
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
    return esp_vocat_settings::DoaCache().load();
}

inline void EspVocatSetDoaEnabled(bool enabled)
{
    esp_vocat_settings::DoaCache().store(enabled);
    esp_vocat_settings::PersistBoolAsync("doa_enabled", enabled);
}

/** 实时聊天（设备端 AEC）：首次开机默认关闭，用户设置后写入 NVS。 */
inline bool EspVocatRealtimeChatEnabled()
{
    return esp_vocat_settings::RealtimeChatCache().load();
}

inline void EspVocatSetRealtimeChatEnabled(bool enabled)
{
    esp_vocat_settings::RealtimeChatCache().store(enabled);
    esp_vocat_settings::PersistBoolAsync("realtime_chat", enabled);
}
