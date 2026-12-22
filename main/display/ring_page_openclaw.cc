#include "ring_pages.h"

#include <esp_log.h>

#include "application.h"
#include "display/vocat_ui_display.h"

void ShowOpenClawPage(vocat::VocatUiDisplay* display, Application& app)
{
    ESP_LOGI("RingPageOpenClaw", "open openclaw chat page");
    if (display == nullptr) {
        return;
    }

    app.Schedule([display]() {
        auto& instance = Application::GetInstance();
        display->ShowIntimacyPage(false);
        display->ShowMusicPage(false);
        display->ShowPicturePage(false);
        display->ShowClockPage(false);
        display->ShowSettingsPage(false);
        display->ShowHourglassPage(false);
        display->ShowOpenClawPage(true);
        if (display->IsRingMenuVisible()) {
            display->HideRingMenuImmediate();
        }
        instance.SetChatRouteMode("openclaw");
        instance.SendChatRouteUpdate();
    });
}
