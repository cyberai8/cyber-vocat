#pragma once

#include "brookesia_font.h"

#include <lvgl.h>

LV_FONT_DECLARE(font_puhui_basic_20_4);
LV_FONT_DECLARE(font_puhui_basic_30_4);

namespace vocat {

class BrookesiaDisplay;

namespace brookesia_ui {

extern const lv_color_t kColBg;
extern const lv_color_t kColTextPri;
extern const lv_color_t kColTextDim;
extern const lv_color_t kColAccent;
extern const lv_color_t kColDanger;
extern const lv_color_t kColBtnNeut;
extern const lv_color_t kColBackBg;
extern const lv_color_t kColPanel;

bool HitRect(int x, int y, int cx, int cy, int w, int h);

/** True when (x,y) lies inside the LVGL object's current bounds (respects layout). */
bool HitLvObj(const lv_obj_t* obj, int x, int y);

/** If (x,y) hits the object, dispatch LV_EVENT_CLICKED to it. */
bool TriggerLvObjClick(lv_obj_t* obj, int x, int y);

lv_obj_t* CreatePageRoot(lv_obj_t* parent, int w, int h, lv_color_t bg = kColBg);
lv_obj_t* CreateTitleLabel(lv_obj_t* parent, const char* text, int y = 20);
lv_obj_t* CreateBackButton(lv_obj_t* parent, const char* text, int y = 62);
lv_obj_t* CreateActionButton(lv_obj_t* parent, const char* text, int w, int h, int center_x, int center_y,
                             lv_color_t bg, lv_color_t fg);
void StyleBodyLabel(lv_obj_t* label, int w, lv_color_t color = kColTextPri);

void ScheduleReturnToMainMenu(BrookesiaDisplay* display);

}  // namespace brookesia_ui
}  // namespace vocat
