#include "ring_menu_module.h"
#include "display/ring_pages.h"

#include <esp_log.h>

namespace {
constexpr const char* TAG = "RingHomeModule";
}

bool HandleRingHomeModule(const RingMenuActionContext& ctx)
{
    ESP_LOGI(TAG, "home module clicked: segment=%d (x=%d,y=%d)", ctx.segment + 1, ctx.touch_x, ctx.touch_y);
    ShowHomePage(ctx.emote_display);
    return true;
}
