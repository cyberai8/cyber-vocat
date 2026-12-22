#include "ring_menu_module.h"
#include "display/ring_pages.h"

#include <esp_log.h>

// Need full definition for calling methods on EmoteDisplay
#include "display/vocat_ui_display.h"

namespace {
constexpr const char* TAG = "RingHourglassModule";
}

bool HandleRingHourglassModule(const RingMenuActionContext& ctx)
{
    ESP_LOGI(TAG, "hourglass module clicked: segment=%d (x=%d,y=%d)", ctx.segment + 1, ctx.touch_x, ctx.touch_y);
    if (ctx.emote_display == nullptr) {
        return true;
    }
    ctx.emote_display->ShowIntimacyPage(false);
    // 已在倒计时页且仅为圆环暂隐 UI:只收起圆环,由 OnRingMenuHidden 恢复,避免 false→true 叠层。
    if (ctx.emote_display->IsHourglassPageVisible() &&
        ctx.emote_display->IsHourglassSuspendedForRingMenu()) {
        if (ctx.emote_display->IsRingMenuVisible()) {
            ctx.emote_display->HideRingMenuImmediate();
        }
        return true;
    }
    if (ctx.emote_display->IsHourglassPageVisible()) {
        ctx.emote_display->ShowHourglassPage(false);
    }
    ShowHourglassPage(ctx.emote_display);
    return true;
}
