#include "ring_pages.h"

#include <esp_log.h>

#include "application.h"
#include "assets/lang_config.h"
#include "dictation_forward.h"
#include "display/vocat_ui_display.h"
#include "sdkconfig.h"

void ShowTelnetPage(vocat::VocatUiDisplay* display)
{
    ESP_LOGI("RingPageTelnet", "open telnet page");
    if (display == nullptr) {
        return;
    }

    Application::GetInstance().Schedule([display]() {
        auto& app = Application::GetInstance();

        app.SwitchToIdle();

#if defined(CONFIG_DICTATION_RELAY_VIA_CLOUD) && CONFIG_DICTATION_RELAY_VIA_CLOUD
        // 听写经云转发：不再把 Kconfig 默认 PC 写入 NVS。
#else
#if defined(CONFIG_DICTATION_FORWARD_DEFAULT_HOST)
        if (CONFIG_DICTATION_FORWARD_DEFAULT_HOST[0] != '\0') {
            DictationForwardSetPcTarget(CONFIG_DICTATION_FORWARD_DEFAULT_HOST,
                                        static_cast<int>(CONFIG_DICTATION_FORWARD_DEFAULT_PORT));
        }
#endif
#endif

        DictationForwardSetEnabled(true);

        display->ShowIntimacyPage(false);
        display->ShowMusicPage(false);
        display->ShowPicturePage(false);
        display->ShowClockPage(false);
        display->ShowSettingsPage(false);
        display->ShowHourglassPage(false);
        display->ShowTelnetDictationPage(true);
        if (display->IsRingMenuVisible()) {
            display->HideRingMenuImmediate();
        }

        app.SetChatRouteMode("dictation");
        app.SendChatRouteUpdate();

#if defined(CONFIG_DICTATION_RELAY_VIA_CLOUD) && CONFIG_DICTATION_RELAY_VIA_CLOUD
        app.SendDictationConnectorPcMode("inject");
        // 文案与 esp-vocat-ui 对齐；Lang::Strings 尚未生成 TELNET_CLICK_* 键
        display->ShowNotification("先点 Mac 输入框，再点开始传输", 3500);
#else
        if (!DictationForwardHasPcTarget()) {
            display->ShowNotification("转发已开但未配电脑IP", 3200);
        } else {
            display->ShowNotification("点击按钮开始传输", 2500);
        }
#endif
    });
}
