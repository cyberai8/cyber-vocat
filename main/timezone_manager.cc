#include "timezone_manager.h"
#include "settings.h"

#include <cstdlib>
#include <cstdio>
#include <ctime>
#include <cstring>
#include <string>

#include <esp_err.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/task.h>
#include <nvs_flash.h>

#define TAG "Timezone"

namespace {
constexpr const char* kSettingsNamespace = "time";
constexpr const char* kTimezoneKey = "timezone";
constexpr const char* kTimezoneOffsetKey = "timezone_offset";
constexpr const char* kPosixTimezoneKey = "posix_tz";
constexpr const char* kDefaultTimezoneName = "Asia/Shanghai";
constexpr const char* kDefaultPosixTimezone = "CST-8";
constexpr size_t kTimezoneNameMaxLen = 64;
constexpr size_t kPosixTimezoneMaxLen = 96;

struct TimezonePersistJob {
    char timezone[kTimezoneNameMaxLen + 1];
    char posix_timezone[kPosixTimezoneMaxLen + 1];
    bool has_offset;
    int offset_minutes;
};

bool IsSafeTimezoneName(const char* timezone)
{
    if (timezone == nullptr || timezone[0] == '\0') {
        return false;
    }

    size_t len = 0;
    for (const char* p = timezone; *p != '\0'; ++p) {
        const char ch = *p;
        const bool allowed =
            (ch >= 'A' && ch <= 'Z') ||
            (ch >= 'a' && ch <= 'z') ||
            (ch >= '0' && ch <= '9') ||
            ch == '/' || ch == '_' || ch == '-' || ch == '+';
        if (!allowed) {
            return false;
        }
        ++len;
        if (len > 64) {
            return false;
        }
    }
    return true;
}

std::string OffsetToPosixTimezone(int offset_minutes)
{
    const int offset_hours = offset_minutes / 60;
    const int offset_mins = std::abs(offset_minutes % 60);
    char buffer[24];

    // POSIX TZ offsets use the opposite sign: UTC+8 is expressed as UTC-8.
    if (offset_mins == 0) {
        snprintf(buffer, sizeof(buffer), "UTC%+d", -offset_hours);
    } else {
        snprintf(buffer, sizeof(buffer), "UTC%+d:%02d", -offset_hours, offset_mins);
    }
    return buffer;
}

std::string IanaToPosixTimezone(const std::string& timezone, bool has_offset, int offset_minutes)
{
    struct TimezoneMap {
        const char* iana;
        const char* posix;
    };
    static const TimezoneMap kKnownTimezones[] = {
        {"UTC", "UTC0"},
        {"Etc/UTC", "UTC0"},
        {"Asia/Shanghai", "CST-8"},
        {"Asia/Hong_Kong", "HKT-8"},
        {"Asia/Taipei", "CST-8"},
        {"Asia/Seoul", "KST-9"},
        {"Asia/Tokyo", "JST-9"},
        {"Europe/London", "GMT0BST,M3.5.0/1,M10.5.0"},
        {"Europe/Berlin", "CET-1CEST,M3.5.0,M10.5.0/3"},
        {"Europe/Paris", "CET-1CEST,M3.5.0,M10.5.0/3"},
        {"Europe/Rome", "CET-1CEST,M3.5.0,M10.5.0/3"},
        {"Europe/Madrid", "CET-1CEST,M3.5.0,M10.5.0/3"},
        {"America/New_York", "EST5EDT,M3.2.0,M11.1.0"},
        {"America/Chicago", "CST6CDT,M3.2.0,M11.1.0"},
        {"America/Denver", "MST7MDT,M3.2.0,M11.1.0"},
        {"America/Los_Angeles", "PST8PDT,M3.2.0,M11.1.0"},
    };

    for (const auto& item : kKnownTimezones) {
        if (timezone == item.iana) {
            return item.posix;
        }
    }
    if (has_offset) {
        return OffsetToPosixTimezone(offset_minutes);
    }
    return kDefaultPosixTimezone;
}

void ApplyPosixTimezone(const std::string& posix_timezone, const std::string& timezone_name)
{
    if (posix_timezone.empty()) {
        return;
    }
    setenv("TZ", posix_timezone.c_str(), 1);
    tzset();
    ESP_LOGI(TAG, "Applied timezone: name=%s, posix=%s",
             timezone_name.empty() ? "(offset-only)" : timezone_name.c_str(),
             posix_timezone.c_str());
}

void CopyCString(char* dest, size_t dest_size, const std::string& src)
{
    if (dest == nullptr || dest_size == 0) {
        return;
    }
    const size_t copy_len = std::min(src.size(), dest_size - 1);
    memcpy(dest, src.data(), copy_len);
    dest[copy_len] = '\0';
}

bool NvsStringEquals(nvs_handle_t handle, const char* key, const char* expected)
{
    char current[kPosixTimezoneMaxLen + 1] = {};
    size_t length = sizeof(current);
    const esp_err_t err = nvs_get_str(handle, key, current, &length);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return expected == nullptr || expected[0] == '\0';
    }
    if (err != ESP_OK) {
        return false;
    }
    return strcmp(current, expected) == 0;
}

void PersistTimezoneNow(const TimezonePersistJob* job)
{
    if (job == nullptr) {
        return;
    }

    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kSettingsNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open %s failed while saving timezone: %s",
                 kSettingsNamespace, esp_err_to_name(err));
        return;
    }

    bool changed = false;
    if (!NvsStringEquals(handle, kTimezoneKey, job->timezone)) {
        err = nvs_set_str(handle, kTimezoneKey, job->timezone);
        if (err == ESP_OK) {
            changed = true;
        } else {
            ESP_LOGW(TAG, "nvs_set_str %s failed: %s", kTimezoneKey, esp_err_to_name(err));
        }
    }
    if (!NvsStringEquals(handle, kPosixTimezoneKey, job->posix_timezone)) {
        err = nvs_set_str(handle, kPosixTimezoneKey, job->posix_timezone);
        if (err == ESP_OK) {
            changed = true;
        } else {
            ESP_LOGW(TAG, "nvs_set_str %s failed: %s", kPosixTimezoneKey, esp_err_to_name(err));
        }
    }
    if (job->has_offset) {
        int32_t current_offset = 0;
        err = nvs_get_i32(handle, kTimezoneOffsetKey, &current_offset);
        if (err != ESP_OK || current_offset != job->offset_minutes) {
            err = nvs_set_i32(handle, kTimezoneOffsetKey, job->offset_minutes);
            if (err == ESP_OK) {
                changed = true;
            } else {
                ESP_LOGW(TAG, "nvs_set_i32 %s failed: %s", kTimezoneOffsetKey, esp_err_to_name(err));
            }
        }
    }

    if (changed) {
        err = nvs_commit(handle);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "nvs_commit timezone failed: %s", esp_err_to_name(err));
        }
    }
    nvs_close(handle);

    ESP_LOGI(TAG, "%s timezone from server: name=%s, offset=%s%d, posix=%s",
             changed ? "Updated" : "Kept",
             job->timezone[0] == '\0' ? "(none)" : job->timezone,
             job->has_offset && job->offset_minutes >= 0 ? "+" : "",
             job->has_offset ? job->offset_minutes : 0,
             job->posix_timezone);
}

void PersistTimezoneTask(void* arg)
{
    auto* job = static_cast<TimezonePersistJob*>(arg);
    PersistTimezoneNow(job);
    heap_caps_free(job);
    vTaskDelete(nullptr);
}

void ScheduleTimezonePersist(const std::string& timezone_name,
                             const std::string& posix_timezone,
                             bool has_offset,
                             int offset_minutes)
{
    auto* job = static_cast<TimezonePersistJob*>(
        heap_caps_calloc(1, sizeof(TimezonePersistJob), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (job == nullptr) {
        ESP_LOGW(TAG, "Failed to allocate timezone persist job");
        return;
    }

    CopyCString(job->timezone, sizeof(job->timezone), timezone_name);
    CopyCString(job->posix_timezone, sizeof(job->posix_timezone), posix_timezone);
    job->has_offset = has_offset;
    job->offset_minutes = offset_minutes;

    const BaseType_t ok = xTaskCreateWithCaps(PersistTimezoneTask, "tz_save", 4096, job, 3, nullptr,
                                              MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        ESP_LOGW(TAG, "Failed to create timezone persist task");
        heap_caps_free(job);
    }
}
}  // namespace

namespace TimezoneManager {

void ApplySavedTimezone()
{
    Settings settings(kSettingsNamespace, false);
    std::string timezone = settings.GetString(kTimezoneKey);
    std::string posix_timezone = settings.GetString(kPosixTimezoneKey);
    const int offset_minutes = settings.GetInt(kTimezoneOffsetKey, 0);

    if (posix_timezone.empty()) {
        if (timezone.empty()) {
            timezone = kDefaultTimezoneName;
        }
        posix_timezone = IanaToPosixTimezone(timezone, !timezone.empty(), offset_minutes);
    }
    ApplyPosixTimezone(posix_timezone, timezone);
}

void UpdateFromServer(const char* timezone, bool has_offset, int offset_minutes)
{
    const bool has_timezone = IsSafeTimezoneName(timezone);
    const std::string timezone_name = has_timezone ? timezone : "";
    const std::string posix_timezone = IanaToPosixTimezone(timezone_name, has_offset, offset_minutes);

    ApplyPosixTimezone(posix_timezone, timezone_name);
    ScheduleTimezonePersist(timezone_name, posix_timezone, has_offset, offset_minutes);
}

}  // namespace TimezoneManager
