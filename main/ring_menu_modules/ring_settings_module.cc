#include "ring_menu_module.h"
#include "display/ring_pages.h"

#include <esp_log.h>

namespace {
constexpr const char* TAG = "RingSettingsModule";
}

bool HandleRingSettingsModule(const RingMenuActionContext& ctx)
{
    ESP_LOGI(TAG, "settings module clicked: segment=%d (x=%d,y=%d)", ctx.segment + 1, ctx.touch_x, ctx.touch_y);
    // 先打开设置页(置 settings_page_visible_)，再收圆环，避免 OnRingMenuHidden 误开唤醒词。
    ShowSettingsPage(ctx.emote_display);
    return true;
}
