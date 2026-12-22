#include "ring_pages.h"

#include <esp_log.h>

#include "application.h"
#include "display/vocat_ui_display.h"

void ShowSettingsPage(vocat::VocatUiDisplay* display)
{
    ESP_LOGI("RingPageSettings", "open settings page");
    Application::GetInstance().Schedule([display]() {
        if (display != nullptr) {
            display->ShowSettingsPage(true);
        }
        Application::GetInstance().SetChatRouteMode("none");
        Application::GetInstance().SendChatRouteUpdate();
    });
}
