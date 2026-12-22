#include "ring_pages.h"

#include <esp_log.h>

#include "application.h"
#include "display/vocat_ui_display.h"

void ShowVideoPage(vocat::VocatUiDisplay* display)
{
    ESP_LOGI("RingPageVideo", "open video page");
    Application::GetInstance().Schedule([display]() {
        if (display != nullptr) {
            display->ShowIntimacyPage(true);
        }
        Application::GetInstance().SetChatRouteMode("none");
        Application::GetInstance().SendChatRouteUpdate();
    });
}
