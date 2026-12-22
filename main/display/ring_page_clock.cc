#include "ring_pages.h"

#include <esp_log.h>

#include "application.h"
#include "display/vocat_ui_display.h"

void ShowClockPage(vocat::VocatUiDisplay* display)
{
    ESP_LOGI("RingPageClock", "open clock page");
    Application::GetInstance().Schedule([display]() {
        if (display != nullptr) {
            display->ShowClockPage(true);
        }
        Application::GetInstance().SetChatRouteMode("none");
        Application::GetInstance().SendChatRouteUpdate();
    });
}
