#include "ring_menu_module.h"
#include "display/ring_pages.h"

#include <esp_log.h>

// Need full definition for calling methods on EmoteDisplay
#include "display/vocat_ui_display.h"

namespace {
constexpr const char* TAG = "RingVideoModule";
}

bool HandleRingVideoModule(const RingMenuActionContext& ctx)
{
    ESP_LOGI(TAG, "video module clicked: segment=%d (x=%d,y=%d)", ctx.segment + 1, ctx.touch_x, ctx.touch_y);
    // Do not HideRingMenuImmediate() here — that runs OnRingMenuHidden while intimacy is still
    // invisible and re-enables wake word AFE before ShowIntimacyPage. ShowIntimacyPage hides
    // the ring after setting intimacy_page_visible_=true so OnRingMenuHidden keeps AFE off.
    ShowVideoPage(ctx.emote_display);
    return true;
}
