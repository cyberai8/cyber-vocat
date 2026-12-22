#include "brookesia_page_common.h"
#include "brookesia_font.h"

#include "brookesia_display.h"

#include "application.h"
#include "assets/lang_config.h"

#include <cstring>

namespace vocat::brookesia_ui {

namespace {

/** Page titles: BigFont (30px) for zh/en; Russian uses TextFont (20px) so
 *  Cyrillic does not mix with ASCII fallback sizes inside BigFont. */
const lv_font_t* PageTitleFont()
{
    const char* code = Lang::GetCode();
    if (code != nullptr && std::strcmp(code, "ru-RU") == 0) {
        return TextFont();
    }
    return BigFont();
}

}  // namespace

const lv_color_t kColBg = lv_color_hex(0x000000);
const lv_color_t kColTextPri = lv_color_hex(0xFFFFFF);
const lv_color_t kColTextDim = lv_color_hex(0x8896A8);
const lv_color_t kColAccent = lv_color_hex(0x3DC9F0);
const lv_color_t kColDanger = lv_color_hex(0xF87171);
const lv_color_t kColBtnNeut = lv_color_hex(0x2A2F3A);
const lv_color_t kColBackBg = lv_color_hex(0x12161E);
const lv_color_t kColPanel = lv_color_hex(0x07172A);

bool HitRect(int x, int y, int cx, int cy, int w, int h)
{
    return x >= cx - w / 2 && x <= cx + w / 2 && y >= cy - h / 2 && y <= cy + h / 2;
}

bool HitLvObj(const lv_obj_t* obj, int x, int y)
{
    if (obj == nullptr || lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) {
        return false;
    }
    lv_area_t area{};
    lv_obj_get_coords(obj, &area);
    return x >= area.x1 && x <= area.x2 && y >= area.y1 && y <= area.y2;
}

bool TriggerLvObjClick(lv_obj_t* obj, int x, int y)
{
    if (!HitLvObj(obj, x, y)) {
        return false;
    }
    lv_obj_send_event(obj, LV_EVENT_CLICKED, nullptr);
    return true;
}

lv_obj_t* CreatePageRoot(lv_obj_t* parent, int w, int h, lv_color_t bg)
{
    lv_obj_t* page = lv_obj_create(parent);
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, w, h);
    lv_obj_set_style_bg_color(page, bg, 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_add_flag(page, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(page, LV_OBJ_FLAG_SCROLLABLE);
    return page;
}

lv_obj_t* CreateTitleLabel(lv_obj_t* parent, const char* text, int y)
{
    lv_obj_t* label = lv_label_create(parent);
    lv_obj_set_width(label, 300);
    lv_label_set_long_mode(label, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_color(label, kColTextPri, 0);
    lv_obj_set_style_text_font(label, PageTitleFont(), 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(label, text);
    lv_obj_align(label, LV_ALIGN_TOP_MID, 0, y);
    return label;
}

lv_obj_t* CreateBackButton(lv_obj_t* parent, const char* text, int y)
{
    lv_obj_t* btn = lv_button_create(parent);
    lv_obj_set_size(btn, 200, 36);
    lv_obj_set_style_bg_color(btn, kColBackBg, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 18, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_align(btn, LV_ALIGN_TOP_MID, 0, y);

    /* Driven by TriggerLvObjClick / gesture routing — avoid native LVGL double-CLICKED. */
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t* label = lv_label_create(btn);
    lv_obj_set_width(label, lv_pct(100));
    lv_label_set_long_mode(label, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(label, kColAccent, 0);
    lv_obj_set_style_text_font(label, TextFont(), 0);
    lv_label_set_text(label, text);
    lv_obj_center(label);
    return btn;
}

lv_obj_t* CreateActionButton(lv_obj_t* parent, const char* text, int w, int h, int center_x, int center_y,
                             lv_color_t bg, lv_color_t fg)
{
    lv_obj_t* btn = lv_button_create(parent);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, bg, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, h / 2, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_align(btn, LV_ALIGN_CENTER, center_x, center_y);

    lv_obj_clear_flag(btn, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t* label = lv_label_create(btn);
    lv_obj_set_style_text_color(label, fg, 0);
    lv_obj_set_style_text_font(label, TextFont(), 0);
    lv_label_set_text(label, text);
    lv_obj_center(label);
    return btn;
}

void StyleBodyLabel(lv_obj_t* label, int w, lv_color_t color)
{
    lv_obj_set_width(label, w);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(label, color, 0);
    lv_obj_set_style_text_font(label, TextFont(), 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
}

void ScheduleReturnToMainMenu(BrookesiaDisplay* display)
{
    if (display == nullptr) {
        return;
    }
    Application::GetInstance().Schedule([display]() { display->ReturnToMainMenu(); });
}

}  // namespace vocat::brookesia_ui
