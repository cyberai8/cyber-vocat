#include "assets/lang_config.h"

#include "application.h"
#include "audio_codec.h"
#include "board.h"
#include "display/vocat_ui_display.h"
#include "settings.h"

#include <cstring>
#include <string>

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#define TAG "Locale"

namespace Lang {

namespace {

constexpr const char* kLocaleNvsKey = "locale";
constexpr int kLanguageRestartHintDelayMs = 80;
constexpr int kLanguageRestartHintHoldMs = 2000;

bool IsSupportedLocale(const char* code)
{
    if (code == nullptr) {
        return false;
    }
    for (int i = 0; i < LOCALE_COUNT; ++i) {
        if (std::strcmp(code, CodeFromLocaleIndex(static_cast<LocaleIndex>(i))) == 0) {
            return true;
        }
    }
    return false;
}

const char* NextLocaleCode(const char* current)
{
    if (current == nullptr || std::strcmp(current, "zh-CN") == 0) {
        return "en-US";
    }
    if (std::strcmp(current, "en-US") == 0) {
        return "ru-RU";
    }
    return "zh-CN";
}

void MuteAudioForRestart()
{
    Application::GetInstance().GetAudioService().ResetDecoder();
    if (auto* codec = Board::GetInstance().GetAudioCodec(); codec != nullptr) {
        codec->EnableOutput(false);
    }
}

void ShowLanguageRestartHint()
{
    auto& board = Board::GetInstance();
    if (auto* ui = vocat::GetVocatUiDisplay(board.GetDisplay())) {
        ui->ShowNetworkRestartHint(Lang::Strings::SETTINGS_LANG_RESTART, kLanguageRestartHintHoldMs);
    } else if (auto* display = board.GetDisplay()) {
        display->ShowNotification(Lang::Strings::SETTINGS_LANG_RESTART, kLanguageRestartHintHoldMs);
        vTaskDelay(pdMS_TO_TICKS(kLanguageRestartHintHoldMs));
    }
}

void ScheduleLanguageRestart()
{
    const BaseType_t ok = xTaskCreate(
        [](void* /*arg*/) {
            vTaskDelay(pdMS_TO_TICKS(kLanguageRestartHintDelayMs));
            ShowLanguageRestartHint();
            MuteAudioForRestart();
            Application::GetInstance().Reboot();
        },
        "lang_restart", 6144, nullptr, 5, nullptr);

    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to create lang_restart task, reboot immediately");
        MuteAudioForRestart();
        Application::GetInstance().Reboot();
    }
}

}  // namespace

void InitFromStorage()
{
    Settings settings("ui", false);
    std::string stored = settings.GetString(kLocaleNvsKey, "");
    if (stored.empty() || !IsSupportedLocale(stored.c_str())) {
        ApplyLocale(DEFAULT_CODE);
        ESP_LOGI(TAG, "Using default locale: %s", GetCode());
        return;
    }
    ApplyLocale(stored.c_str());
    ESP_LOGI(TAG, "Loaded locale from NVS: %s", GetCode());
}

bool SetLocaleAndRestart(const char* code)
{
    if (!IsSupportedLocale(code)) {
        return false;
    }

    Settings settings("ui", true);
    settings.SetString(kLocaleNvsKey, code);
    ESP_LOGI(TAG, "Locale saved, restarting: %s", code);
    ScheduleLanguageRestart();
    return true;
}

bool CycleLocaleAndRestart()
{
    return SetLocaleAndRestart(NextLocaleCode(GetCode()));
}

}  // namespace Lang
