#include "ring_menu_module.h"
#include "display/ring_pages.h"

#include <esp_log.h>

#include "display/vocat_ui_display.h"

namespace {
constexpr const char* TAG = "RingOpenClawModule";
}

bool HandleRingOpenClawModule(const RingMenuActionContext& ctx)
{
    ESP_LOGI(TAG, "openclaw module clicked: segment=%d (x=%d,y=%d)", ctx.segment + 1, ctx.touch_x, ctx.touch_y);
    ShowOpenClawPage(ctx.emote_display, ctx.app);
    return true;
}
