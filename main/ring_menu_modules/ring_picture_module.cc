#include "ring_menu_module.h"
#include "display/ring_pages.h"

#include <esp_log.h>

// Need full definition for calling methods on EmoteDisplay
#include "display/vocat_ui_display.h"

namespace {
constexpr const char* TAG = "RingPictureModule";
}

bool HandleRingPictureModule(const RingMenuActionContext& ctx)
{
    ESP_LOGI(TAG, "picture module clicked: segment=%d (x=%d,y=%d)", ctx.segment + 1, ctx.touch_x, ctx.touch_y);
    if (ctx.emote_display != nullptr && ctx.emote_display->IsIntimacyPageVisible()) {
        ctx.emote_display->ShowIntimacyPage(false);
    }
    ShowPicturePage(ctx.emote_display);
    return true;
}
