#include "ring_pages.h"

#include <esp_log.h>

#include "application.h"
#include "display/vocat_ui_display.h"

void ShowPicturePage(vocat::VocatUiDisplay* display)
{
    ESP_LOGI("RingPagePicture", "open picture page");
    Application::GetInstance().Schedule([display]() {
        if (display != nullptr) {
            display->ShowPicturePage(true);
        }
        Application::GetInstance().SetChatRouteMode("none");
        Application::GetInstance().SendChatRouteUpdate();
    });
}
