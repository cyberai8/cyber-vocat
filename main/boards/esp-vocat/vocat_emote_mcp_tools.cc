#include "vocat_emote_mcp_tools.h"

#include <cstdio>
#include <string>
#include <ctime>

#include <esp_log.h>

#include "board.h"
#include "assets/lang_config.h"
#include "display/vocat_ui_display.h"
#include "mcp_server.h"

#define TAG "VocatEmoteMcp"

namespace {

vocat::VocatUiDisplay* GetEmoteDisplay()
{
    return vocat::GetVocatUiDisplay(Board::GetInstance().GetDisplay());
}

bool AlarmAtCapacity(vocat::VocatUiDisplay* display)
{
    return display != nullptr && display->AlarmCapacity() > 0 &&
           display->AlarmCount() >= display->AlarmCapacity();
}

int ResolveCountdownSeconds(const PropertyList& properties)
{
    const int duration_seconds = properties["duration_seconds"].value<int>();
    if (duration_seconds > 0) {
        return duration_seconds;
    }
    const int minutes = properties["minutes"].value<int>();
    const int seconds = properties["seconds"].value<int>();
    if (minutes > 0 || seconds > 0) {
        return minutes * 60 + seconds;
    }
    return 0;
}

uint8_t WeekdayMaskFromTm(const struct tm& timeinfo)
{
    const int weekday_mon0 = (timeinfo.tm_wday == 0) ? 6 : (timeinfo.tm_wday - 1);
    return static_cast<uint8_t>(1u << weekday_mon0);
}

bool ResolveAlarmAfter(const PropertyList& properties, int& total_seconds, int& hour, int& minute,
                       uint8_t& weekday_mask)
{
    total_seconds = properties["duration_seconds"].value<int>();
    if (total_seconds <= 0) {
        const int hours = properties["hours"].value<int>();
        const int minutes = properties["minutes"].value<int>();
        const int seconds = properties["seconds"].value<int>();
        total_seconds = hours * 3600 + minutes * 60 + seconds;
    }
    if (total_seconds <= 0) {
        return false;
    }

    time_t target = time(nullptr) + total_seconds;
    struct tm target_info {};
    localtime_r(&target, &target_info);
    if (target_info.tm_year < (2025 - 1900)) {
        return false;
    }
    if (target_info.tm_sec > 0) {
        target += 60 - target_info.tm_sec;
        localtime_r(&target, &target_info);
    }
    hour = target_info.tm_hour;
    minute = target_info.tm_min;
    weekday_mask = WeekdayMaskFromTm(target_info);
    return true;
}

std::string JsonEscape(const char* text)
{
    std::string out;
    if (text == nullptr) {
        return out;
    }
    for (const unsigned char c : std::string(text)) {
        switch (c) {
        case '\\':
            out += "\\\\";
            break;
        case '"':
            out += "\\\"";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            out.push_back(static_cast<char>(c));
            break;
        }
    }
    return out;
}

std::string JsonMessage(bool success, const char* message)
{
    std::string json = "{\"success\":";
    json += success ? "true" : "false";
    json += ",\"message\":\"";
    json += JsonEscape(message);
    json += "\"}";
    return json;
}

}  // namespace

void VocatEmoteMcpTools::Initialize()
{
    auto& mcp_server = McpServer::GetInstance();

    mcp_server.AddTool(
        "self.countdown.start",
        "Start a countdown and immediately switch to the full-screen countdown app.\n"
        "Use this when the user asks to set a countdown or timer. Do not use it when the user says alarm; use self.alarm.after or self.alarm.set instead.\n"
        "Args: `duration_seconds`, or `minutes` plus optional `seconds`.",
        PropertyList({
            Property("duration_seconds", kPropertyTypeInteger, 0, 0, 86399),
            Property("minutes", kPropertyTypeInteger, 0, 0, 1440),
            Property("seconds", kPropertyTypeInteger, 0, 0, 59),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            auto* display = GetEmoteDisplay();
            if (display == nullptr) {
                return JsonMessage(false, Lang::Strings::MCP_COUNTDOWN_UNSUPPORTED);
            }
            const int total = ResolveCountdownSeconds(properties);
            if (total <= 0) {
                return JsonMessage(false, Lang::Strings::MCP_COUNTDOWN_MISSING_DURATION);
            }
            if (!display->StartCountdownAndShow(total)) {
                return JsonMessage(false, Lang::Strings::MCP_COUNTDOWN_START_FAILED);
            }
            char buf[128];
            char message[80];
            std::snprintf(message, sizeof(message), Lang::Strings::MCP_COUNTDOWN_STARTED_FMT, total);
            std::snprintf(buf, sizeof(buf),
                          "{\"success\":true,\"message\":\"%s\",\"duration_seconds\":%d}",
                          JsonEscape(message).c_str(), total);
            ESP_LOGI(TAG, "countdown.start %d s", total);
            return std::string(buf);
        });

    mcp_server.AddTool(
        "self.countdown.open",
        "Open the countdown app without starting a countdown. Use this when the user wants to enter the countdown screen but did not specify a duration.",
        PropertyList(),
        [](const PropertyList& properties) -> ReturnValue {
            (void)properties;
            auto* display = GetEmoteDisplay();
            if (display == nullptr) {
                return JsonMessage(false, Lang::Strings::MCP_COUNTDOWN_UNSUPPORTED);
            }
            display->OpenCountdownApp();
            ESP_LOGI(TAG, "countdown.open");
            return JsonMessage(true, Lang::Strings::MCP_COUNTDOWN_OPENED);
        });

    mcp_server.AddTool(
        "self.countdown.stop",
        "Stop the current countdown and leave the countdown full-screen page.",
        PropertyList(),
        [](const PropertyList& properties) -> ReturnValue {
            (void)properties;
            auto* display = GetEmoteDisplay();
            if (display == nullptr) {
                return JsonMessage(false, Lang::Strings::MCP_COUNTDOWN_UNSUPPORTED);
            }
            if (!display->IsHourglassPageVisible()) {
                return JsonMessage(true, Lang::Strings::MCP_COUNTDOWN_NOT_RUNNING);
            }
            display->ShowHourglassPage(false);
            ESP_LOGI(TAG, "countdown.stop");
            return JsonMessage(true, Lang::Strings::MCP_COUNTDOWN_STOPPED);
        });

    mcp_server.AddTool(
        "self.alarm.after",
        "Add an alarm for a relative time in the background without switching UI. Use this when the user asks for an alarm after some duration, for example 'alarm in 10 minutes' or 'set an alarm one minute later'. Do not use countdown tools for alarm requests.\n"
        "Args: `duration_seconds`, or `hours`/`minutes` plus optional `seconds`.",
        PropertyList({
            Property("duration_seconds", kPropertyTypeInteger, 0, 0, 86399),
            Property("hours", kPropertyTypeInteger, 0, 0, 23),
            Property("minutes", kPropertyTypeInteger, 0, 0, 1440),
            Property("seconds", kPropertyTypeInteger, 0, 0, 59),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            auto* display = GetEmoteDisplay();
            if (display == nullptr) {
                return JsonMessage(false, Lang::Strings::MCP_ALARM_UNSUPPORTED);
            }
            if (AlarmAtCapacity(display)) {
                ESP_LOGW(TAG, "alarm.after rejected: capacity full (%u/%u)",
                         static_cast<unsigned>(display->AlarmCount()),
                         static_cast<unsigned>(display->AlarmCapacity()));
                return JsonMessage(false, "闹钟数量已达上限");
            }
            int total = 0;
            int hour = 0;
            int minute = 0;
            uint8_t weekday_mask = 0;
            if (!ResolveAlarmAfter(properties, total, hour, minute, weekday_mask)) {
                return JsonMessage(false, Lang::Strings::MCP_COUNTDOWN_MISSING_DURATION);
            }
            if (!display->AddAlarm(static_cast<uint8_t>(hour), static_cast<uint8_t>(minute),
                                   weekday_mask)) {
                return JsonMessage(false, Lang::Strings::MCP_ALARM_ADD_FAILED);
            }
            char buf[192];
            std::snprintf(buf, sizeof(buf),
                          "{\"success\":true,\"message\":\"%s\","
                          "\"duration_seconds\":%d,\"hour\":%d,\"minute\":%d,\"weekday_mask\":%u}",
                          JsonEscape(Lang::Strings::MCP_ALARM_ADDED).c_str(), total, hour, minute,
                          static_cast<unsigned>(weekday_mask));
            ESP_LOGI(TAG, "alarm.after %d s -> %02d:%02d mask=%u", total, hour, minute,
                     static_cast<unsigned>(weekday_mask));
            return std::string(buf);
        });

    mcp_server.AddTool(
        "self.alarm.set",
        "Add an alarm without switching UI. The alarm is saved to NVS and survives reboot.\n"
        "Args: `hour` 0-23, `minute` 0-59, optional `weekday_mask` where bit0 is Monday and bit6 is Sunday. 127 means every day.",
        PropertyList({
            Property("hour", kPropertyTypeInteger, 0, 23),
            Property("minute", kPropertyTypeInteger, 0, 59),
            Property("weekday_mask", kPropertyTypeInteger, 0, 0, 127),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            auto* display = GetEmoteDisplay();
            if (display == nullptr) {
                return JsonMessage(false, Lang::Strings::MCP_ALARM_UNSUPPORTED);
            }
            const int hour = properties["hour"].value<int>();
            const int minute = properties["minute"].value<int>();
            const int mask = properties["weekday_mask"].value<int>();
            if (AlarmAtCapacity(display)) {
                ESP_LOGW(TAG, "alarm.set rejected: capacity full (%u/%u)",
                         static_cast<unsigned>(display->AlarmCount()),
                         static_cast<unsigned>(display->AlarmCapacity()));
                return JsonMessage(false, "闹钟数量已达上限");
            }
            if (!display->AddAlarm(static_cast<uint8_t>(hour), static_cast<uint8_t>(minute),
                                          static_cast<uint8_t>(mask))) {
                return JsonMessage(false, Lang::Strings::MCP_ALARM_ADD_FAILED);
            }
            char buf[160];
            std::snprintf(buf, sizeof(buf),
                          "{\"success\":true,\"message\":\"%s\","
                          "\"hour\":%d,\"minute\":%d,\"weekday_mask\":%d}",
                          JsonEscape(Lang::Strings::MCP_ALARM_ADDED).c_str(), hour, minute, mask);
            ESP_LOGI(TAG, "alarm.set %02d:%02d mask=%d", hour, minute, mask);
            return std::string(buf);
        });

    mcp_server.AddTool(
        "self.alarm.open",
        "Open the alarm app list without creating a new alarm.",
        PropertyList(),
        [](const PropertyList& properties) -> ReturnValue {
            (void)properties;
            auto* display = GetEmoteDisplay();
            if (display == nullptr) {
                return JsonMessage(false, Lang::Strings::MCP_ALARM_UNSUPPORTED);
            }
            display->OpenAlarmApp();
            ESP_LOGI(TAG, "alarm.open");
            return JsonMessage(true, Lang::Strings::MCP_ALARM_OPENED);
        });
}
