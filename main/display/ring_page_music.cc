#include "ring_pages.h"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "application.h"
#include "display/vocat_ui_display.h"

void ShowMusicModulePage(vocat::VocatUiDisplay* display)
{
    ESP_LOGI("RingPageMusic", "open music module page from task=%s", pcTaskGetName(nullptr));
    Application::GetInstance().Schedule([display]() {
        ESP_LOGI("RingPageMusic", "show music module page on task=%s", pcTaskGetName(nullptr));
        if (display != nullptr) {
            display->ShowMusicPage(true);
        }
        Application::GetInstance().SetChatRouteMode("none");
        Application::GetInstance().SendChatRouteUpdate();
    });
}
