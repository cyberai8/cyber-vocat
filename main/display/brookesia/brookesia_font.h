#pragma once

#include <esp_mmap_assets.h>
#include <lvgl.h>

namespace vocat::brookesia_ui {

/** Load font_puhui_common_* from assets partition index.json (full CJK). */
bool InitTextFontFromMmap(mmap_assets_handle_t assets);

const lv_font_t* TextFont();
const lv_font_t* LargeFont();

/**
 * Big ASCII-only font (30px) for prominent digits such as the clock picker,
 * alarm ring time and hourglass countdown. Unlike LargeFont(), this never
 * collapses to the 20px CJK asset font, so digits stay large.
 */
const lv_font_t* DigitFont();

/**
 * Big 30px font with a subset of the UI's Chinese glyphs (plus ASCII), used for
 * prominent page titles. Missing glyphs fall back to the 20px CJK asset font,
 * so it is safe to use with any text.
 */
const lv_font_t* BigFont();

/** Apply the active UI text font to an LVGL object. */
void ApplyTextFont(lv_obj_t* obj);

}  // namespace vocat::brookesia_ui
