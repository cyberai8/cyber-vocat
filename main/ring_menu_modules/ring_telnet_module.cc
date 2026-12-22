#include "ring_menu_module.h"
#include "display/ring_pages.h"

#include <esp_log.h>

#include "display/vocat_ui_display.h"

namespace {
constexpr const char* TAG = "RingTelnetModule";
}

bool HandleRingTelnetModule(const RingMenuActionContext& ctx)
{
    ESP_LOGI(TAG, "telnet module clicked: segment=%d (x=%d,y=%d)", ctx.segment + 1, ctx.touch_x, ctx.touch_y);
    ShowTelnetPage(ctx.emote_display);
    return true;
}
