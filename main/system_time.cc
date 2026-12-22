#include "system_time.h"
#include "timezone_manager.h"

#include <ctime>
#include <sys/time.h>

#include <esp_log.h>
#include <esp_sntp.h>

namespace {
constexpr const char* TAG = "SystemTime";
bool s_sntp_started = false;

void OnTimeSyncNotification(struct timeval* tv)
{
    if (tv == nullptr) {
        return;
    }
    struct tm lt {};
    localtime_r(&tv->tv_sec, &lt);
    ESP_LOGI(TAG, "Network time synced, unix=%lld local=%04d-%02d-%02d %02d:%02d:%02d",
             static_cast<long long>(tv->tv_sec),
             lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
             lt.tm_hour, lt.tm_min, lt.tm_sec);
}
}  // namespace

bool SystemTime::IsSynced()
{
    const time_t now = time(nullptr);
    struct tm lt {};
    localtime_r(&now, &lt);
    return lt.tm_year >= (2025 - 1900);
}

void SystemTime::InitTimezone()
{
    static bool timezone_ready = false;
    if (timezone_ready) {
        return;
    }
    TimezoneManager::ApplySavedTimezone();
    timezone_ready = true;
}

void SystemTime::StartSync()
{
    InitTimezone();
    if (s_sntp_started) {
        return;
    }

    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "ntp.aliyun.com");
    esp_sntp_set_time_sync_notification_cb(OnTimeSyncNotification);
    esp_sntp_init();
    s_sntp_started = true;
    ESP_LOGI(TAG, "SNTP started (ntp.aliyun.com)");
}
