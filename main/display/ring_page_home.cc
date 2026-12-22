#include "ring_pages.h"

#include <esp_log.h>

#include "application.h"
#include "dictation_forward.h"
#include "display/vocat_ui_display.h"

#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
#include "boards/esp-vocat/esp_vocat_settings.h"
#endif

void ShowHomePage(vocat::VocatUiDisplay* display)
{
    ESP_LOGI("RingPageHome", "open home page (xiaozhi chat)");
    Application::GetInstance().Schedule([display]() {
        auto& app = Application::GetInstance();

        app.EndDictationHold(false);
        DictationForwardSetEnabled(false);

        if (display != nullptr) {
            display->EnterHomeChatFromRing();
        }

        app.SetChatRouteMode("xiaozhi");
        app.SendChatRouteUpdate();
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
        if (EspVocatRealtimeChatEnabled()) {
            app.ToggleChatState();
            return;
        }
#endif
        app.SwitchToIdle();
        app.ArmHomeChatIdle();
    });
}
