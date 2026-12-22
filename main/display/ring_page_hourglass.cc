#include "ring_pages.h"

#include <esp_log.h>

#include "application.h"
#include "display/vocat_ui_display.h"

void ShowHourglassPage(vocat::VocatUiDisplay* display)
{
    ESP_LOGI("RingPageHourglass", "open hourglass page");
    Application::GetInstance().Schedule([display]() {
        if (display != nullptr) {
            display->ShowHourglassPage(true);
        }
        Application::GetInstance().SetChatRouteMode("none");
        Application::GetInstance().SendChatRouteUpdate();
    });
}
