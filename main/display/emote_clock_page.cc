#include "emote_display.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <ctime>

#include <esp_log.h>
#include <esp_timer.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <lvgl.h>

#include "alarm_pcm_player.h"
#include "application.h"
#include "assets/lang_config.h"
#include "audio_codec.h"
#include "board.h"
#include "settings.h"

// We use the SPIFFS-loaded "common" font (font_puhui_common_20_4.bin)
// which has full CJK coverage. The built-in "basic" 30/20 LVGL fonts
// only contain a tiny CJK subset (literally just "一" out of the weekday
// names!) so they would render most of our labels as blanks.
//
// `font_puhui_basic_20_4` stays declared to use as an ASCII-only fallback
// for the moment between BuildClockUi() and the asset font being applied,
// and so that the linker keeps it as the LVGL default.
//
// 注意：不要在这里 `LV_FONT_DECLARE(BUILTIN_TEXT_FONT)` 然后 `&BUILTIN_TEXT_FONT`
// 当 fallback —— 那会让链接器把整个 1MB+ 的 font_puhui_20_4 LVGL 字体
// (xiaozhi-fonts/src/font_puhui_20_4.c) 强行拖进 OTA 镜像，造成
// app 分区溢出（实测 ~196KB）。
//
// They MUST be declared at file scope (not in an anonymous namespace),
// otherwise the linker can't see the C++-mangled names.
LV_FONT_DECLARE(font_puhui_basic_20_4);
LV_FONT_DECLARE(font_puhui_basic_30_4);

namespace emote {

namespace {

// `gfx_render_lines_to_mask` skips a line entirely when (label height) <
// (font line_height). Use these to size every label safely.
//
// The runtime SPIFFS font is 20px (font_puhui_common_20_4) so its line
// height is 25.  We size all labels to fit either font.
constexpr int kFont30LineH = 38;  // headroom kept for future 30px font
constexpr int kFont20LineH = 25;  // font_puhui_common_20_4 / font_puhui_basic_20_4

// Color palette: pure black + a couple of accents. No layered card backgrounds.
constexpr uint32_t kColBg       = 0x000000;
constexpr uint32_t kColTextPri  = 0xFFFFFF;
constexpr uint32_t kColTextDim  = 0x8896A8;
constexpr uint32_t kColAccent   = 0x3DC9F0;
constexpr uint32_t kColDanger   = 0xF87171;
constexpr uint32_t kColPickHi   = 0x1E2632;
constexpr uint32_t kColBtnNeut  = 0x2A2F3A;
constexpr uint32_t kColBackBg   = 0x12161E;

// Layout knobs (1.85" round panel, 360x360 with hard disc clip @ r=180).
//
// Visible x range at common y values (approximation, panel actually clips
// pixels outside the disc circle):
//   y=20  : x in [80, 280]
//   y=70  : x in [40, 320]
//   y=120 : x in [22, 338]
//   y=180 : x in [ 0, 360]
//   y=240 : x in [22, 338]
//   y=300 : x in [60, 300]
//   y=320 : x in [78, 282]
//   y=340 : x in [104, 256]
//
// Vertical bands (no overlap; each row leaves at least 2-4px of breathing
// room above/below the next row):
//
//   Page common
//     20..62    title "闹钟"  /  "新建闹钟"
//
//   List page
//     70..107   back button "← 返回主页"
//     120..290  4 alarm rows (stride 44, h=38)
//     294..338  "+ 新建闹钟" button
//
//   Create overlay
//     80..124   7 weekday toggle buttons
//     129..157  "时" / "分" markers
//     163..277  3-row hour/minute picker
//     279..316  "取消" / "删除" / "确定"
// The alarm PCM clips are converted from `main/assets/common/clock.ogg` and
// trimmed to ~1s; repeat every 1s until user presses "Stop".
constexpr int kAlarmRingRepeatSec = 1;

constexpr int kListTopY      = 116;
constexpr int kListRowH      = kFont30LineH + 2;    // 40
constexpr int kListRowStride = 48;                  // h=40 + gap=8
constexpr int kListRowMaxBot = kListTopY + 3 * kListRowStride + kListRowH; // 300

constexpr int kBackBtnTopY   = 70;
constexpr int kBackBtnW      = 220;
constexpr int kBackBtnH      = kFont20LineH + 16;   // 41

constexpr int kAddBtnBottomOfs = 22;                // y-offset from screen bottom
constexpr int kAddBtnW         = 200;
constexpr int kAddBtnH         = kFont30LineH + 10; // 48

// Create overlay layout (all values are CENTER-y for CENTER align)
constexpr int kCreateTitleTopY     = 20;
constexpr int kWeekdayCenterY      = 102;           // top=80, bottom=124
constexpr int kWeekdayBtnH         = kFont30LineH + 10; // 48
constexpr int kWeekdayRowWidth     = 280;           // 7 cells × 40px
constexpr int kWeekdayBtnW         = 40;
constexpr int kPickerLabelsCenterY = 143;           // "时" / "分" markers
constexpr int kPickerCenterY       = 220;           // center of selected row
constexpr int kPickerRowStep       = 36;
/** 「分」列：滑动多少像素计为 1 分钟（小=灵敏）。「时」列仍用 kPickerRowStep，与原先一致。 */
constexpr int kPickerMinuteSwipePxPerStep = 6;
constexpr int kPickerCellH         = kFont30LineH + 4;  // 42
constexpr int kPickerCellW         = 86;
constexpr int kPickerColXOffset    = 60;            // ±60 from screen center
constexpr int kBottomBtnCenterY    = 298;

constexpr int kBottomBtnW          = 78;
constexpr int kBottomBtnH          = kFont20LineH + 16; // 41
constexpr int kBottomBtnXOffset    = 90;            // ±90 from screen center

const char* ClockWeekdayShort(int weekday)
{
    static const char* const kTable[7] = {
        Lang::Strings::CLOCK_WD_MON_SHORT,
        Lang::Strings::CLOCK_WD_TUE_SHORT,
        Lang::Strings::CLOCK_WD_WED_SHORT,
        Lang::Strings::CLOCK_WD_THU_SHORT,
        Lang::Strings::CLOCK_WD_FRI_SHORT,
        Lang::Strings::CLOCK_WD_SAT_SHORT,
        Lang::Strings::CLOCK_WD_SUN_SHORT,
    };
    if (weekday < 0 || weekday > 6) {
        weekday = 0;
    }
    return kTable[weekday];
}

const char* ClockWeekdayFull(int weekday)
{
    static const char* const kTable[7] = {
        Lang::Strings::CLOCK_WD_MON_FULL,
        Lang::Strings::CLOCK_WD_TUE_FULL,
        Lang::Strings::CLOCK_WD_WED_FULL,
        Lang::Strings::CLOCK_WD_THU_FULL,
        Lang::Strings::CLOCK_WD_FRI_FULL,
        Lang::Strings::CLOCK_WD_SAT_FULL,
        Lang::Strings::CLOCK_WD_SUN_FULL,
    };
    if (weekday < 0 || weekday > 6) {
        weekday = 0;
    }
    return kTable[weekday];
}

uint8_t WeekdayMaskSingle(int weekday)
{
    if (weekday < 0) weekday = 0;
    if (weekday > 6) weekday = 6;
    return static_cast<uint8_t>(1u << weekday);
}

void FormatWeekdayMaskFull(char* out, size_t out_len, uint8_t mask)
{
    if (out == nullptr || out_len == 0) return;
    out[0] = '\0';
    if (mask == 0) {
        std::snprintf(out, out_len, "%s", Lang::Strings::CLOCK_WEEKDAY_NONE);
        return;
    }
    if (mask == 0x7F) {
        std::snprintf(out, out_len, "%s", Lang::Strings::CLOCK_WEEKDAY_DAILY);
        return;
    }
    size_t used = 0;
    for (int i = 0; i < 7; ++i) {
        if (!(mask & (1u << i))) continue;
        const char* wd = ClockWeekdayFull(i);
        const size_t wd_len = std::strlen(wd);
        if (used + wd_len + 2 >= out_len) break;
        if (used > 0) {
            out[used++] = ' ';
        }
        std::memcpy(out + used, wd, wd_len);
        used += wd_len;
        out[used] = '\0';
    }
}

void FormatAlarmRow(char* out, size_t out_len, const EmoteDisplay::AlarmItem& a)
{
    char wd_buf[64];
    FormatWeekdayMaskFull(wd_buf, sizeof(wd_buf), a.weekday_mask);
    std::snprintf(out, out_len, "%02u:%02u  %s", a.hour, a.minute, wd_buf);
}

bool HitRect(int x, int y, int cx, int cy, int w, int h)
{
    const int hw = w / 2;
    const int hh = h / 2;
    return x >= cx - hw && x <= cx + hw && y >= cy - hh && y <= cy + hh;
}

void StyleLabel(gfx_obj_t* obj, int w, int h, uint32_t color,
                gfx_text_align_t align, const void* font,
                bool fill_bg, uint32_t bg_color, int bg_radius = -1)
{
    if (!obj) return;
    gfx_obj_set_size(obj, static_cast<uint16_t>(w), static_cast<uint16_t>(h));
    gfx_label_set_long_mode(obj, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(obj, align);
    /* Vertically center text inside the label rect — by default the renderer
     * draws text flush with the top edge which makes any padded button look
     * "stuck to the top" of its colored background. */
    gfx_label_set_vertical_align(obj, 1);
    gfx_label_set_color(obj, GFX_COLOR_HEX(color));
    gfx_label_set_font(obj, const_cast<void*>(font));
    if (fill_bg) {
        gfx_label_set_bg_color(obj, GFX_COLOR_HEX(bg_color));
        gfx_label_set_bg_enable(obj, true);
        const int radius = (bg_radius >= 0) ? bg_radius : (std::min(w, h) / 2);
        gfx_label_set_bg_radius(obj, static_cast<uint16_t>(std::max(0, radius)));
    } else {
        gfx_label_set_bg_enable(obj, false);
        gfx_label_set_bg_radius(obj, 0);
    }
}

} // namespace

// Returns the SPIFFS-loaded text font (full CJK coverage). Falls back to the
// builtin basic font if the asset partition hasn't been initialised yet —
// in that case CJK glyphs will be missing but ASCII still renders.
const void* EmoteDisplay::GetClockCjkFont() const
{
    void* loaded = emote_get_text_font(emote_handle_);
    if (loaded) return loaded;
    return &font_puhui_basic_20_4;
}

void EmoteDisplay::BuildClockUi()
{
    if (!emote_handle_) return;
    if (clock_title_label_ != nullptr) return;

    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }

    clock_page_bg_       = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_clk_bg");
    clock_title_label_   = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_clk_title");
    clock_back_label_    = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_clk_back");
    clock_add_label_     = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_clk_add");
    clock_empty_hint_    = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_clk_empty");
    for (size_t i = 0; i < kClockListRows; ++i) {
        char name[32];
        std::snprintf(name, sizeof(name), "xz_clk_row_%u", static_cast<unsigned>(i));
        clock_alarm_rows_[i] = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, name);
    }

    clock_create_bg_     = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_clk_cbg");
    clock_create_title_  = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_clk_ctitle");
    clock_create_cancel_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_clk_cancel");
    clock_create_ok_     = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_clk_ok");
    clock_create_delete_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_clk_del");

    for (int i = 0; i < 7; ++i) {
        char name[32];
        std::snprintf(name, sizeof(name), "xz_clk_wd_%d", i);
        clock_weekday_btns_[i] = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, name);
    }
    clock_picker_label_hour_   = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_clk_h_lbl");
    clock_picker_label_minute_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_clk_m_lbl");
    for (int c = 0; c < kPickerCols; ++c) {
        for (int r = 0; r < kPickerRows; ++r) {
            char name[40];
            std::snprintf(name, sizeof(name), "xz_clk_pk_%d_%d", c, r);
            clock_picker_labels_[c][r] = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, name);
        }
    }

    if (clock_page_bg_ == nullptr || clock_title_label_ == nullptr ||
        clock_back_label_ == nullptr || clock_add_label_ == nullptr ||
        clock_empty_hint_ == nullptr || clock_create_bg_ == nullptr ||
        clock_create_title_ == nullptr || clock_create_cancel_ == nullptr ||
        clock_create_ok_ == nullptr || clock_create_delete_ == nullptr ||
        clock_picker_label_hour_ == nullptr || clock_picker_label_minute_ == nullptr) {
        ESP_LOGE("Clock", "BuildClockUi: failed to create clock UI");
        emote_unlock(emote_handle_);
        return;
    }
    for (auto* row : clock_alarm_rows_) {
        if (row == nullptr) {
            ESP_LOGE("Clock", "BuildClockUi: failed to create clock row UI");
            emote_unlock(emote_handle_);
            return;
        }
    }
    for (auto* btn : clock_weekday_btns_) {
        if (btn == nullptr) {
            ESP_LOGE("Clock", "BuildClockUi: failed to create weekday UI");
            emote_unlock(emote_handle_);
            return;
        }
    }
    for (int c = 0; c < kPickerCols; ++c) {
        for (int r = 0; r < kPickerRows; ++r) {
            if (clock_picker_labels_[c][r] == nullptr) {
                ESP_LOGE("Clock", "BuildClockUi: failed to create picker UI");
                emote_unlock(emote_handle_);
                return;
            }
        }
    }

    const void* cjk_font   = GetClockCjkFont();           // SPIFFS-loaded, full CJK
    const void* ascii_30   = &font_puhui_basic_30_4;      // ASCII-only, big digits
    const void* ascii_20   = &font_puhui_basic_20_4;      // ASCII-only, small digits

    // ===== Pure-black full-screen background =====
    gfx_obj_align(clock_page_bg_, GFX_ALIGN_CENTER, 0, 0);
    StyleLabel(clock_page_bg_, width_, height_, kColBg, GFX_TEXT_ALIGN_CENTER,
               ascii_20, true, kColBg, 0);
    gfx_label_set_text(clock_page_bg_, " ");

    // ===== List page =====
    gfx_obj_align(clock_title_label_, GFX_ALIGN_TOP_MID, 0, kCreateTitleTopY);
    StyleLabel(clock_title_label_, 240, kFont20LineH + 6,
               kColTextPri, GFX_TEXT_ALIGN_CENTER, cjk_font, false, 0);
    gfx_label_set_text(clock_title_label_, Lang::Strings::CLOCK_TITLE);

    gfx_obj_align(clock_back_label_, GFX_ALIGN_TOP_MID, 0, kBackBtnTopY);
    StyleLabel(clock_back_label_, kBackBtnW, kBackBtnH,
               kColAccent, GFX_TEXT_ALIGN_CENTER, cjk_font,
               true, kColBackBg);
    gfx_label_set_text(clock_back_label_, Lang::Strings::UI_BACK_HOME);

    for (size_t i = 0; i < kClockListRows; ++i) {
        gfx_obj_align(clock_alarm_rows_[i], GFX_ALIGN_TOP_MID, 0,
                      kListTopY + static_cast<int>(i) * kListRowStride);
        StyleLabel(clock_alarm_rows_[i], 320, kListRowH,
                   kColTextPri, GFX_TEXT_ALIGN_CENTER, cjk_font, false, 0);
        gfx_label_set_text(clock_alarm_rows_[i], "");
    }

    gfx_obj_align(clock_empty_hint_, GFX_ALIGN_CENTER, 0, 20);
    StyleLabel(clock_empty_hint_, 280, kFont20LineH + 6,
               kColTextDim, GFX_TEXT_ALIGN_CENTER, cjk_font, false, 0);
    gfx_label_set_text(clock_empty_hint_, Lang::Strings::CLOCK_EMPTY_HINT);

    gfx_obj_align(clock_add_label_, GFX_ALIGN_BOTTOM_MID, 0, -kAddBtnBottomOfs);
    StyleLabel(clock_add_label_, kAddBtnW, kAddBtnH,
               kColBg, GFX_TEXT_ALIGN_CENTER, cjk_font, true, kColAccent);
    gfx_label_set_text(clock_add_label_, Lang::Strings::CLOCK_ADD);

    // ===== Create overlay =====
    gfx_obj_align(clock_create_bg_, GFX_ALIGN_CENTER, 0, 0);
    StyleLabel(clock_create_bg_, width_, height_, kColBg, GFX_TEXT_ALIGN_CENTER,
               ascii_20, true, kColBg, 0);
    gfx_label_set_text(clock_create_bg_, " ");

    gfx_obj_align(clock_create_title_, GFX_ALIGN_TOP_MID, 0, kCreateTitleTopY);
    StyleLabel(clock_create_title_, 240, kFont20LineH + 6,
               kColTextPri, GFX_TEXT_ALIGN_CENTER, cjk_font, false, 0);
    gfx_label_set_text(clock_create_title_, Lang::Strings::CLOCK_CREATE_TITLE);

    // 7 weekday toggle buttons in a single horizontal row.
    const int wd_left_center_x = -kWeekdayRowWidth / 2 + kWeekdayBtnW / 2; // -120
    const int wd_y_off = kWeekdayCenterY - height_ / 2;
    for (int i = 0; i < 7; ++i) {
        gfx_obj_align(clock_weekday_btns_[i], GFX_ALIGN_CENTER,
                      wd_left_center_x + i * kWeekdayBtnW, wd_y_off);
        StyleLabel(clock_weekday_btns_[i], kWeekdayBtnW - 4, kFont20LineH + 8,
                   kColTextDim, GFX_TEXT_ALIGN_CENTER, cjk_font,
                   false, 0);
        gfx_label_set_text(clock_weekday_btns_[i], ClockWeekdayShort(i));
    }

    // "时" / "分" small markers above the picker columns.
    const int picker_label_y_off = kPickerLabelsCenterY - height_ / 2;
    gfx_obj_align(clock_picker_label_hour_, GFX_ALIGN_CENTER,
                  -kPickerColXOffset, picker_label_y_off);
    StyleLabel(clock_picker_label_hour_, kPickerCellW, kFont20LineH + 4,
               kColTextDim, GFX_TEXT_ALIGN_CENTER, cjk_font, false, 0);
    gfx_label_set_text(clock_picker_label_hour_, Lang::Strings::CLOCK_HOUR_UNIT);

    gfx_obj_align(clock_picker_label_minute_, GFX_ALIGN_CENTER,
                  kPickerColXOffset, picker_label_y_off);
    StyleLabel(clock_picker_label_minute_, kPickerCellW, kFont20LineH + 4,
               kColTextDim, GFX_TEXT_ALIGN_CENTER, cjk_font, false, 0);
    gfx_label_set_text(clock_picker_label_minute_, Lang::Strings::CLOCK_MINUTE_UNIT);

    // Hour/minute picker (3 rows; middle is the selected value). Digits are
    // ASCII so we can use the BIG built-in 30px font for prominence.
    const int col_x[kPickerCols] = {-kPickerColXOffset, kPickerColXOffset};
    const int picker_center_off_y = kPickerCenterY - height_ / 2;
    for (int c = 0; c < kPickerCols; ++c) {
        for (int r = 0; r < kPickerRows; ++r) {
            const int delta = r - kPickerRows / 2;
            gfx_obj_align(clock_picker_labels_[c][r], GFX_ALIGN_CENTER,
                          col_x[c],
                          picker_center_off_y + delta * kPickerRowStep);
            StyleLabel(clock_picker_labels_[c][r], kPickerCellW, kPickerCellH,
                       kColTextDim, GFX_TEXT_ALIGN_CENTER, ascii_30,
                       false, 0);
            gfx_label_set_text(clock_picker_labels_[c][r], "");
        }
    }

    // Bottom action buttons (CJK text).
    const int btn_off_y = kBottomBtnCenterY - height_ / 2;
    gfx_obj_align(clock_create_cancel_, GFX_ALIGN_CENTER, -kBottomBtnXOffset, btn_off_y);
    StyleLabel(clock_create_cancel_, kBottomBtnW, kBottomBtnH,
               kColTextPri, GFX_TEXT_ALIGN_CENTER, cjk_font,
               true, kColBtnNeut);
    gfx_label_set_text(clock_create_cancel_, Lang::Strings::UI_CANCEL);

    gfx_obj_align(clock_create_delete_, GFX_ALIGN_CENTER, 0, btn_off_y);
    StyleLabel(clock_create_delete_, kBottomBtnW, kBottomBtnH,
               kColTextPri, GFX_TEXT_ALIGN_CENTER, cjk_font,
               true, kColDanger);
    gfx_label_set_text(clock_create_delete_, Lang::Strings::UI_DELETE);

    gfx_obj_align(clock_create_ok_, GFX_ALIGN_CENTER, kBottomBtnXOffset, btn_off_y);
    StyleLabel(clock_create_ok_, kBottomBtnW, kBottomBtnH,
               kColBg, GFX_TEXT_ALIGN_CENTER, cjk_font,
               true, kColAccent);
    gfx_label_set_text(clock_create_ok_, Lang::Strings::UI_OK);

    clock_picker_weekday_mask_ = WeekdayMaskSingle(clock_picker_weekday_);
    SetClockUiVisible(false);
    SetClockCreateUiVisible(false);

    emote_unlock(emote_handle_);
}

void EmoteDisplay::SetClockUiVisible(bool visible)
{
    const bool list = visible && !clock_create_visible_;
    if (clock_page_bg_)     gfx_obj_set_visible(clock_page_bg_,     list || clock_create_visible_);
    if (clock_title_label_) gfx_obj_set_visible(clock_title_label_, list);
    if (clock_back_label_)  gfx_obj_set_visible(clock_back_label_,  list);
    if (clock_add_label_)   gfx_obj_set_visible(clock_add_label_,   list);
    for (auto* row : clock_alarm_rows_) {
        if (row) gfx_obj_set_visible(row, list);
    }
    if (clock_empty_hint_) {
        gfx_obj_set_visible(clock_empty_hint_, list && alarms_.empty());
    }
}

void EmoteDisplay::SetClockCreateUiVisible(bool visible)
{
    if (clock_create_bg_)     gfx_obj_set_visible(clock_create_bg_,     visible);
    if (clock_create_title_)  gfx_obj_set_visible(clock_create_title_,  visible);
    if (clock_create_cancel_) gfx_obj_set_visible(clock_create_cancel_, visible);
    if (clock_create_ok_)     gfx_obj_set_visible(clock_create_ok_,     visible);
    if (clock_create_delete_) gfx_obj_set_visible(clock_create_delete_, visible && clock_edit_mode_);
    if (clock_picker_label_hour_)   gfx_obj_set_visible(clock_picker_label_hour_,   visible);
    if (clock_picker_label_minute_) gfx_obj_set_visible(clock_picker_label_minute_, visible);
    for (int c = 0; c < kPickerCols; ++c) {
        for (int r = 0; r < kPickerRows; ++r) {
            if (clock_picker_labels_[c][r]) {
                gfx_obj_set_visible(clock_picker_labels_[c][r], visible);
            }
        }
    }
    for (int i = 0; i < 7; ++i) {
        if (clock_weekday_btns_[i]) {
            gfx_obj_set_visible(clock_weekday_btns_[i], visible);
        }
    }

    if (visible) {
        if (clock_page_bg_)    gfx_obj_set_visible(clock_page_bg_,    true);
        if (clock_title_label_)gfx_obj_set_visible(clock_title_label_,false);
        if (clock_back_label_) gfx_obj_set_visible(clock_back_label_, false);
        if (clock_add_label_)  gfx_obj_set_visible(clock_add_label_,  false);
        if (clock_empty_hint_) gfx_obj_set_visible(clock_empty_hint_, false);
        for (auto* row : clock_alarm_rows_) {
            if (row) gfx_obj_set_visible(row, false);
        }
    }
}

void EmoteDisplay::UpdateClockListUi()
{
    if (!clock_alarm_rows_[0]) return;
    if (clock_create_visible_) return;

    const int total = static_cast<int>(alarms_.size());
    const int max_scroll = std::max(0, total - static_cast<int>(kClockListRows));
    if (clock_list_scroll_ < 0)            clock_list_scroll_ = 0;
    if (clock_list_scroll_ > max_scroll)   clock_list_scroll_ = max_scroll;

    const bool empty = (total == 0);
    if (clock_empty_hint_) {
        gfx_obj_set_visible(clock_empty_hint_, empty && clock_page_visible_);
    }
    for (size_t i = 0; i < kClockListRows; ++i) {
        if (clock_alarm_rows_[i] == nullptr) continue;
        const int data_idx = clock_list_scroll_ + static_cast<int>(i);
        if (data_idx < total) {
            char buf[96];
            FormatAlarmRow(buf, sizeof(buf), alarms_[static_cast<size_t>(data_idx)]);
            gfx_label_set_text(clock_alarm_rows_[i], buf);
            gfx_obj_set_visible(clock_alarm_rows_[i], clock_page_visible_);
        } else {
            gfx_label_set_text(clock_alarm_rows_[i], "");
            gfx_obj_set_visible(clock_alarm_rows_[i], false);
        }
    }
    // Title shows total count when there's overflow so the user knows there
    // are more alarms than the four currently visible. e.g. "闹钟  3 / 12".
    if (clock_title_label_) {
        if (total > static_cast<int>(kClockListRows)) {
            char title_buf[64];
            const int top1 = clock_list_scroll_ + 1;
            const int bot1 = std::min(total, top1 + static_cast<int>(kClockListRows) - 1);
            std::snprintf(title_buf, sizeof(title_buf), Lang::Strings::CLOCK_TITLE_RANGE_FMT,
                          top1, bot1, total);
            gfx_label_set_text(clock_title_label_, title_buf);
        } else {
            gfx_label_set_text(clock_title_label_, Lang::Strings::CLOCK_TITLE);
        }
    }
}

void EmoteDisplay::UpdateClockCreateUi()
{
    // Weekday toggle buttons: filled accent when selected, dim outline-style otherwise.
    for (int i = 0; i < 7; ++i) {
        if (!clock_weekday_btns_[i]) continue;
        const bool on = (clock_picker_weekday_mask_ & (1u << i)) != 0;
        gfx_label_set_text(clock_weekday_btns_[i], ClockWeekdayShort(i));
        if (on) {
            gfx_label_set_color(clock_weekday_btns_[i], GFX_COLOR_HEX(kColBg));
            gfx_label_set_bg_color(clock_weekday_btns_[i], GFX_COLOR_HEX(kColAccent));
            gfx_label_set_bg_enable(clock_weekday_btns_[i], true);
            gfx_label_set_bg_radius(clock_weekday_btns_[i], static_cast<uint16_t>((kFont20LineH + 8) / 2));
        } else {
            gfx_label_set_color(clock_weekday_btns_[i], GFX_COLOR_HEX(kColTextDim));
            gfx_label_set_bg_enable(clock_weekday_btns_[i], false);
            gfx_label_set_bg_radius(clock_weekday_btns_[i], 0);
        }
    }

    // Hour/minute picker.
    const int selected_row = kPickerRows / 2;
    for (int c = 0; c < kPickerCols; ++c) {
        for (int r = 0; r < kPickerRows; ++r) {
            if (!clock_picker_labels_[c][r]) continue;
            const int delta = r - selected_row;
            char txt[16];
            if (c == 0) {
                int h = (clock_picker_hour_ + delta) % 24;
                if (h < 0) h += 24;
                std::snprintf(txt, sizeof(txt), "%02d", h);
            } else {
                int m = (clock_picker_minute_ + delta) % 60;
                if (m < 0) m += 60;
                std::snprintf(txt, sizeof(txt), "%02d", m);
            }
            gfx_label_set_text(clock_picker_labels_[c][r], txt);

            const bool is_selected = (r == selected_row);
            const bool col_focus   = (c == clock_picker_focus_col_);
            uint32_t color = kColTextDim;
            if (is_selected && col_focus) {
                color = kColAccent;
            } else if (is_selected) {
                color = kColTextPri;
            }
            gfx_label_set_color(clock_picker_labels_[c][r], GFX_COLOR_HEX(color));
            if (is_selected) {
                gfx_label_set_bg_color(clock_picker_labels_[c][r], GFX_COLOR_HEX(kColPickHi));
                gfx_label_set_bg_enable(clock_picker_labels_[c][r], true);
                gfx_label_set_bg_radius(clock_picker_labels_[c][r], static_cast<uint16_t>(kPickerCellH / 2));
            } else {
                gfx_label_set_bg_enable(clock_picker_labels_[c][r], false);
                gfx_label_set_bg_radius(clock_picker_labels_[c][r], 0);
            }
        }
    }

    if (clock_create_title_) {
        gfx_label_set_text(clock_create_title_,
                           clock_edit_mode_ ? Lang::Strings::CLOCK_EDIT_TITLE
                                            : Lang::Strings::CLOCK_CREATE_TITLE);
    }
}

bool EmoteDisplay::AddAlarm(uint8_t hour, uint8_t minute, uint8_t weekday_mask)
{
    if (hour > 23 || minute > 59) {
        return false;
    }
    if (alarms_.size() >= kClockMaxAlarms) {
        return false;
    }
    AlarmItem item;
    item.hour = hour;
    item.minute = minute;
    if (weekday_mask == 0) {
        time_t now = time(nullptr);
        struct tm lt {};
        localtime_r(&now, &lt);
        const int weekday_mon0 = (lt.tm_wday == 0) ? 6 : (lt.tm_wday - 1);
        item.weekday_mask = static_cast<uint8_t>(1u << weekday_mon0);
    } else {
        item.weekday_mask = static_cast<uint8_t>(weekday_mask & 0x7F);
    }
    alarms_.push_back(item);
    alarm_last_fired_keys_.assign(alarms_.size(), -1);
    SaveAlarmsToNvs();
    StartAlarmTicker();
    if (clock_page_visible_) {
        if (emote_handle_ && emote_lock(emote_handle_) == ESP_OK) {
            UpdateClockListUi();
            emote_notify_all_refresh(emote_handle_);
            emote_unlock(emote_handle_);
        } else {
            UpdateClockListUi();
        }
    }
    return true;
}

bool EmoteDisplay::AddAlarmAndShow(uint8_t hour, uint8_t minute, uint8_t weekday_mask)
{
    if (!AddAlarm(hour, minute, weekday_mask)) {
        return false;
    }
    clock_create_visible_ = false;
    clock_edit_mode_ = false;
    clock_edit_index_ = -1;
    const int total = static_cast<int>(alarms_.size());
    const int max_scroll = std::max(0, total - static_cast<int>(kClockListRows));
    clock_list_scroll_ = max_scroll;
    ShowClockPage(true);
    if (emote_handle_ && emote_lock(emote_handle_) == ESP_OK) {
        UpdateClockListUi();
        emote_notify_all_refresh(emote_handle_);
        emote_unlock(emote_handle_);
    } else {
        UpdateClockListUi();
    }
    return true;
}

void EmoteDisplay::OpenAlarmApp()
{
    clock_create_visible_ = false;
    ShowClockPage(true);
}

void EmoteDisplay::AddAlarmFromSelection()
{
    AlarmItem item;
    item.weekday_mask = clock_picker_weekday_mask_
                            ? clock_picker_weekday_mask_
                            : WeekdayMaskSingle(clock_picker_weekday_);
    item.hour   = static_cast<uint8_t>(clock_picker_hour_);
    item.minute = static_cast<uint8_t>(clock_picker_minute_);
    if (clock_edit_mode_ && clock_edit_index_ >= 0 &&
        static_cast<size_t>(clock_edit_index_) < alarms_.size()) {
        alarms_[static_cast<size_t>(clock_edit_index_)] = item;
        if (alarm_last_fired_keys_.size() == alarms_.size()) {
            alarm_last_fired_keys_[static_cast<size_t>(clock_edit_index_)] = -1;
        }
    } else if (alarms_.size() < kClockMaxAlarms) {
        alarms_.push_back(item);
        // Auto-scroll so the freshly-created alarm is visible.
        const int total = static_cast<int>(alarms_.size());
        const int max_scroll = std::max(0, total - static_cast<int>(kClockListRows));
        clock_list_scroll_ = max_scroll;
    }
    // Resize the per-alarm dedupe vector to match and persist.
    alarm_last_fired_keys_.assign(alarms_.size(), -1);
    SaveAlarmsToNvs();
    StartAlarmTicker();
}

void EmoteDisplay::DismissClockPageLayerInternal()
{
    if (!emote_handle_) {
        return;
    }
    clock_page_visible_ = false;
    clock_create_visible_ = false;
    clock_edit_mode_ = false;
    clock_edit_index_ = -1;
    SetClockUiVisible(false);
    SetClockCreateUiVisible(false);
    UpdateClockListUi();
    UpdateClockCreateUi();
}

void EmoteDisplay::ShowClockPage(bool show)
{
    if (show) {
        if (music_page_visible_) {
            ShowMusicPage(false);
        }
        if (picture_page_visible_) {
            ShowPicturePage(false);
        }
        if (settings_page_visible_) {
            ShowSettingsPage(false);
        }
    }

    BuildClockUi();

    if (!emote_handle_) return;
    if (emote_lock(emote_handle_) != ESP_OK) return;
    clock_page_visible_ = show;
    if (!show) {
        clock_create_visible_ = false;
        clock_edit_mode_ = false;
        clock_edit_index_ = -1;
    }

    if (show) {
        home_chat_visible_ = false;
        DismissMusicPageLayerInternal();
        // Avoid flashing default emote between dismiss and clock chrome.
        DismissIntimacyPageInternal(false);
        ClearDefaultEmoteUiTransientText();
        SetDefaultEmoteUiVisible(false);
        HideRingMenuImmediateUnderLock();
        StartAlarmTicker();
        SetClockUiVisible(true);
        SetClockCreateUiVisible(clock_create_visible_);
        UpdateClockListUi();
        UpdateClockCreateUi();
    } else {
        DismissClockPageLayerInternal();
        SetDefaultEmoteUiVisible(true);
        UpdateStatusBar(true);
    }

    emote_notify_all_refresh(emote_handle_);

    emote_unlock(emote_handle_);
}

// =============================================================================
// Alarm scheduler
// =============================================================================

void EmoteDisplay::OnAlarmTick(void* arg)
{
    auto* self = static_cast<EmoteDisplay*>(arg);
    if (self) self->CheckAlarmsTick();
}

void EmoteDisplay::StartAlarmTicker()
{
    if (alarm_check_timer_ != nullptr) {
        return;
    }
    const esp_timer_create_args_t args = {
        .callback = &EmoteDisplay::OnAlarmTick,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "alarm_check",
        .skip_unhandled_events = true,
    };
    if (esp_timer_create(&args, &alarm_check_timer_) != ESP_OK) {
        ESP_LOGE("Clock", "Failed to create alarm_check timer");
        alarm_check_timer_ = nullptr;
        return;
    }
    // Tick every 15s — long enough not to be wasteful, short enough that we
    // never miss the minute window even if cron-style ticks are noisy.
    esp_timer_start_periodic(alarm_check_timer_, 15ULL * 1000ULL * 1000ULL);
    ESP_LOGI("Clock", "Alarm ticker started");
}

void EmoteDisplay::StopAlarmTicker()
{
    if (alarm_check_timer_ == nullptr) return;
    esp_timer_stop(alarm_check_timer_);
    esp_timer_delete(alarm_check_timer_);
    alarm_check_timer_ = nullptr;
}

void EmoteDisplay::CheckAlarmsTick()
{
    if (alarms_.empty()) {
        return;
    }

    time_t now = time(nullptr);
    struct tm lt{};
    localtime_r(&now, &lt);
    if (lt.tm_year < (2025 - 1900)) {
        // System time isn't yet set (no NTP). Skip silently — don't fire
        // false alarms during boot.
        return;
    }

    // tm_wday: 0=Sun, 1=Mon, ..., 6=Sat. Our mask: bit0=Mon ... bit6=Sun.
    int weekday_mon0 = (lt.tm_wday == 0) ? 6 : (lt.tm_wday - 1);
    const uint8_t today_bit = static_cast<uint8_t>(1u << weekday_mon0);
    const int now_minute_key = lt.tm_yday * 1440 + lt.tm_hour * 60 + lt.tm_min;

    if (alarm_last_fired_keys_.size() != alarms_.size()) {
        alarm_last_fired_keys_.assign(alarms_.size(), -1);
    }

    for (size_t i = 0; i < alarms_.size(); ++i) {
        const auto& a = alarms_[i];
        if (a.hour != lt.tm_hour || a.minute != lt.tm_min) continue;
        // Empty mask means "today only, fire once" — match any day.
        if (a.weekday_mask != 0 && (a.weekday_mask & today_bit) == 0) continue;
        if (alarm_last_fired_keys_[i] == now_minute_key) continue;
        alarm_last_fired_keys_[i] = now_minute_key;
        Application::GetInstance().Schedule([this, a]() {
            TriggerAlarm(a);
        });
    }
}

void EmoteDisplay::TriggerAlarm(const AlarmItem& alarm)
{
    if (alarm_ringing_) {
        return;
    }
    auto& app = Application::GetInstance();
    const DeviceState state = app.GetDeviceState();
    if (state == kDeviceStateSpeaking || state == kDeviceStateListening || state == kDeviceStateConnecting) {
        app.SwitchToIdle();
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), Lang::Strings::CLOCK_ALARM_RING_FMT, alarm.hour, alarm.minute);
    ESP_LOGI("Clock", "%s", buf);

    // First fire: show overlay + start the periodic re-ring loop.
    ShowAlarmRingingOverlay(alarm);
}

// =============================================================================
// NVS persistence (alarms survive reboot)
// =============================================================================

namespace {

constexpr const char* kNvsNamespace = "clock";
constexpr const char* kNvsKeyAlarms = "alarms";

std::string SerializeAlarms(const std::vector<EmoteDisplay::AlarmItem>& v)
{
    std::string out;
    char buf[24];
    for (size_t i = 0; i < v.size(); ++i) {
        std::snprintf(buf, sizeof(buf), "%u:%u:%u",
                      static_cast<unsigned>(v[i].weekday_mask),
                      static_cast<unsigned>(v[i].hour),
                      static_cast<unsigned>(v[i].minute));
        if (i) out.push_back(';');
        out.append(buf);
    }
    return out;
}

std::vector<EmoteDisplay::AlarmItem> DeserializeAlarms(const std::string& s, size_t cap)
{
    std::vector<EmoteDisplay::AlarmItem> out;
    if (s.empty()) return out;
    size_t pos = 0;
    while (pos < s.size() && out.size() < cap) {
        size_t end = s.find(';', pos);
        if (end == std::string::npos) end = s.size();
        unsigned mask = 0, hour = 0, minute = 0;
        if (std::sscanf(s.c_str() + pos, "%u:%u:%u", &mask, &hour, &minute) == 3) {
            EmoteDisplay::AlarmItem a;
            a.weekday_mask = static_cast<uint8_t>(mask & 0x7F);
            a.hour   = static_cast<uint8_t>(hour   % 24);
            a.minute = static_cast<uint8_t>(minute % 60);
            out.push_back(a);
        }
        pos = end + 1;
    }
    return out;
}

} // namespace

void EmoteDisplay::SaveAlarmsToNvs()
{
    Settings s(kNvsNamespace, true);
    s.SetString(kNvsKeyAlarms, SerializeAlarms(alarms_));
    ESP_LOGI("Clock", "Saved %u alarms to NVS", static_cast<unsigned>(alarms_.size()));
}

void EmoteDisplay::LoadAlarmsFromNvs()
{
    Settings s(kNvsNamespace, false);
    std::string raw = s.GetString(kNvsKeyAlarms, "");
    alarms_ = DeserializeAlarms(raw, kClockMaxAlarms);
    alarm_last_fired_keys_.assign(alarms_.size(), -1);
    ESP_LOGI("Clock", "Loaded %u alarms from NVS", static_cast<unsigned>(alarms_.size()));
}

// =============================================================================
// Full-screen "alarm ringing" overlay
// =============================================================================

void EmoteDisplay::OnRingingTick(void* arg)
{
    auto* self = static_cast<EmoteDisplay*>(arg);
    if (self) self->RingingTick();
}


void EmoteDisplay::BuildAlarmRingingUi()
{
    if (!emote_handle_) return;
    if (alarm_ring_bg_ != nullptr) return;

    if (emote_lock(emote_handle_) != ESP_OK) return;

    alarm_ring_bg_       = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_alm_bg");
    alarm_ring_title_    = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_alm_title");
    alarm_ring_time_     = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_alm_time");
    alarm_ring_stop_btn_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_alm_stop");

    if (alarm_ring_bg_ == nullptr || alarm_ring_title_ == nullptr ||
        alarm_ring_time_ == nullptr || alarm_ring_stop_btn_ == nullptr) {
        ESP_LOGE("Clock", "BuildAlarmRingingUi: failed to create alarm ringing UI");
        alarm_ring_bg_ = nullptr;
        alarm_ring_title_ = nullptr;
        alarm_ring_time_ = nullptr;
        alarm_ring_stop_btn_ = nullptr;
        emote_unlock(emote_handle_);
        return;
    }

    const void* cjk_font = GetClockCjkFont();
    const void* ascii_30 = &font_puhui_basic_30_4;

    // Full-screen bg: red tint to grab attention even on the round panel edges.
    gfx_obj_align(alarm_ring_bg_, GFX_ALIGN_CENTER, 0, 0);
    StyleLabel(alarm_ring_bg_, width_, height_, kColBg, GFX_TEXT_ALIGN_CENTER,
               &font_puhui_basic_20_4, true, 0x2A0A0A, 0);
    gfx_label_set_text(alarm_ring_bg_, " ");

    // "闹钟时间到" centred near top of the disc.
    gfx_obj_align(alarm_ring_title_, GFX_ALIGN_CENTER, 0, -90);
    StyleLabel(alarm_ring_title_, 280, kFont20LineH + 8,
               kColTextPri, GFX_TEXT_ALIGN_CENTER, cjk_font, false, 0);
    gfx_label_set_text(alarm_ring_title_, Lang::Strings::CLOCK_ALARM_RING);

    // Big HH:MM digits in the centre.
    gfx_obj_align(alarm_ring_time_, GFX_ALIGN_CENTER, 0, -28);
    StyleLabel(alarm_ring_time_, 220, kFont30LineH + 8,
               kColAccent, GFX_TEXT_ALIGN_CENTER, ascii_30, false, 0);
    gfx_label_set_text(alarm_ring_time_, "00:00");

    // Big red "停止" pill near the bottom — covers most of the lower disc so
    // it's almost impossible to miss-tap.
    gfx_obj_align(alarm_ring_stop_btn_, GFX_ALIGN_CENTER, 0, 80);
    StyleLabel(alarm_ring_stop_btn_, 200, kFont20LineH + 24,
               kColTextPri, GFX_TEXT_ALIGN_CENTER, cjk_font, true, kColDanger);
    gfx_label_set_text(alarm_ring_stop_btn_, Lang::Strings::UI_STOP);

    gfx_obj_set_visible(alarm_ring_bg_,       false);
    gfx_obj_set_visible(alarm_ring_title_,    false);
    gfx_obj_set_visible(alarm_ring_time_,     false);
    gfx_obj_set_visible(alarm_ring_stop_btn_, false);

    emote_unlock(emote_handle_);
}

void EmoteDisplay::ShowAlarmRingingOverlay(const AlarmItem& alarm)
{
    BuildAlarmRingingUi();
    if (!emote_handle_ || alarm_ring_bg_ == nullptr || alarm_ring_title_ == nullptr ||
        alarm_ring_time_ == nullptr || alarm_ring_stop_btn_ == nullptr) {
        return;
    }

    ringing_alarm_ = alarm;
    alarm_ringing_ = true;
    ringing_elapsed_sec_ = 0;
    alarm_prev_output_volume_ = -1;

    // Drop any leftover prompt/TTS Opus packets before the alarm starts. The
    // embedded alarm clip below writes PCM directly to the codec, so ringing
    // does not need AudioService's decode/playback queues.
    Application::GetInstance().GetAudioService().ResetDecoder();

    if (emote_lock(emote_handle_) == ESP_OK) {
        char hhmm[8];
        std::snprintf(hhmm, sizeof(hhmm), "%02u:%02u", alarm.hour, alarm.minute);
        gfx_label_set_text(alarm_ring_time_, hhmm);

        SuppressDefaultEmoteUiUnderLock();

        gfx_obj_set_visible(alarm_ring_bg_,       true);
        gfx_obj_set_visible(alarm_ring_title_,    true);
        gfx_obj_set_visible(alarm_ring_time_,     true);
        gfx_obj_set_visible(alarm_ring_stop_btn_, true);

        // Hide other clock UI underneath while still holding the GFX lock.
        SetClockUiVisible(false);
        SetClockCreateUiVisible(false);

        if (gfx_core_handle_) {
            gfx_emote_raise_child(gfx_core_handle_, alarm_ring_bg_);
            gfx_emote_raise_child(gfx_core_handle_, alarm_ring_title_);
            gfx_emote_raise_child(gfx_core_handle_, alarm_ring_time_);
            gfx_emote_raise_child(gfx_core_handle_, alarm_ring_stop_btn_);
        }
        emote_notify_all_refresh(emote_handle_);
        emote_unlock(emote_handle_);
    }

    // First bell: keep alarm audio out of the OGG/Opus decode path. Recent
    // crash logs point at OpusCodecTask() heap allocation when the alarm fires.
    Application::GetInstance().Schedule([this]() {
        if (!alarm_ringing_) {
            return;
        }
        // Force the speaker volume to maximum so the alarm is unmissable —
        // if the user previously turned it down to 0/low it would otherwise
        // play silently. Also log the resolved level so we can verify in
        // the serial monitor.
        auto* codec = Board::GetInstance().GetAudioCodec();
        if (codec != nullptr) {
            if (alarm_prev_output_volume_ < 0) {
                alarm_prev_output_volume_ = codec->output_volume();
            }
            ESP_LOGI("Clock", "RingingFirstBell: pre-alarm volume=%d → forcing 100",
                     alarm_prev_output_volume_);
            codec->SetOutputVolume(100);
        }
        ESP_LOGI("Clock", "RingingFirstBell: scheduled lambda running");
        PlayAlarmClipDirect();
    });

    if (alarm_ringing_timer_ == nullptr) {
        const esp_timer_create_args_t args = {
            .callback = &EmoteDisplay::OnRingingTick,
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "alarm_ring",
            .skip_unhandled_events = true,
        };
        if (esp_timer_create(&args, &alarm_ringing_timer_) != ESP_OK) {
            ESP_LOGE("Clock", "Failed to create ringing timer");
            alarm_ringing_timer_ = nullptr;
            return;
        }
    }
    esp_timer_stop(alarm_ringing_timer_);
    /* Repeat every kAlarmRingRepeatSec (>= alarm PCM duration) so clips do not overlap. */
    esp_timer_start_periodic(alarm_ringing_timer_,
                             static_cast<uint64_t>(kAlarmRingRepeatSec) * 1000ULL * 1000ULL);
}

void EmoteDisplay::RingingTick()
{
    if (!alarm_ringing_) return;
    ringing_elapsed_sec_ += kAlarmRingRepeatSec;
    if (ringing_elapsed_sec_ >= kRingingMaxSeconds) {
        Application::GetInstance().Schedule([this]() {
            DismissAlarmRinging();
        });
        return;
    }
    /* IMPORTANT: do not write I2S audio directly from this esp_timer callback.
     * Post a job to the application task so the timer service stays responsive. */
    ESP_LOGI("Clock", "RingingTick: queuing alarm PCM clip (elapsed=%d)",
             ringing_elapsed_sec_);
    Application::GetInstance().Schedule([this]() {
        if (!alarm_ringing_) {
            return;
        }
        ESP_LOGI("Clock", "RingingTick: lambda running on app task, playing alarm PCM clip");
        PlayAlarmClipDirect();
    });
}

void EmoteDisplay::DismissAlarmRinging()
{
    if (!alarm_ringing_) return;
    ESP_LOGI("Clock", "DismissAlarmRinging: stop timer + clear audio queues");
    alarm_ringing_ = false;
    if (alarm_ringing_timer_) {
        esp_timer_stop(alarm_ringing_timer_);
    }

    // Stop audio: clear any queued packets/tasks and hard-mute the codec.
    // With a ~1s alarm clip, this is sufficient and does not affect later chat audio.
    Application::GetInstance().GetAudioService().ResetDecoder();
    if (auto* codec = Board::GetInstance().GetAudioCodec(); codec != nullptr) {
        codec->EnableOutput(false);
        // Restore user volume (SetOutputVolume persists to NVS, so we must put it back).
        if (alarm_prev_output_volume_ >= 0) {
            codec->SetOutputVolume(alarm_prev_output_volume_);
            alarm_prev_output_volume_ = -1;
        }
    }

    if (emote_handle_ && emote_lock(emote_handle_) == ESP_OK) {
        if (alarm_ring_bg_)       gfx_obj_set_visible(alarm_ring_bg_,       false);
        if (alarm_ring_title_)    gfx_obj_set_visible(alarm_ring_title_,    false);
        if (alarm_ring_time_)     gfx_obj_set_visible(alarm_ring_time_,     false);
        if (alarm_ring_stop_btn_) gfx_obj_set_visible(alarm_ring_stop_btn_, false);

        // Restore whichever clock page was showing before the alarm fired.
        if (clock_page_visible_) {
            SetClockUiVisible(true);
            SetClockCreateUiVisible(clock_create_visible_);
        }
        emote_notify_all_refresh(emote_handle_);
        emote_unlock(emote_handle_);
    }
    ESP_LOGI("Clock", "DismissAlarmRinging: done");
}

bool EmoteDisplay::TryDismissAlarmFromHeadTouch()
{
    if (!alarm_ringing_) {
        return false;
    }
    ESP_LOGI("Clock", "Head touch: dismiss ringing");
    DismissAlarmRinging();
    return true;
}

bool EmoteDisplay::IsYInClockPickerBand(int y) const
{
    return y >= kPickerCenterY - 110 && y <= kPickerCenterY + 110;
}

void EmoteDisplay::ApplyClockPickerStepDelta(int step_count)
{
    if (step_count == 0) return;
    if (clock_picker_focus_col_ == 0) {
        int nh = clock_picker_hour_ + step_count;
        nh %= 24;
        if (nh < 0) nh += 24;
        clock_picker_hour_ = nh;
    } else {
        int nm = clock_picker_minute_ + step_count;
        nm %= 60;
        if (nm < 0) nm += 60;
        clock_picker_minute_ = nm;
    }
}

void EmoteDisplay::HandleClockPickerFingerUp()
{
    clock_picker_drag_last_y_ = -1;
    clock_picker_drag_acc_ = 0;
}

void EmoteDisplay::HandleClockPickerFingerDown(int x, int y)
{
    (void)x;
    if (!clock_page_visible_) return;
    clock_picker_drag_made_change_ = false;
    if (!clock_create_visible_ || !IsYInClockPickerBand(y)) {
        HandleClockPickerFingerUp();
        return;
    }
    clock_picker_drag_last_y_ = y;
    clock_picker_drag_acc_ = 0;
}

bool EmoteDisplay::HandleClockPickerFingerMove(int x, int y)
{
    (void)x;
    if (!clock_page_visible_ || !clock_create_visible_ || !emote_handle_) return false;
    if (!IsYInClockPickerBand(y)) {
        clock_picker_drag_last_y_ = -1;
        clock_picker_drag_acc_ = 0;
        return false;
    }
    if (clock_picker_drag_last_y_ < 0) {
        clock_picker_drag_last_y_ = y;
        return true;
    }
    const int dy = y - clock_picker_drag_last_y_;
    clock_picker_drag_last_y_ = y;
    clock_picker_drag_acc_ += dy;

    const int px_per_step =
        (clock_picker_focus_col_ == 0) ? kPickerRowStep : kPickerMinuteSwipePxPerStep;

    bool changed = false;
    while (clock_picker_drag_acc_ <= -px_per_step) {
        ApplyClockPickerStepDelta(1);
        clock_picker_drag_acc_ += px_per_step;
        changed = true;
    }
    while (clock_picker_drag_acc_ >= px_per_step) {
        ApplyClockPickerStepDelta(-1);
        clock_picker_drag_acc_ -= px_per_step;
        changed = true;
    }
    if (changed) {
        clock_picker_drag_made_change_ = true;
        if (emote_lock(emote_handle_) == ESP_OK) {
            UpdateClockCreateUi();
            emote_notify_all_refresh(emote_handle_);
            emote_unlock(emote_handle_);
        }
    }
    return true;
}

bool EmoteDisplay::HandleClockTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey)
{
    // The ringing overlay floats above EVERYTHING (including the chat / main
    // screen) so consume the tap before we even check clock_page_visible_.
    if (alarm_ringing_) {
        ESP_LOGI("Clock", "Stop pressed: dismiss ringing (sx=%d,sy=%d ex=%d,ey=%d sdx=%d,sdy=%d)",
                 sx, sy, ex, ey, sdx, sdy);
        DismissAlarmRinging();
        return true;
    }

    if (!clock_page_visible_ || !emote_handle_) {
        return false;
    }

    const int tx = (ex >= 0) ? ex : sx;
    const int ty = (ey >= 0) ? ey : sy;
    if (tx < 0 || ty < 0) {
        return false;
    }

    const int adx = sdx >= 0 ? sdx : -sdx;
    const int ady = sdy >= 0 ? sdy : -sdy;
    const bool vertical_swipe = (ady >= 10) && (ady > adx);

    if (emote_lock(emote_handle_) != ESP_OK) {
        // If the gfx lock is contended (e.g. wake word AFE / render flush), avoid "dead" taps.
        // Best-effort: schedule a main-thread return so user can always exit the page.
        ESP_LOGW("Clock", "emote_lock busy, schedule exit (x=%d y=%d)", tx, ty);
        ScheduleReturnToMainMenu();
        return true;
    }

    // List-page back-button hit area (the BIG pill at the top).
    if (!clock_create_visible_ &&
        ty >= kBackBtnTopY - 6 && ty <= kBackBtnTopY + kBackBtnH + 10 &&
        ady < 30) {
        emote_unlock(emote_handle_);
        ReturnToMainMenu();
        return true;
    }

    // "+ 新建闹钟" CTA at the bottom of the list page.
    if (!clock_create_visible_ &&
        ty >= height_ - kAddBtnBottomOfs - kAddBtnH - 10 &&
        ty <= height_ - 4 && ady < 30) {
        clock_create_visible_ = true;
        clock_edit_mode_ = false;
        clock_edit_index_ = -1;
        clock_picker_focus_col_ = 0;
        if (clock_picker_weekday_mask_ == 0) {
            clock_picker_weekday_mask_ = WeekdayMaskSingle(clock_picker_weekday_);
        }
        SetClockCreateUiVisible(true);
        SetClockUiVisible(true);
        UpdateClockCreateUi();
        emote_notify_all_refresh(emote_handle_);
        emote_unlock(emote_handle_);
        return true;
    }

    if (clock_create_visible_) {
        const bool skip_picker_release_inertia = clock_picker_drag_made_change_;
        clock_picker_drag_made_change_ = false;
        HandleClockPickerFingerUp();

        // Bottom buttons row. Hit-zone is generous vertically (±26px around
        // center y), and horizontally we partition x into thirds.
        if (ty >= kBottomBtnCenterY - 26 && ty <= kBottomBtnCenterY + 26 &&
            ady < 30) {
            const int third = width_ / 3;
            if (tx < third) {
                clock_create_visible_ = false;
                clock_edit_mode_ = false;
                clock_edit_index_ = -1;
                SetClockCreateUiVisible(false);
                SetClockUiVisible(true);
                UpdateClockListUi();
                emote_notify_all_refresh(emote_handle_);
                emote_unlock(emote_handle_);
                return true;
            }
            if (tx >= 2 * third) {
                AddAlarmFromSelection();
                clock_create_visible_ = false;
                clock_edit_mode_ = false;
                clock_edit_index_ = -1;
                SetClockCreateUiVisible(false);
                SetClockUiVisible(true);
                UpdateClockListUi();
                emote_notify_all_refresh(emote_handle_);
                emote_unlock(emote_handle_);
                return true;
            }
            if (clock_edit_mode_ && clock_edit_index_ >= 0 &&
                static_cast<size_t>(clock_edit_index_) < alarms_.size()) {
                alarms_.erase(alarms_.begin() + clock_edit_index_);
                alarm_last_fired_keys_.assign(alarms_.size(), -1);
                SaveAlarmsToNvs();
            }
            clock_create_visible_ = false;
            clock_edit_mode_ = false;
            clock_edit_index_ = -1;
            SetClockCreateUiVisible(false);
            SetClockUiVisible(true);
            UpdateClockListUi();
            emote_notify_all_refresh(emote_handle_);
            emote_unlock(emote_handle_);
            return true;
        }

        // Weekday toggle row (y center 102, height 44; pad ±8).
        if (ty >= kWeekdayCenterY - kWeekdayBtnH / 2 - 8 &&
            ty <= kWeekdayCenterY + kWeekdayBtnH / 2 + 8 &&
            !vertical_swipe) {
            const int wd_left_x = width_ / 2 - kWeekdayRowWidth / 2; // 40
            const int idx = (tx - wd_left_x) / kWeekdayBtnW;
            if (idx >= 0 && idx < 7) {
                clock_picker_weekday_mask_ ^= static_cast<uint8_t>(1u << idx);
                clock_picker_weekday_ = idx;
                UpdateClockCreateUi();
                emote_notify_all_refresh(emote_handle_);
            }
            emote_unlock(emote_handle_);
            return true;
        }

        // Picker tap → focus column.
        if (!vertical_swipe &&
            ty >= kPickerCenterY - 90 && ty <= kPickerCenterY + 90) {
            clock_picker_focus_col_ = (tx < width_ / 2) ? 0 : 1;
            UpdateClockCreateUi();
            emote_notify_all_refresh(emote_handle_);
            emote_unlock(emote_handle_);
            return true;
        }

        // Vertical swipe inside the picker area → step focused column.
        // 像素/步：「时」列用 kPickerRowStep（与原逻辑一致）；「分」列用 kPickerMinuteSwipePxPerStep。
        // 按住拖动由 HandleClockPickerFingerMove 按当前列使用相同阈值；抬手时若已在拖动中改过值则不再叠加 sdy。
        if (vertical_swipe &&
            ty >= kPickerCenterY - 110 && ty <= kPickerCenterY + 110) {
            if (!skip_picker_release_inertia) {
                const int px_per_step =
                    (clock_picker_focus_col_ == 0) ? kPickerRowStep : kPickerMinuteSwipePxPerStep;
                int step_count = -sdy / px_per_step;
                if (step_count == 0) {
                    step_count = (sdy <= 0) ? 1 : -1;
                }
                ApplyClockPickerStepDelta(step_count);
            }
            UpdateClockCreateUi();
            emote_notify_all_refresh(emote_handle_);
            emote_unlock(emote_handle_);
            return true;
        }

        emote_unlock(emote_handle_);
        return true;
    }

    // ===== List page =====

    // Vertical swipe over the list area → scroll the alarm list.
    const int list_top_pad   = kListTopY - 16;
    const int list_bot_pad   = kListRowMaxBot + 16;
    const int total_alarms   = static_cast<int>(alarms_.size());
    const int max_scroll     = std::max(0, total_alarms - static_cast<int>(kClockListRows));
    if (vertical_swipe && total_alarms > static_cast<int>(kClockListRows) &&
        ty >= list_top_pad && ty <= list_bot_pad) {
        // Each row stride of finger travel scrolls one row, with a minimum of
        // 1 row per qualifying swipe so a quick flick still moves something.
        int rows = -sdy / kListRowStride; // sdy<0 ⇒ swipe up ⇒ scroll down
        if (rows == 0) rows = (sdy < 0) ? 1 : -1;
        const int new_scroll = std::max(0, std::min(max_scroll, clock_list_scroll_ + rows));
        if (new_scroll != clock_list_scroll_) {
            clock_list_scroll_ = new_scroll;
            UpdateClockListUi();
            emote_notify_all_refresh(emote_handle_);
        }
        emote_unlock(emote_handle_);
        return true;
    }

    // Tap a row → enter edit mode for the underlying alarm.
    for (size_t i = 0; i < kClockListRows; ++i) {
        const int data_idx = clock_list_scroll_ + static_cast<int>(i);
        if (data_idx >= total_alarms) break;
        const int cy = kListTopY + static_cast<int>(i) * kListRowStride + kListRowH / 2;
        if (HitRect(tx, ty, width_ / 2, cy, width_ - 24, kListRowStride)) {
            const auto& a = alarms_[static_cast<size_t>(data_idx)];
            clock_picker_weekday_mask_ = a.weekday_mask;
            for (int b = 0; b < 7; ++b) {
                if (a.weekday_mask & (1u << b)) { clock_picker_weekday_ = b; break; }
            }
            clock_picker_hour_      = a.hour;
            clock_picker_minute_    = a.minute;
            clock_edit_mode_        = true;
            clock_edit_index_       = data_idx;
            clock_picker_focus_col_ = 0;
            clock_create_visible_   = true;
            SetClockCreateUiVisible(true);
            SetClockUiVisible(true);
            UpdateClockCreateUi();
            emote_notify_all_refresh(emote_handle_);
            emote_unlock(emote_handle_);
            return true;
        }
    }

    emote_unlock(emote_handle_);
    return true;
}

} // namespace emote
