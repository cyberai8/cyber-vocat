#include "ring_menu_dispatcher.h"

#include "application.h"
#include "dictation_forward.h"
#include "display/vocat_ui_display.h"

bool HandleRingClockModule(const RingMenuActionContext& ctx);
bool HandleRingHomeModule(const RingMenuActionContext& ctx);
bool HandleRingHourglassModule(const RingMenuActionContext& ctx);
bool HandleRingMusicModule(const RingMenuActionContext& ctx);
bool HandleRingPictureModule(const RingMenuActionContext& ctx);
bool HandleRingSettingsModule(const RingMenuActionContext& ctx);
bool HandleRingVideoModule(const RingMenuActionContext& ctx);
bool HandleRingOpenClawModule(const RingMenuActionContext& ctx);
bool HandleRingTelnetModule(const RingMenuActionContext& ctx);

bool DispatchRingMenuSegmentAction(int segment, const RingMenuActionContext& ctx)
{
    if (segment != 8) {
        Application::GetInstance().EndDictationHold();
        DictationForwardSetEnabled(false);
        if (ctx.emote_display != nullptr && ctx.emote_display->IsTelnetDictationPageVisible()) {
            ctx.emote_display->ShowTelnetDictationPage(false);
        }
    }
    if (ctx.emote_display != nullptr && segment != 2) {
        ctx.emote_display->LeaveHourglassForOtherRingModule();
    }
    switch (segment) {
        case 0: return HandleRingClockModule(ctx);
        case 1: return HandleRingPictureModule(ctx);
        case 2: return HandleRingHourglassModule(ctx);
        case 3: return HandleRingMusicModule(ctx);
        case 4: return HandleRingOpenClawModule(ctx);
        case 5: return HandleRingSettingsModule(ctx);
        case 6: return HandleRingVideoModule(ctx);
        case 7: return HandleRingHomeModule(ctx);
        case 8: return HandleRingTelnetModule(ctx);
        default: return false;
    }
}
