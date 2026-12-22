#include "emote_display.h"
#include "emote_subtitle_util.h"

// Standard C++ headers
#include <cstring>
#include <array>
#include <memory>
#include <unordered_map>
#include <tuple>
#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <string>

// Standard C headers
#include <sys/time.h>
#include <time.h>

// ESP-IDF headers
#include <esp_log.h>
#include <esp_err.h>
#include <esp_heap_caps.h>
#include <esp_lcd_panel_io.h>
#include <esp_timer.h>
#include <sdkconfig.h>

// FreeRTOS headers
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

// Project headers
#include "application.h"
#include "dictation_forward.h"
#include "assets/lang_config.h"
#include "assets.h"
#include "audio/audio_service.h"
#include "board.h"
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
#include "boards/common/dual_network_board.h"
#endif
#include "expression_emote.h"
#include "expression_emote/emote_assets.h"
#include "core/gfx_core.h"
#include "core/gfx_obj.h"
#include "widget/gfx_anim.h"
#include "widget/gfx_qrcode.h"
#include "settings.h"
#include "lvgl_display/gif/gifdec.h"

#include <font_awesome.h>
#include <lvgl.h>

// ASCII bar uses builtin basic font — SPIFFS CJK font may omit '#'/'-', and bar label
// height must be >= font line_height or gfx skips drawing when vertically centered.
LV_FONT_DECLARE(font_puhui_basic_20_4);
LV_FONT_DECLARE(font_puhui_basic_30_4);
LV_FONT_DECLARE(font_power_overlay_cn_28);
LV_FONT_DECLARE(font_awesome_20_4);
LV_FONT_DECLARE(font_awesome_30_4);

// ============================================================================
// Constants and Type Definitions
// ============================================================================

static const char* TAG = "EmoteDisplay";

namespace {
constexpr size_t kRingIconCount = 9;
constexpr int kRingOuterDiameter = 360;//外圆直径
constexpr int kRingInnerDiameter = 220;//内圆直径
// 图标中心位于内外环中线半径：(R_outer + R_inner) / 2，R 为半径故用直径之和 /4
constexpr int kRingIconRadius = (kRingOuterDiameter + kRingInnerDiameter) / 4 + 4;
/** Icons at these indices sit slightly closer to the ring center (away from outer bezel). */
constexpr int kRingIconRadiusInsetPx = 14;
constexpr int kRingIconDrawSize = 42;
    constexpr uint32_t kRingBaseColor = 0x616161;
    constexpr uint32_t kRingPressedColor = 0x00BFFF;
constexpr size_t kRingVisibleIconCount = 9;
constexpr std::array<const char*, kRingIconCount> kRingIconNames = {
    "clock",
    "picture",
    "hourglass",
    "music",
    "openclaw",
    "settings",
    "qin3",
    "home",
    "telnet",
};

static bool IsChineseLocale()
{
    const char* code = Lang::GetCode();
    return code != nullptr && std::strcmp(code, "zh-CN") == 0;
}

static bool IsLowBatteryPowerText(const char* text)
{
    if (text == nullptr || text[0] == '\0') {
        return false;
    }
    return std::strcmp(text, Lang::Strings::BATTERY_LOW_SHUTDOWN) == 0 ||
           std::strstr(text, "低电量") != nullptr ||
           std::strstr(text, "Low battery") != nullptr ||
           std::strstr(text, "Низ") != nullptr;
}

static const char* FontSafePowerOverlayTitle(const char* message)
{
    const bool low_battery = IsLowBatteryPowerText(message);
    if (IsChineseLocale()) {
        return low_battery ? "低电量\n设备即将关机" : "设备即将关机";
    }
    return low_battery ? "Low battery\nShutting down" : "Shutting down";
}

static int RingIconPlaceRadiusPx(const size_t index)
{
    switch (index) {
        case 0:  // clock
        case 1:  // picture
        case 2:  // hourglass
        case 8:  // telnet
            return std::max(kRingInnerDiameter / 2 + kRingIconDrawSize / 2 + 16,
                            kRingIconRadius - kRingIconRadiusInsetPx);
        default:
            return kRingIconRadius;
    }
}

static uint16_t BlendRgb565(uint16_t fg, uint16_t bg, float t)
{
    t = std::max(0.0f, std::min(1.0f, t));
    const float inv = 1.0f - t;
    const int r = static_cast<int>(((fg >> 11) & 0x1F) * t + ((bg >> 11) & 0x1F) * inv);
    const int g = static_cast<int>(((fg >> 5) & 0x3F) * t + ((bg >> 5) & 0x3F) * inv);
    const int b = static_cast<int>((fg & 0x1F) * t + (bg & 0x1F) * inv);
    return static_cast<uint16_t>(((r & 0x1F) << 11) | ((g & 0x3F) << 5) | (b & 0x1F));
}

// Intimacy page layout — title / back / three metric rows (icon + % + bar) / meta.
constexpr int kIntimacyTitleTopY = 18;
constexpr int kIntimacyBackBtnTopY = 58;
constexpr int kIntimacyBackBtnW = 188;
constexpr int kIntimacyBackBtnH = 37;
constexpr int kPetMetricStartY = 98;
constexpr int kPetMetricRowH = 64;
constexpr int kPetIconSize = 33;
/** Horizontal gap between icon right edge and title label (avoid glyph overlap on round LCD). */
constexpr int kPetIconTitleGap = 22;
/** Horizontal inset from round bezel — larger => content pulled toward center. */
constexpr int kPetPageHInset = 48;
constexpr int kPetIconPadX = kPetPageHInset;
constexpr int kIntimacyHintTopY = 298;
constexpr int kIntimacyHintH = 22;
constexpr int kIntimacyDeviceTopY = 316;
constexpr int kIntimacyDeviceH = 20;

constexpr std::array<const char*, 3> kPetIconAssetNames = {"eat", "emotion", "power"};
const char* PetRowTitle(int index)
{
    static const char* const kTitles[3] = {
        Lang::Strings::PET_ROW_INTIMACY,
        Lang::Strings::PET_ROW_MOOD,
        Lang::Strings::PET_ROW_VITALITY,
    };
    if (index < 0 || index >= 3) {
        return "";
    }
    return kTitles[index];
}

bool ContainsCjkCodepoint(const std::string& text)
{
    for (size_t i = 0; i < text.size();) {
        const uint8_t c = static_cast<uint8_t>(text[i]);
        uint32_t cp = 0;
        size_t n = 0;
        if (c < 0x80) {
            cp = c;
            n = 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < text.size()) {
            cp = ((c & 0x1F) << 6) | (static_cast<uint8_t>(text[i + 1]) & 0x3F);
            n = 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < text.size()) {
            cp = ((c & 0x0F) << 12) | ((static_cast<uint8_t>(text[i + 1]) & 0x3F) << 6) |
                 (static_cast<uint8_t>(text[i + 2]) & 0x3F);
            n = 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < text.size()) {
            cp = ((c & 0x07) << 18) | ((static_cast<uint8_t>(text[i + 1]) & 0x3F) << 12) |
                 ((static_cast<uint8_t>(text[i + 2]) & 0x3F) << 6) |
                 (static_cast<uint8_t>(text[i + 3]) & 0x3F);
            n = 4;
        } else {
            ++i;
            continue;
        }
        if ((cp >= 0x3400 && cp <= 0x9FFF) || (cp >= 0xF900 && cp <= 0xFAFF)) {
            return true;
        }
        i += n;
    }
    return false;
}

const char* TranslatePetTier(const std::string& tier)
{
    if (tier.empty()) {
        return "";
    }

    struct TierMap {
        const char* raw;
        const char* const* translated;
    };
    static const TierMap kTierMap[] = {
        {"陌生", &Lang::Strings::PET_TIER_STRANGER},
        {"认识", &Lang::Strings::PET_TIER_ACQUAINTED},
        {"熟悉", &Lang::Strings::PET_TIER_FAMILIAR},
        {"亲密", &Lang::Strings::PET_TIER_CLOSE},
        {"羁绊", &Lang::Strings::PET_TIER_BOND},
        {"平静", &Lang::Strings::PET_TIER_CALM},
        {"开心", &Lang::Strings::PET_TIER_HAPPY},
        {"高兴", &Lang::Strings::PET_TIER_HAPPY},
        {"愉快", &Lang::Strings::PET_TIER_JOYFUL},
        {"兴奋", &Lang::Strings::PET_TIER_EXCITED},
        {"难过", &Lang::Strings::PET_TIER_SAD},
        {"低落", &Lang::Strings::PET_TIER_LOW},
        {"焦虑", &Lang::Strings::PET_TIER_ANXIOUS},
        {"生气", &Lang::Strings::PET_TIER_ANGRY},
        {"疲惫", &Lang::Strings::PET_TIER_TIRED},
    };
    for (const auto& item : kTierMap) {
        if (tier == item.raw) {
            return (item.translated != nullptr && *item.translated != nullptr) ? *item.translated : item.raw;
        }
    }
    if (!IsChineseLocale() && ContainsCjkCodepoint(tier)) {
        return Lang::Strings::PET_TIER_UNKNOWN;
    }
    return tier.c_str();
}
/** Y offset from row base to bar top — must be >= icon height so the strip sits below the icon. */
constexpr int kPetBarTopOfs = kPetIconSize + 8;
constexpr int kPetBarH       = 6;
constexpr int kPetBarSubGap  = 3;
constexpr uint32_t kPetBarTrackBg = 0x2A3142;
constexpr uint32_t kPetBarFillBg = 0x3DC9F0;

/** Solid-color strip using label background (same fg/bg rgb avoids glyph fringe). */
static void StylePetMetricBarStrip(gfx_obj_t* obj, int w, int h, uint32_t rgb, const void* font)
{
    if (!obj || !font) {
        return;
    }
    gfx_obj_set_size(obj, static_cast<uint16_t>(w), static_cast<uint16_t>(h));
    gfx_label_set_long_mode(obj, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(obj, GFX_TEXT_ALIGN_LEFT);
    gfx_label_set_vertical_align(obj, 1);
    gfx_label_set_color(obj, GFX_COLOR_HEX(rgb));
    gfx_label_set_font(obj, const_cast<void*>(font));
    gfx_label_set_text(obj, " ");
    gfx_label_set_bg_color(obj, GFX_COLOR_HEX(rgb));
    gfx_label_set_bg_enable(obj, true);
}

static void UpdatePetMetricBarFill(gfx_obj_t* fill_obj, int pct, int bar_w, int bar_h)
{
    if (!fill_obj || bar_w <= 0) {
        return;
    }
    pct = std::max(0, std::min(100, pct));
    int w = (pct * bar_w) / 100;
    if (pct > 0 && w < 2) {
        w = 2;
    }
    gfx_obj_set_size(fill_obj, static_cast<uint16_t>(std::max(0, w)), static_cast<uint16_t>(bar_h));
}

// 与 360_360/layout.json 中 battery_full_icon 一致（TOP_RIGHT x=-62 y=35，32×32）
constexpr int kBatIconAlignX = -75;
constexpr int kBatIconAlignY = 35;
constexpr int kBatIconSlotSize = 32;
constexpr int kBatFrameW = 20;
constexpr int kBatFrameH = 14;
constexpr int kBatFrameAlignX = kBatIconAlignX + (kBatIconSlotSize - kBatFrameW) / 2 ;
constexpr int kBatFrameAlignY = kBatIconAlignY + (kBatIconSlotSize - kBatFrameH) / 2;
constexpr int kBatInset = 1;
constexpr int kBatInnerW = kBatFrameW - 2 * kBatInset;
constexpr int kBatInnerH = kBatFrameH - 2 * kBatInset;
/** 黑框内按电量百分比显示白色填充条 */
constexpr bool kShowBatteryLevelFill = true;
constexpr int kNetIconAlignX = -100;
constexpr int kNetIconAlignY = 37;
constexpr int kNetIconW = 34;
constexpr int kNetIconH = 30;
constexpr int kNet4gLabelAlignX = -126;
constexpr int kNet4gLabelAlignY = 39;
constexpr int kNet4gLabelW = 30;
constexpr int kNet4gLabelH = 20;

constexpr uint32_t kBootAnimationDurationMs = 2500;
constexpr uint32_t kBootLastFrameHoldMs = 1000;

static uint16_t Rgb888ToPanelRgb565(uint8_t r, uint8_t g, uint8_t b)
{
    const uint16_t rgb565 = static_cast<uint16_t>(((r & 0xF8) << 8) |
                                                 ((g & 0xFC) << 3) |
                                                 ((b & 0xF8) >> 3));
    return __builtin_bswap16(rgb565);
}

static void ConvertGifCanvasRowsToPanelRgb565(const gd_GIF* gif, uint16_t* out, int start_y, int rows)
{
    if (!gif || !gif->canvas || !out) {
        return;
    }
    const int width = gif->width;
    const int end_y = std::min<int>(gif->height, start_y + rows);
    int out_index = 0;
    for (int y = start_y; y < end_y; ++y) {
        const int src_row = y * width;
        for (int x = 0; x < width; ++x) {
            const uint8_t* px = &gif->canvas[(src_row + x) * 4];
        const uint8_t alpha = px[3];
            out[out_index++] = alpha == 0 ? Rgb888ToPanelRgb565(0, 0, 0)
                                          : Rgb888ToPanelRgb565(px[2], px[1], px[0]);
        }
    }
}

static void BatteryLevelFillTopLeft(int screen_w, int* out_x, int* out_y)
{
    // 与黑框 gfx_obj_align(TOP_RIGHT, kBatFrameAlignX, …) 的左缘一致，再内缩 kBatInset
    *out_x = screen_w - kBatFrameW + kBatFrameAlignX + kBatInset;
    *out_y = kBatFrameAlignY + kBatInset;
}

static void RaiseBatteryLevelGfxObjs(gfx_handle_t gfx, gfx_obj_t* frame, gfx_obj_t* fill)
{
    if (!gfx || !frame) {
        return;
    }
    gfx_emote_raise_child(gfx, frame);
    if (fill && kShowBatteryLevelFill) {
        gfx_emote_raise_child(gfx, fill);
    }
}

static bool TryLoadPetMetricIcon(emote_handle_t handle, gfx_obj_t* obj, const char* icon_name,
                                 void** cache_ptr, gfx_image_dsc_t* dsc)
{
    if (handle == nullptr || obj == nullptr || icon_name == nullptr || cache_ptr == nullptr || dsc == nullptr) {
        return false;
    }
    const esp_err_t ret = emote_set_custom_icon_image(handle, obj, icon_name, cache_ptr, dsc, true);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "TryLoadPetMetricIcon failed: %s (%s)", icon_name, esp_err_to_name(ret));
        return false;
    }
    return true;
}

static void StyleIntimacyLabel(gfx_obj_t* obj, int w, int h, uint32_t color,
                               gfx_text_align_t align, const void* font,
                               bool fill_bg, uint32_t bg_color)
{
    if (!obj) {
        return;
    }
    gfx_obj_set_size(obj, static_cast<uint16_t>(w), static_cast<uint16_t>(h));
    gfx_label_set_long_mode(obj, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(obj, align);
    gfx_label_set_vertical_align(obj, 1);
    gfx_label_set_color(obj, GFX_COLOR_HEX(color));
    gfx_label_set_font(obj, const_cast<void*>(font));
    if (fill_bg) {
        gfx_label_set_bg_color(obj, GFX_COLOR_HEX(bg_color));
        gfx_label_set_bg_enable(obj, true);
    } else {
        gfx_label_set_bg_enable(obj, false);
    }
}

/** 需要在屏幕居中状态条显示的网络/模组/错误类文案（含 Alert/SetStatus/SetChatMessage）。 */
static bool ShouldShowOnStartupLabel(const char* text)
{
    if (text == nullptr || text[0] == '\0') {
        return false;
    }
#define MATCH_STR(S) (std::strcmp(text, Lang::Strings::S) == 0)
    if (MATCH_STR(CONNECTING) || MATCH_STR(SCANNING_WIFI) || MATCH_STR(CHECKING_NEW_VERSION) ||
        MATCH_STR(LOADING_PROTOCOL) || MATCH_STR(REGISTERING_NETWORK) || MATCH_STR(DETECTING_MODULE) ||
        MATCH_STR(WIFI_CONFIG_MODE) || MATCH_STR(ENTERING_WIFI_CONFIG_MODE) || MATCH_STR(INITIALIZING) ||
        MATCH_STR(PLEASE_WAIT) || MATCH_STR(LOADING_ASSETS) || MATCH_STR(PIN_ERROR) || MATCH_STR(REG_ERROR) ||
        MATCH_STR(MODEM_INIT_ERROR) || MATCH_STR(SERVER_NOT_FOUND) || MATCH_STR(SERVER_NOT_CONNECTED) ||
        MATCH_STR(SERVER_TIMEOUT) || MATCH_STR(SERVER_ERROR) || MATCH_STR(DOWNLOAD_ASSETS_FAILED) ||
        MATCH_STR(UPGRADE_FAILED) || MATCH_STR(UPGRADING) || MATCH_STR(OTA_UPGRADE) || MATCH_STR(BATTERY_LOW) ||
        MATCH_STR(BATTERY_NEED_CHARGE) || MATCH_STR(BATTERY_BELOW_10_NEED_CHARGE) ||
        MATCH_STR(BATTERY_LOW_SHUTDOWN) || MATCH_STR(ACTIVATION)) {
        return true;
    }
#undef MATCH_STR
    if (std::strncmp(text, Lang::Strings::CONNECT_TO, std::strlen(Lang::Strings::CONNECT_TO)) == 0 ||
        std::strncmp(text, Lang::Strings::CONNECTED_TO, std::strlen(Lang::Strings::CONNECTED_TO)) == 0 ||
        std::strncmp(text, Lang::Strings::ACTIVATION, std::strlen(Lang::Strings::ACTIVATION)) == 0 ||
        std::strncmp(text, Lang::Strings::CONNECT_TO_HOTSPOT,
                     std::strlen(Lang::Strings::CONNECT_TO_HOTSPOT)) == 0 ||
        std::strncmp(text, Lang::Strings::CHECK_NEW_VERSION_FAILED,
                     std::strlen(Lang::Strings::CHECK_NEW_VERSION_FAILED)) == 0) {
        return true;
    }
    if (std::strstr(text, "失败") != nullptr || std::strstr(text, "错误") != nullptr ||
        std::strstr(text, "请插入") != nullptr || std::strstr(text, "无法") != nullptr ||
        std::strstr(text, "检查") != nullptr || std::strstr(text, "模组") != nullptr ||
        std::strstr(text, "开机") != nullptr ||
        std::strstr(text, "流量") != nullptr || std::strstr(text, "SIM") != nullptr ||
        std::strstr(text, "sim") != nullptr) {
        return true;
    }
    return false;
}

/** OTA 版本检查失败：手动断行，避免「将在 5」与「秒后重试」被自动换行拆开。 */
static std::string FormatOtaCheckFailedText(const std::string& text)
{
    const std::string code_marker = "code=";
    const size_t code_pos = text.find(code_marker);
    if (code_pos == std::string::npos) {
        return text;
    }

    std::string main_part = text.substr(0, code_pos);
    while (!main_part.empty()) {
        const unsigned char c = static_cast<unsigned char>(main_part.back());
        if (c == ' ' || c == ':') {
            main_part.pop_back();
            continue;
        }
        if (main_part.size() >= 3) {
            const std::string tail = main_part.substr(main_part.size() - 3);
            if (tail == "：" || tail == "，") {
                main_part.resize(main_part.size() - 3);
                continue;
            }
        }
        break;
    }

    std::string details = text.substr(code_pos);
    std::string result;

    size_t comma_pos = main_part.find('，');
    if (comma_pos == std::string::npos) {
        comma_pos = main_part.find(',');
    }
    if (comma_pos != std::string::npos && comma_pos + 1 < main_part.size()) {
        std::string line1 = main_part.substr(0, comma_pos);
        std::string line2 = main_part.substr(comma_pos + 1);
        const size_t start = line2.find_first_not_of(' ');
        if (start != std::string::npos) {
            line2 = line2.substr(start);
        }
        result = line1 + "\n" + line2;
    } else {
        result = main_part;
    }

    const std::string url_marker = ", url=";
    const size_t url_pos = details.find(url_marker);
    if (url_pos != std::string::npos) {
        result += "\n" + details.substr(0, url_pos);
        result += "\nurl=" + details.substr(url_pos + url_marker.size());
    } else {
        result += "\n" + details;
    }
    return result;
}

static std::string FormatStartupStatusText(const char* text)
{
    if (text == nullptr) {
        return "";
    }

    if (std::strstr(text, "code=") != nullptr && std::strstr(text, "url=") != nullptr) {
        return FormatOtaCheckFailedText(text);
    }

    const char* hotspot_prefix = Lang::Strings::CONNECT_TO_HOTSPOT;
    const size_t hotspot_prefix_len = std::strlen(hotspot_prefix);
    if (std::strncmp(text, hotspot_prefix, hotspot_prefix_len) != 0) {
        return text;
    }

    const std::string rest(text + hotspot_prefix_len);
    const std::string marker = Lang::Strings::ACCESS_VIA_BROWSER;
    const size_t marker_pos = rest.find(marker);
    if (marker_pos == std::string::npos) {
        return std::string(hotspot_prefix) + "\n" + rest;
    }

    const std::string ssid = rest.substr(0, marker_pos);
    const std::string url = rest.substr(marker_pos + marker.size());
    return std::string(hotspot_prefix) + "\n" + ssid + "\n" + Lang::Strings::ACCESS_VIA_BROWSER + url;
}

static bool HasBootAnimationAsset(emote_handle_t handle)
{
    if (handle == nullptr) {
        return false;
    }
    emoji_data_t* boot = nullptr;
    return emote_get_emoji_data_by_name(handle, "boot", &boot) == ESP_OK &&
           boot != nullptr && boot->data != nullptr && boot->size > 0;
}

// The panel path appears to interpret RGB as BGR; swap R/B once before RGB565 conversion.
constexpr uint32_t SwapRedBlue(uint32_t rgb)
{
    const uint32_t r = (rgb >> 16) & 0xFF;
    const uint32_t g = (rgb >> 8) & 0xFF;
    const uint32_t b = rgb & 0xFF;
    return (b << 16) | (g << 8) | r;
}

/**
 * Emote 在独立任务里持有 gfx 递归互斥锁；从其它任务调用 LVGL API 须 emote_lock。
 * 注意：不要在 main 任务里长时间持锁执行大量 lv_*（可能与 flush 路径形成死锁并触发 TWDT）。
 */
class EmoteLockGuard {
public:
    explicit EmoteLockGuard(emote_handle_t handle) : handle_(handle), locked_(false)
    {
        if (handle_ != nullptr && emote_lock(handle_) == ESP_OK) {
            locked_ = true;
        }
    }

    ~EmoteLockGuard()
    {
        if (locked_) {
            emote_unlock(handle_);
        }
    }

    bool ok() const { return locked_; }

    EmoteLockGuard(const EmoteLockGuard&) = delete;
    EmoteLockGuard& operator=(const EmoteLockGuard&) = delete;

private:
    emote_handle_t handle_;
    bool locked_;
};

/**
 * 获取 gfx 核心句柄（与 expression 组件 struct emote_s 头部布局一致，用于 gfx_timer_*）。
 * 若上游 emote_s 变更，此处需同步。
 */
gfx_handle_t EmoteExtractGfxCoreHandle(emote_handle_t emote)
{
    if (!emote) {
        return nullptr;
    }
    struct EmoteHandlePrefixMirror {
        bool is_initialized;
        gfx_handle_t gfx_emote_handle;
    };
    return reinterpret_cast<const EmoteHandlePrefixMirror*>(emote)->gfx_emote_handle;
}

void SetNamedObjVisible(emote_handle_t handle, const char* name, bool visible)
{
    if (handle == nullptr || name == nullptr) {
        return;
    }
    gfx_obj_t* obj = emote_get_obj_by_name(handle, name);
    if (obj != nullptr) {
        gfx_obj_set_visible(obj, visible);
    }
}

void HideAndStopNamedAnimObj(emote_handle_t handle, const char* name)
{
    if (handle == nullptr || name == nullptr) {
        return;
    }
    gfx_obj_t* obj = emote_get_obj_by_name(handle, name);
    if (obj == nullptr) {
        return;
    }
    gfx_anim_stop(obj);
    gfx_obj_set_visible(obj, false);
}

void ClearNamedLabelText(emote_handle_t handle, const char* name)
{
    if (handle == nullptr || name == nullptr) {
        return;
    }
    gfx_obj_t* obj = emote_get_obj_by_name(handle, name);
    if (obj != nullptr) {
        gfx_label_set_text(obj, "");
    }
}

} // namespace

// ============================================================================
// Helper Functions
// ============================================================================

static bool OnFlushIoReady(const esp_lcd_panel_io_handle_t panel_io,
    esp_lcd_panel_io_event_data_t* const edata, void* user_ctx)
{
    emote_handle_t handle = static_cast<emote_handle_t>(user_ctx);
    if (handle) {
        emote_notify_flush_finished(handle);
    }
    return true;
}

// Flush callback for emote
//
// IMPORTANT: when esp_lcd_panel_draw_bitmap fails (e.g. `spi transmit (queue)
// color failed` during memory pressure / BLE init), the underlying SPI driver
// will NOT invoke the on_color_trans_done callback. Without the trans-done
// callback the emote render task waits forever on emote_notify_flush_finished,
// keeps the gfx mutex held, and every later UI call (ShowQRCode, etc.)
// deadlocks on emote_lock.
//
// To break that deadlock we explicitly call emote_notify_flush_finished() when
// the draw_bitmap call fails, so the next frame can be scheduled. The pixels
// for this frame are lost (one bad frame), but the screen recovers on the next
// refresh instead of locking up.
static void OnFlushCallback(int x_start, int y_start, int x_end, int y_end, const void* data, emote_handle_t handle)
{
    esp_lcd_panel_handle_t panel = (esp_lcd_panel_handle_t)emote_get_user_data(handle);
    if (panel == nullptr) {
        if (handle) {
            emote_notify_flush_finished(handle);
        }
        return;
    }
    esp_err_t err = esp_lcd_panel_draw_bitmap(panel, x_start, y_start, x_end, y_end, data);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "draw_bitmap failed (%s) at [%d,%d]-[%d,%d]; force notify flush_finished to avoid deadlock",
                 esp_err_to_name(err), x_start, y_start, x_end, y_end);
        if (handle) {
            emote_notify_flush_finished(handle);
        }
    }
}

// ============================================================================
// Graphics Initialization Functions
// ============================================================================

static emote_handle_t InitializeEmote(const esp_lcd_panel_handle_t panel, const int width, const int height)
{
    if (!panel) {
        ESP_LOGE(TAG, "Invalid panel");
        return nullptr;
    }

    emote_config_t emote_cfg = {
        .flags = {
            .swap = true,
            /*
             * Single buffer + buff_dma: the flush region stays in internal
             * DMA-capable RAM (no per-flush heap_caps_malloc), but we avoid
             * the ~23KB cost of double_buffer × width*16 which leaves too
             * little internal RAM for Bluedroid GATT when a phone connects
             * (vQueueDelete crash in gatt_allocate_tcb_by_bdaddr).
             */
            .double_buffer = false,
            .buff_dma = true,
        },
        .gfx_emote = {
            .h_res = width,
            .v_res = height,
            .fps = 30,
        },
        .buffers = {
            /* 8 scanlines × 360px × 2B ≈ 5.8KB internal DMA (was 23KB). */
            .buf_pixels = static_cast<size_t>(width * 8),
        },
        .task = {
            .task_priority = 5,
            .task_stack = 6 * 1024,
            .task_affinity = 0,
            .task_stack_in_ext = false,
        },
        .flush_cb = OnFlushCallback,
        .user_data = (void*)panel,
    };

    emote_handle_t emote_handle = emote_init(&emote_cfg);
    if (!emote_handle) {
        ESP_LOGE(TAG, "Failed to initialize emote");
        return nullptr;
    }

    return emote_handle;
}

namespace emote {

// ============================================================================
// EmoteDisplay Class Implementation
// ============================================================================

void EmoteDisplay::ClearPanelResidualFrame()
{
    if (panel_ == nullptr || width_ <= 0 || height_ <= 0) {
        return;
    }

    constexpr int kClearRows = 16;
    const size_t pixels = static_cast<size_t>(width_) * kClearRows;
    auto* line = static_cast<uint16_t*>(
        heap_caps_calloc(pixels, sizeof(uint16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
    if (line == nullptr) {
        ESP_LOGW(TAG, "ClearPanelResidualFrame: no DMA memory for %u pixels", static_cast<unsigned>(pixels));
        return;
    }

    for (int y = 0; y < height_; y += kClearRows) {
        const int y2 = std::min(height_, y + kClearRows);
        esp_lcd_panel_draw_bitmap(panel_, 0, y, width_, y2, line);
    }
    heap_caps_free(line);
}

EmoteDisplay::EmoteDisplay(const esp_lcd_panel_handle_t panel, const esp_lcd_panel_io_handle_t panel_io,
                           const int width, const int height)
{
    panel_ = panel;
    width_ = width;
    height_ = height;
    ClearPanelResidualFrame();
    emote_handle_ = InitializeEmote(panel, width, height);
    gfx_core_handle_ = EmoteExtractGfxCoreHandle(emote_handle_);

    const esp_lcd_panel_io_callbacks_t cbs = {
        .on_color_trans_done = OnFlushIoReady,
    };
    esp_lcd_panel_io_register_event_callbacks(panel_io, &cbs, emote_handle_);

    const esp_timer_create_args_t timer_args = {
        .callback = &EmoteDisplay::OnMusicTick,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "music_tick",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &music_tick_timer_));

    const esp_timer_create_args_t music_ui_guard_args = {
        .callback = &EmoteDisplay::OnMusicUiGuardTick,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "music_ui_guard",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&music_ui_guard_args, &music_ui_guard_timer_));

    const esp_timer_create_args_t ring_anim_args = {
        .callback = &EmoteDisplay::OnRingAnimTick,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "ring_anim_tick",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&ring_anim_args, &ring_anim_timer_));

    const esp_timer_create_args_t music_notice_args = {
        .callback = &EmoteDisplay::OnMusicNoticeTimer,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "music_notice",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&music_notice_args, &music_notice_timer_));

    const esp_timer_create_args_t battery_warning_args = {
        .callback = &EmoteDisplay::OnBatteryWarningTimer,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "battery_warn",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&battery_warning_args, &battery_warning_timer_));

    const esp_timer_create_args_t notification_popup_args = {
        .callback = &EmoteDisplay::OnNotificationPopupTimer,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "notify_popup",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&notification_popup_args, &notification_popup_timer_));

    const esp_timer_create_args_t hourglass_args = {
        .callback = &EmoteDisplay::OnHourglassTick,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "hourglass",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&hourglass_args, &hourglass_timer_));

    const esp_timer_create_args_t settings_scroll_args = {
        .callback = &EmoteDisplay::OnSettingsScrollInertiaTick,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "settings_scroll",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&settings_scroll_args, &settings_scroll_timer_));

    const esp_timer_create_args_t settings_bt_scan_args = {
        .callback = &EmoteDisplay::OnSettingsBtScanTick,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "settings_bt_scan",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&settings_bt_scan_args, &settings_bluetooth_scan_timer_));

    if (emote_handle_ && emote_lock(emote_handle_) == ESP_OK) {
        BuildSuccessScreenUi();
        emote_unlock(emote_handle_);
    }
}

EmoteDisplay::~EmoteDisplay()
{
    if (music_tick_timer_) {
        esp_timer_stop(music_tick_timer_);
        esp_timer_delete(music_tick_timer_);
        music_tick_timer_ = nullptr;
    }
    if (music_ui_guard_timer_) {
        esp_timer_stop(music_ui_guard_timer_);
        esp_timer_delete(music_ui_guard_timer_);
        music_ui_guard_timer_ = nullptr;
    }
    if (music_notice_timer_) {
        esp_timer_stop(music_notice_timer_);
        esp_timer_delete(music_notice_timer_);
        music_notice_timer_ = nullptr;
    }
    if (battery_warning_timer_) {
        esp_timer_stop(battery_warning_timer_);
        esp_timer_delete(battery_warning_timer_);
        battery_warning_timer_ = nullptr;
    }
    if (notification_popup_timer_) {
        esp_timer_stop(notification_popup_timer_);
        esp_timer_delete(notification_popup_timer_);
        notification_popup_timer_ = nullptr;
    }
    if (ring_anim_timer_) {
        esp_timer_stop(ring_anim_timer_);
        esp_timer_delete(ring_anim_timer_);
        ring_anim_timer_ = nullptr;
    }
    if (hourglass_timer_) {
        esp_timer_stop(hourglass_timer_);
        esp_timer_delete(hourglass_timer_);
        hourglass_timer_ = nullptr;
    }
    if (settings_scroll_timer_) {
        esp_timer_stop(settings_scroll_timer_);
        esp_timer_delete(settings_scroll_timer_);
        settings_scroll_timer_ = nullptr;
    }
    if (settings_bluetooth_scan_timer_) {
        esp_timer_stop(settings_bluetooth_scan_timer_);
        esp_timer_delete(settings_bluetooth_scan_timer_);
        settings_bluetooth_scan_timer_ = nullptr;
    }
    for (size_t i = 0; i < picture_image_data_.size(); ++i) {
        if (picture_image_data_[i] != nullptr) {
            heap_caps_free(picture_image_data_[i]);
            picture_image_data_[i] = nullptr;
        }
        picture_image_data_size_[i] = 0;
    }
    StopAlarmTicker();
    if (alarm_ringing_timer_) {
        esp_timer_stop(alarm_ringing_timer_);
        esp_timer_delete(alarm_ringing_timer_);
        alarm_ringing_timer_ = nullptr;
    }
    if (music_ui_defer_timer_ && gfx_core_handle_ && emote_handle_) {
        EmoteLockGuard lk(emote_handle_);
        if (lk.ok()) {
            gfx_timer_delete(gfx_core_handle_, music_ui_defer_timer_);
            music_ui_defer_timer_ = nullptr;
        }
    }
    if (ring_menu_force_timer_ && gfx_core_handle_ && emote_handle_) {
        EmoteLockGuard lk(emote_handle_);
        if (lk.ok()) {
            gfx_timer_delete(gfx_core_handle_, ring_menu_force_timer_);
            ring_menu_force_timer_ = nullptr;
        }
    }
    if (emote_handle_) {
        emote_deinit(emote_handle_);
        emote_handle_ = nullptr;
    }
    gfx_core_handle_ = nullptr;
}

void EmoteDisplay::SetEmotion(const char* const emotion)
{
    ESP_LOGI(TAG, "SetEmotion: %s", emotion);
    if (!IsDefaultEmoteAllowed()) {
        SuppressDefaultEmoteUi();
        return;
    }
    if (emote_handle_ && emotion && strlen(emotion) > 0) {
        EmoteLockGuard lk(emote_handle_);
        if (!lk.ok()) {
            return;
        }
        const char* mapped = emotion;
        if (std::strcmp(emotion, "triangle_exclamation") == 0 ||
            std::strcmp(emotion, "circle_xmark") == 0 ||
            std::strcmp(emotion, "cloud_slash") == 0) {
            mapped = "sad";
        }
        emote_set_anim_emoji(emote_handle_, mapped);
    }
}

void EmoteDisplay::SetChatMessage(const char* const role, const char* const content)
{
    ESP_LOGI(TAG, "SetChatMessage: %s, %s", role, content);
    if (wifi_qr_page_visible_) {
        return;
    }
    if (role != nullptr && content != nullptr && std::strcmp(role, "system") == 0 &&
        ShouldShowOnStartupLabel(content)) {
        ShowStartupStatus(content);
        return;
    }
    if (role != nullptr && std::strcmp(role, "lyric") == 0) {
        // Online music lyrics belong only on the music page; suppress the
        // expression-page speech bubble while the music page is opening.
        ClearDefaultEmoteUiTransientText();
        return;
    }
    // 当音乐请求进行中（在线拉链接/缓冲下载）时，不要让设备“提前说话”，避免用户误解为失败/换歌。
    // 只有当真正开始播放（切到音乐页）或最终失败后，上层再统一播报即可。
    if (role != nullptr && std::strcmp(role, "assistant") == 0) {
        auto* music = Board::GetInstance().GetMusic();
        if (music != nullptr && (music->IsDownloading() || music->IsRequestingMusic())) {
            ESP_LOGI(TAG, "Suppress assistant chat while music requesting/downloading");
            return;
        }
    }
    if (emote_handle_ && content && strlen(content) > 0) {
        if (openclaw_page_visible_ && role && std::strcmp(role, "assistant") == 0) {
            if (emote_lock(emote_handle_) == ESP_OK) {
                openclaw_hint_text_ = SanitizeSubtitleForDisplay(content);
                const DeviceState st = Application::GetInstance().GetDeviceState();
                if (!openclaw_hint_text_.empty() &&
                    (st == kDeviceStateSpeaking || st == kDeviceStateConnecting)) {
                    gfx_label_set_text(openclaw_hint_, openclaw_hint_text_.c_str());
                    gfx_label_set_color(openclaw_hint_, GFX_COLOR_HEX(0xFFFFFF));
                    gfx_obj_set_visible(openclaw_hint_, true);
                }
                emote_notify_all_refresh(emote_handle_);
                emote_unlock(emote_handle_);
            }
            return;
        }
    }
    if (!IsDefaultEmoteAllowed()) {
        SuppressDefaultEmoteUi();
        return;
    }
    if (emote_handle_) {
        EmoteLockGuard lk(emote_handle_);
        if (!lk.ok()) {
            return;
        }
        if (!content || strlen(content) == 0) {
            ClearNamedLabelText(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL);
            ClearNamedLabelText(emote_handle_, EMT_DEF_ELEM_DEFAULT_LABEL);
            return;
        }
        if (strlen(content) > 0) {
            if (role != nullptr && (std::strcmp(role, "system") == 0) && std::strstr(content, "xiaozhi.me")) {
                size_t len = strlen(content);
                char* new_content = new char[len + 1];
                strcpy(new_content, content);
                std::replace(new_content, new_content + len, static_cast<char>(0x0A), static_cast<char>(0x20));
                emote_set_event_msg(emote_handle_, EMOTE_MGR_EVT_SYS, new_content);
                delete[] new_content;
            } else if (role != nullptr && std::strcmp(role, "user") == 0) {
                emote_set_event_msg(emote_handle_, EMOTE_MGR_EVT_SYS, content);
            } else {
                emote_set_event_msg(emote_handle_, EMOTE_MGR_EVT_SPEAK, content);
            }
            ReclaimNetworkStatusSlot(false);
        }
    }
}

void EmoteDisplay::SetStatus(const char* const status)
{
    ESP_LOGI(TAG, "SetStatus: %s", status);
    if (status != nullptr && std::strcmp(status, Lang::Strings::LISTENING) == 0 &&
        Application::GetInstance().GetDeviceState() != kDeviceStateListening) {
        ESP_LOGW(TAG, "SetStatus listening ignored while state=%s",
                 DeviceStateMachine::GetStateName(Application::GetInstance().GetDeviceState()));
        return;
    }
    if (wifi_qr_page_visible_) {
        return;
    }
    if (emote_handle_ && status && strlen(status) > 0) {
        if (ShouldShowOnStartupLabel(status)) {
            HideAndStopNamedAnimObj(emote_handle_, EMT_DEF_ELEM_LISTEN_ANIM);
            ShowStartupStatus(status);
            return;
        }
        if (!IsDefaultEmoteAllowed()) {
            ESP_LOGD(TAG, "SetStatus default emote ignored while non-chat UI visible: %s", status);
            SuppressDefaultEmoteUi();
            return;
        }
        EmoteLockGuard lk(emote_handle_);
        if (!lk.ok()) {
            return;
        }
        if (std::strcmp(status, Lang::Strings::LISTENING) == 0) {
            HideStartupStatus();
            // 听写 / OpenClaw 全屏页已有按钮区聆听波纹，勿再推默认层 LISTEN（易叠字/叠动画）。
            if (telnet_dictation_page_visible_ || openclaw_page_visible_) {
                ClearNamedLabelText(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL);
                ClearNamedLabelText(emote_handle_, EMT_DEF_ELEM_DEFAULT_LABEL);
                SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL, false);
                SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_DEFAULT_LABEL, false);
                return;
            }
            emote_set_event_msg(emote_handle_, EMOTE_MGR_EVT_LISTEN, NULL);
            ReclaimNetworkStatusSlot(false);
            ClearNamedLabelText(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL);
            ClearNamedLabelText(emote_handle_, EMT_DEF_ELEM_DEFAULT_LABEL);
            SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL, false);
            SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_DEFAULT_LABEL, false);
            SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_LISTEN_ANIM, true);
            // LISTEN 事件负责生成麦克风/声纹；随后清掉文字，避免上一句字幕残留。
        } else if (std::strcmp(status, Lang::Strings::STANDBY) == 0) {
            HideStartupStatus();
            HideAndStopNamedAnimObj(emote_handle_, EMT_DEF_ELEM_LISTEN_ANIM);
            emote_set_event_msg(emote_handle_, EMOTE_MGR_EVT_IDLE, NULL);
            ReclaimNetworkStatusSlot(false);
        } else if (std::strcmp(status, Lang::Strings::SPEAKING) == 0) {
            HideStartupStatus();
            HideAndStopNamedAnimObj(emote_handle_, EMT_DEF_ELEM_LISTEN_ANIM);
            if (telnet_dictation_page_visible_ || openclaw_page_visible_) {
                ClearNamedLabelText(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL);
                SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL, false);
                return;
            }
            SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL, true);
        } else if (std::strcmp(status, Lang::Strings::ERROR) == 0) {
            // Alert() 随后会 SetChatMessage 写入具体错误文案，此处勿清屏。
            return;
        } else {
            // CONNECTING、LOADING_PROTOCOL、REGISTERING_NETWORK 等：走系统提示，避免无分支时界面无反馈
            emote_set_event_msg(emote_handle_, EMOTE_MGR_EVT_SYS, status);
            ReclaimNetworkStatusSlot(false);
        }
    }
}

void EmoteDisplay::ShowNotification(const char* notification, int duration_ms)
{
    ESP_LOGI(TAG, "ShowNotification: %s", notification);
    if (notification != nullptr && Lang::Strings::BATTERY_BELOW_10_NEED_CHARGE != nullptr &&
        std::strcmp(notification, Lang::Strings::BATTERY_BELOW_10_NEED_CHARGE) == 0) {
        ShowBatteryWarningPopup(notification, duration_ms);
        return;
    }
    if (notification != nullptr && Lang::Strings::BASE_CONNECTED != nullptr &&
        std::strcmp(notification, Lang::Strings::BASE_CONNECTED) == 0) {
        ShowNotificationPopup(notification, duration_ms > 0 ? duration_ms : 3000);
        return;
    }
    if (notification != nullptr &&
        (std::strcmp(notification, Lang::Strings::WIFI_CONNECTED) == 0 ||
         std::strcmp(notification, Lang::Strings::MOBILE_NETWORK_CONNECTED) == 0)) {
        ShowNotificationPopup(notification, duration_ms > 0 ? duration_ms : 2000);
        return;
    }
    if (wifi_qr_page_visible_) {
        return;
    }
    if (music_page_visible_) {
        if (notification != nullptr && notification[0] != '\0') {
            ShowMusicNotice(notification, duration_ms > 0 ? duration_ms : 3000);
        }
        return;
    }
    if (emote_handle_ && notification && strlen(notification) > 0) {
        if (ShouldShowOnStartupLabel(notification)) {
            ShowStartupStatus(notification);
            return;
        }
    }
    if (!IsDefaultEmoteAllowed() && !ring_menu_visible_) {
        SuppressDefaultEmoteUi();
        return;
    }
    if (emote_handle_ && notification && strlen(notification) > 0) {
        ShowNotificationPopup(notification, duration_ms);
    }
}

void EmoteDisplay::BuildNotificationPopupUi()
{
    if (emote_handle_ == nullptr || notification_popup_bg_ != nullptr) {
        return;
    }

    notification_popup_bg_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_notify_popup_bg");
    notification_popup_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_notify_popup_text");
    if (notification_popup_bg_ == nullptr || notification_popup_label_ == nullptr) {
        ESP_LOGE(TAG, "BuildNotificationPopupUi: failed to create objects");
        return;
    }

    gfx_obj_align(notification_popup_bg_, GFX_ALIGN_CENTER, 0, 0);
    gfx_obj_set_size(notification_popup_bg_, 300, 76);
    gfx_label_set_text(notification_popup_bg_, " ");
    gfx_label_set_color(notification_popup_bg_, GFX_COLOR_HEX(0x2F3540));
    gfx_label_set_bg_color(notification_popup_bg_, GFX_COLOR_HEX(0x2F3540));
    gfx_label_set_bg_enable(notification_popup_bg_, true);

    const void* cjk_font = emote_get_text_font(emote_handle_);
    if (cjk_font == nullptr) {
        cjk_font = &font_puhui_basic_20_4;
    }
    gfx_obj_align(notification_popup_label_, GFX_ALIGN_CENTER, 0, 0);
    gfx_obj_set_size(notification_popup_label_, 260, 50);
    gfx_label_set_long_mode(notification_popup_label_, GFX_LABEL_LONG_WRAP);
    gfx_label_set_text_align(notification_popup_label_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_vertical_align(notification_popup_label_, 1);
    gfx_label_set_color(notification_popup_label_, GFX_COLOR_HEX(0xFFFFFF));
    gfx_label_set_font(notification_popup_label_, const_cast<void*>(cjk_font));
    gfx_label_set_text(notification_popup_label_, "");

    HideNotificationPopupUnderLock();
}

void EmoteDisplay::HideNotificationPopupUnderLock()
{
    if (notification_popup_bg_) {
        gfx_obj_set_visible(notification_popup_bg_, false);
    }
    if (notification_popup_label_) {
        gfx_obj_set_visible(notification_popup_label_, false);
        gfx_label_set_text(notification_popup_label_, "");
    }
    ClearNamedLabelText(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL);
    ClearNamedLabelText(emote_handle_, EMT_DEF_ELEM_DEFAULT_LABEL);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL, false);
}

void EmoteDisplay::ShowNotificationPopup(const char* text, int duration_ms)
{
    if (text == nullptr || text[0] == '\0' || emote_handle_ == nullptr) {
        return;
    }

    if (notification_popup_timer_) {
        esp_timer_stop(notification_popup_timer_);
    }

    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }
    BuildNotificationPopupUi();
    if (notification_popup_bg_ == nullptr || notification_popup_label_ == nullptr) {
        emote_unlock(emote_handle_);
        return;
    }

    ClearNamedLabelText(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL);
    ClearNamedLabelText(emote_handle_, EMT_DEF_ELEM_DEFAULT_LABEL);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL, false);
    gfx_label_set_text(notification_popup_label_, text);
    gfx_obj_set_visible(notification_popup_bg_, true);
    gfx_obj_set_visible(notification_popup_label_, true);
    if (gfx_core_handle_) {
        gfx_emote_raise_child(gfx_core_handle_, notification_popup_bg_);
        gfx_emote_raise_child(gfx_core_handle_, notification_popup_label_);
    }
    emote_notify_all_refresh(emote_handle_);
    emote_unlock(emote_handle_);

    const int hold_ms = duration_ms > 0 ? duration_ms : 3000;
    if (notification_popup_timer_) {
        esp_timer_start_once(notification_popup_timer_, static_cast<uint64_t>(hold_ms) * 1000ULL);
    }
}

void EmoteDisplay::OnNotificationPopupTimer(void* arg)
{
    auto* self = static_cast<EmoteDisplay*>(arg);
    if (self == nullptr || self->emote_handle_ == nullptr) {
        return;
    }
    if (emote_lock(self->emote_handle_) != ESP_OK) {
        if (self->notification_popup_timer_) {
            esp_timer_start_once(self->notification_popup_timer_, 100000);
        }
        return;
    }
    self->HideNotificationPopupUnderLock();
    emote_notify_all_refresh(self->emote_handle_);
    emote_unlock(self->emote_handle_);
}

void EmoteDisplay::BuildBatteryWarningPopupUi()
{
    if (emote_handle_ == nullptr || battery_warning_bg_ != nullptr) {
        return;
    }

    battery_warning_bg_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_battery_warn_bg");
    battery_warning_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_battery_warn_text");
    if (battery_warning_bg_ == nullptr || battery_warning_label_ == nullptr) {
        ESP_LOGE(TAG, "BuildBatteryWarningPopupUi: failed to create objects");
        return;
    }

    gfx_obj_align(battery_warning_bg_, GFX_ALIGN_CENTER, 0, 0);
    gfx_obj_set_size(battery_warning_bg_, 300, 78);
    gfx_label_set_text(battery_warning_bg_, " ");
    gfx_label_set_color(battery_warning_bg_, GFX_COLOR_HEX(0xD62424));
    gfx_label_set_bg_color(battery_warning_bg_, GFX_COLOR_HEX(0xD62424));
    gfx_label_set_bg_enable(battery_warning_bg_, true);

    const void* cjk_font = emote_get_text_font(emote_handle_);
    if (cjk_font == nullptr) {
        cjk_font = &font_puhui_basic_20_4;
    }
    gfx_obj_align(battery_warning_label_, GFX_ALIGN_CENTER, 0, 0);
    gfx_obj_set_size(battery_warning_label_, 260, 54);
    gfx_label_set_long_mode(battery_warning_label_, GFX_LABEL_LONG_WRAP);
    gfx_label_set_text_align(battery_warning_label_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_vertical_align(battery_warning_label_, 1);
    gfx_label_set_color(battery_warning_label_, GFX_COLOR_HEX(0xFFFFFF));
    gfx_label_set_font(battery_warning_label_, const_cast<void*>(cjk_font));
    gfx_label_set_text(battery_warning_label_, "");

    HideBatteryWarningPopupUnderLock();
}

void EmoteDisplay::HideBatteryWarningPopupUnderLock()
{
    if (battery_warning_bg_) {
        gfx_obj_set_visible(battery_warning_bg_, false);
    }
    if (battery_warning_label_) {
        gfx_obj_set_visible(battery_warning_label_, false);
        gfx_label_set_text(battery_warning_label_, "");
    }
}

void EmoteDisplay::ShowBatteryWarningPopup(const char* text, int duration_ms)
{
    if (text == nullptr || text[0] == '\0' || emote_handle_ == nullptr) {
        return;
    }

    if (battery_warning_timer_) {
        esp_timer_stop(battery_warning_timer_);
    }

    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }
    BuildBatteryWarningPopupUi();
    if (battery_warning_bg_ == nullptr || battery_warning_label_ == nullptr) {
        emote_unlock(emote_handle_);
        return;
    }

    gfx_label_set_text(battery_warning_label_, text);
    gfx_obj_set_visible(battery_warning_bg_, true);
    gfx_obj_set_visible(battery_warning_label_, true);
    if (gfx_core_handle_) {
        gfx_emote_raise_child(gfx_core_handle_, battery_warning_bg_);
        gfx_emote_raise_child(gfx_core_handle_, battery_warning_label_);
    }
    emote_notify_all_refresh(emote_handle_);
    emote_unlock(emote_handle_);

    const int hold_ms = duration_ms > 0 ? duration_ms : 5000;
    if (battery_warning_timer_) {
        esp_timer_start_once(battery_warning_timer_, static_cast<uint64_t>(hold_ms) * 1000ULL);
    }
}

void EmoteDisplay::OnBatteryWarningTimer(void* arg)
{
    auto* self = static_cast<EmoteDisplay*>(arg);
    if (self == nullptr || self->emote_handle_ == nullptr) {
        return;
    }
    if (emote_lock(self->emote_handle_) != ESP_OK) {
        return;
    }
    self->HideBatteryWarningPopupUnderLock();
    emote_notify_all_refresh(self->emote_handle_);
    emote_unlock(self->emote_handle_);
}

void EmoteDisplay::PaintStartupStatusLabelUnderLock(const char* text)
{
    if (!emote_handle_ || text == nullptr || text[0] == '\0') {
        return;
    }
    EnsureStartupStatusUiUnderLock();
    if (startup_status_label_ == nullptr) {
        return;
    }
    const std::string display_text = FormatStartupStatusText(text);
    if (std::strcmp(text, Lang::Strings::CONNECTING) != 0) {
        boot_pending_connecting_status_ = false;
    }
    ClearPowerOverlayUnderLock();
    ClearNamedLabelText(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL);
    ClearNamedLabelText(emote_handle_, EMT_DEF_ELEM_DEFAULT_LABEL);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_DEFAULT_LABEL, false);
    gfx_obj_align(startup_status_label_, GFX_ALIGN_CENTER, 0, 0);
    gfx_label_set_text(startup_status_label_, display_text.c_str());
    gfx_obj_set_visible(startup_status_label_, true);
    if (gfx_core_handle_) {
        gfx_emote_raise_child(gfx_core_handle_, startup_status_label_);
    }
    emote_notify_all_refresh(emote_handle_);
}

void EmoteDisplay::EnsureStartupStatusUiUnderLock()
{
    if (!emote_handle_ || startup_status_label_ != nullptr) {
        return;
    }
    startup_status_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_startup_status");
    if (!startup_status_label_) {
        ESP_LOGW(TAG, "EnsureStartupStatusUiUnderLock: create failed");
        return;
    }
    const void* cjk_font = emote_get_text_font(emote_handle_);
    if (cjk_font == nullptr) {
        cjk_font = &font_puhui_basic_20_4;
    }
    gfx_obj_align(startup_status_label_, GFX_ALIGN_CENTER, 0, 0);
    StyleIntimacyLabel(startup_status_label_, 300, 128, 0xFFFFFF, GFX_TEXT_ALIGN_CENTER,
                       cjk_font, false, 0);
    gfx_label_set_long_mode(startup_status_label_, GFX_LABEL_LONG_WRAP);
    gfx_label_set_text(startup_status_label_, "");
    gfx_obj_set_visible(startup_status_label_, false);
    if (gfx_core_handle_) {
        gfx_emote_raise_child(gfx_core_handle_, startup_status_label_);
    }
}

void EmoteDisplay::ShowStartupStatus(const char* text)
{
    if (!emote_handle_ || text == nullptr || text[0] == '\0' ||
        IsAnyNonChatUiVisible() || alarm_ringing_) {
        return;
    }
    startup_status_text_ = text;
    const bool pending_connecting = (std::strcmp(text, Lang::Strings::CONNECTING) == 0);
    if (boot_animation_running_ || (!boot_animation_finished_ && HasBootAnimationAsset(emote_handle_))) {
        if (emote_lock(emote_handle_) == ESP_OK) {
            boot_pending_connecting_status_ = pending_connecting;
            if (!pending_connecting) {
                PaintStartupStatusLabelUnderLock(text);
            } else {
                ClearPowerOverlayUnderLock();
                emote_notify_all_refresh(emote_handle_);
            }
            emote_unlock(emote_handle_);
        }
        return;
    }
    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }
    PaintStartupStatusLabelUnderLock(text);
    emote_unlock(emote_handle_);
}

void EmoteDisplay::HideStartupStatus()
{
    if (!emote_handle_ || startup_status_label_ == nullptr) {
        startup_status_text_.clear();
        return;
    }
    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }
    startup_status_text_.clear();
    gfx_obj_set_visible(startup_status_label_, false);
    gfx_label_set_text(startup_status_label_, "");
    emote_notify_all_refresh(emote_handle_);
    emote_unlock(emote_handle_);
}

void EmoteDisplay::BuildNetworkStatusUi()
{
    if (!emote_handle_ || network_status_icon_label_ != nullptr) {
        return;
    }

    network_status_icon_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_net_status_icon");
    network_status_4g_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_net_status_4g");
    if (!network_status_icon_label_ || !network_status_4g_label_) {
        ESP_LOGW(TAG, "BuildNetworkStatusUi: create failed");
        return;
    }

    gfx_obj_align(network_status_icon_label_, GFX_ALIGN_TOP_MID, kNetIconAlignX, kNetIconAlignY);
    StyleIntimacyLabel(network_status_icon_label_, kNetIconW, kNetIconH, 0xFFFFFF,
                       GFX_TEXT_ALIGN_CENTER, &font_awesome_20_4, false, 0x000000);
    gfx_label_set_vertical_align(network_status_icon_label_, 1);
    gfx_obj_set_visible(network_status_icon_label_, false);

    gfx_obj_align(network_status_4g_label_, GFX_ALIGN_TOP_MID, kNet4gLabelAlignX, kNet4gLabelAlignY);
    StyleIntimacyLabel(network_status_4g_label_, kNet4gLabelW, kNet4gLabelH, 0xFFFFFF,
                       GFX_TEXT_ALIGN_CENTER, &font_puhui_basic_20_4, false, 0x000000);
    gfx_label_set_vertical_align(network_status_4g_label_, 1);
    gfx_obj_set_visible(network_status_4g_label_, false);

    if (gfx_core_handle_) {
        gfx_emote_raise_child(gfx_core_handle_, network_status_4g_label_);
        gfx_emote_raise_child(gfx_core_handle_, network_status_icon_label_);
    }
}

void EmoteDisplay::RefreshNetworkStatusUi(bool update_signal)
{
    if (!emote_handle_) {
        return;
    }
    if (success_screen_visible_) {
        SetNetworkStatusUiVisible(false);
        return;
    }
    BuildNetworkStatusUi();
    if (!network_status_icon_label_ || !network_status_4g_label_) {
        return;
    }

#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
    bool is_4g = false;
    auto* dual_board = dynamic_cast<DualNetworkBoard*>(&Board::GetInstance());
    if (dual_board != nullptr) {
        is_4g = dual_board->GetNetworkType() == NetworkType::ML307;
    }
#else
    const bool is_4g = false;
#endif

    const int64_t now_us = esp_timer_get_time();
    const bool due = network_status_last_refresh_us_ == 0 ||
                     now_us - network_status_last_refresh_us_ >= 10LL * 1000 * 1000;
    if (update_signal || due || network_status_cached_icon_ == nullptr ||
        network_status_cached_is_4g_ != is_4g) {
        const char* icon = Board::GetInstance().GetNetworkStateIcon();
        network_status_cached_icon_ = icon != nullptr ? icon : FONT_AWESOME_SIGNAL_OFF;
        network_status_cached_is_4g_ = is_4g;
        network_status_last_refresh_us_ = now_us;
    }

    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }

    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_STATUS_ICON, false);
    gfx_obj_align(network_status_icon_label_, GFX_ALIGN_TOP_MID, kNetIconAlignX, kNetIconAlignY);
    gfx_label_set_text(network_status_icon_label_, network_status_cached_icon_);
    gfx_obj_set_visible(network_status_icon_label_, home_chat_visible_);

    /* Icon only — never show "4G" text beside the signal glyph. */
    gfx_obj_set_visible(network_status_4g_label_, false);

    if (gfx_core_handle_) {
        gfx_emote_raise_child(gfx_core_handle_, network_status_icon_label_);
    }

    emote_notify_all_refresh(emote_handle_);
    emote_unlock(emote_handle_);
}

void EmoteDisplay::SetNetworkStatusUiVisible(bool visible)
{
    if (!emote_handle_) {
        return;
    }
    BuildNetworkStatusUi();
    if (!network_status_icon_label_ || !network_status_4g_label_) {
        return;
    }
    gfx_obj_set_visible(network_status_icon_label_, visible);
    if (!visible) {
        gfx_obj_set_visible(network_status_4g_label_, false);
    }
    emote_notify_all_refresh(emote_handle_);
}

void EmoteDisplay::ReclaimNetworkStatusSlot(bool update_signal)
{
    if (!emote_handle_) {
        return;
    }
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_STATUS_ICON, false);
    if (home_chat_visible_) {
        RefreshNetworkStatusUi(update_signal);
    } else {
        SetNetworkStatusUiVisible(false);
    }
}

void EmoteDisplay::BuildBatteryLevelIndicatorUi()
{
    if (!emote_handle_ || battery_level_frame_ != nullptr) {
        return;
    }

    battery_level_frame_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_bat_lv_frame");
    battery_level_fill_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_bat_lv_fill");
    if (!battery_level_frame_ || !battery_level_fill_) {
        ESP_LOGW(TAG, "BuildBatteryLevelIndicatorUi: create failed");
        return;
    }

    const void* ascii = &font_puhui_basic_20_4;

    gfx_obj_align(battery_level_frame_, GFX_ALIGN_TOP_RIGHT, kBatFrameAlignX, kBatFrameAlignY);
    StylePetMetricBarStrip(battery_level_frame_, kBatFrameW, kBatFrameH, 0x000000, ascii);
    gfx_obj_set_visible(battery_level_frame_, false);

    int fill_x = 0;
    int fill_y = 0;
    BatteryLevelFillTopLeft(width_, &fill_x, &fill_y);
    gfx_obj_align(battery_level_fill_, GFX_ALIGN_TOP_LEFT, fill_x, fill_y);
    StylePetMetricBarStrip(battery_level_fill_, 1, kBatInnerH, 0xFFFFFF, ascii);
    gfx_obj_set_visible(battery_level_fill_, false);

    if (gfx_core_handle_) {
        RaiseBatteryLevelGfxObjs(gfx_core_handle_, battery_level_frame_, battery_level_fill_);
    }
}

void EmoteDisplay::UpdateBatteryLevelIndicator(int percent, bool charging, bool has_battery)
{
    if (!emote_handle_) {
        return;
    }
    BuildBatteryLevelIndicatorUi();
    if (!battery_level_frame_ || !battery_level_fill_) {
        return;
    }

    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }

    const bool show_level = has_battery && !charging && percent >= 0;
    if (!show_level) {
        gfx_obj_set_visible(battery_level_frame_, false);
        gfx_obj_set_visible(battery_level_fill_, false);
        emote_unlock(emote_handle_);
        return;
    }

    gfx_obj_align(battery_level_frame_, GFX_ALIGN_TOP_RIGHT, kBatFrameAlignX, kBatFrameAlignY);
    gfx_obj_set_visible(battery_level_frame_, true);

    gfx_obj_set_visible(battery_level_fill_, false);
    if (kShowBatteryLevelFill) {
        percent = std::max(0, std::min(100, percent));
        int fill_w = (percent * kBatInnerW + 50) / 100;
        if (percent > 0 && fill_w < 1) {
            fill_w = 1;
        }
        int fill_x = 0;
        int fill_y = 0;
        BatteryLevelFillTopLeft(width_, &fill_x, &fill_y);
        gfx_obj_align(battery_level_fill_, GFX_ALIGN_TOP_LEFT, fill_x, fill_y);
        gfx_obj_set_size(battery_level_fill_, static_cast<uint16_t>(fill_w), static_cast<uint16_t>(kBatInnerH));
        gfx_obj_set_visible(battery_level_fill_, fill_w > 0);
    }

    if (gfx_core_handle_) {
        RaiseBatteryLevelGfxObjs(gfx_core_handle_, battery_level_frame_, battery_level_fill_);
    }

    emote_notify_all_refresh(emote_handle_);
    emote_unlock(emote_handle_);
}

void EmoteDisplay::HideBatteryIconUi()
{
    if (!emote_handle_) {
        return;
    }
    EmoteLockGuard lk(emote_handle_);
    if (!lk.ok()) {
        return;
    }
    HideBatteryIconUiUnderLock();
}

void EmoteDisplay::HideBatteryIconUiUnderLock()
{
    if (!emote_handle_) {
        return;
    }
    // 同步表达层 bat_percent=-1，避免 status 定时器 emote_set_bat_status 再次点亮图标
    emote_set_event_msg(emote_handle_, EMOTE_MGR_EVT_BAT, "0,-1");
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_BATTERY_FULL_ICON, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_BATTERY_CHARGING_ICON, false);
    if (battery_level_frame_) {
        gfx_obj_set_visible(battery_level_frame_, false);
    }
    if (battery_level_fill_) {
        gfx_obj_set_visible(battery_level_fill_, false);
    }
}

void EmoteDisplay::RefreshBatteryIconUi()
{
    if (!emote_handle_) {
        return;
    }
    if (!ShouldShowBatteryIconUi()) {
        HideBatteryIconUi();
        return;
    }
    int battery_level = 0;
    bool battery_charging = false;
    bool battery_discharging = false;
    if (Board::GetInstance().GetBatteryLevel(battery_level, battery_charging, battery_discharging)) {
        char bat_msg[16];
        std::snprintf(bat_msg, sizeof(bat_msg), "%d,%d", battery_charging ? 1 : 0, battery_level);
        emote_set_event_msg(emote_handle_, EMOTE_MGR_EVT_BAT, bat_msg);
        UpdateBatteryLevelIndicator(battery_level, battery_charging, true);
    } else {
        emote_set_event_msg(emote_handle_, EMOTE_MGR_EVT_BAT, "0,-1");
        UpdateBatteryLevelIndicator(0, false, false);
    }
}

bool EmoteDisplay::IsDefaultEmoteAllowed() const
{
    return home_chat_visible_ &&
           !boot_animation_running_ &&
           !IsAnyNonChatUiVisible() &&
           !alarm_ringing_;
}

bool EmoteDisplay::IsAnyNonChatUiVisible() const
{
    return wifi_qr_page_visible_ ||
           success_screen_visible_ ||
           ring_menu_visible_ ||
           music_page_visible_ ||
           music_playlist_visible_ ||
           music_more_menu_visible_ ||
           music_download_progress_visible_ ||
           picture_page_visible_ ||
           clock_page_visible_ ||
           settings_page_visible_ ||
           intimacy_page_visible_ ||
           intimacy_ui_on_screen_ ||
           telnet_dictation_page_visible_ ||
           openclaw_page_visible_ ||
           hourglass_page_visible_;
}

void EmoteDisplay::SuppressDefaultEmoteUi()
{
    if (emote_handle_ == nullptr) {
        return;
    }
    EmoteLockGuard lk(emote_handle_);
    if (!lk.ok()) {
        return;
    }
    SuppressDefaultEmoteUiUnderLock();
}

void EmoteDisplay::SuppressDefaultEmoteUiUnderLock()
{
    if (emote_handle_ == nullptr) {
        return;
    }
    if (music_page_visible_) {
        HideDefaultEmoteForMusicPageUnderLock();
        return;
    }
    ClearDefaultEmoteUiTransientText();
    startup_status_text_.clear();
    boot_pending_connecting_status_ = false;
    if (startup_status_label_) {
        gfx_obj_set_visible(startup_status_label_, false);
        gfx_label_set_text(startup_status_label_, "");
    }
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_EYE_ANIM, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_DEFAULT_LABEL, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_CLOCK_LABEL, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_EMERG_DLG, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_QRCODE, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_TIMER_STATUS, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_LISTEN_ANIM, false);
    SetNetworkStatusUiVisible(false);
    HideBatteryIconUiUnderLock();
    emote_notify_all_refresh(emote_handle_);
}

void EmoteDisplay::SetBatteryIconsLayerVisible(bool visible)
{
    if (!emote_handle_) {
        return;
    }
    if (!visible || !ShouldShowBatteryIconUi()) {
        HideBatteryIconUi();
        return;
    }
    RefreshBatteryIconUi();
}

void EmoteDisplay::UpdateStatusBar(bool update_all)
{
    ESP_LOGD(TAG, "UpdateStatusBar: %s", update_all ? "true" : "false");
    if (!emote_handle_) {
        return;
    }
    if (wifi_qr_page_visible_) {
        return;
    }
    if (success_screen_visible_) {
        SetDefaultEmoteUiVisible(false);
        SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_CLOCK_LABEL, false);
        HideBatteryIconUi();
        SetNetworkStatusUiVisible(false);
        return;
    }

    if (clock_page_visible_ || hourglass_page_visible_) {
        // Clock page is a fullscreen UI; do not show default clock/status elements.
        SetDefaultEmoteUiVisible(false);
        SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_CLOCK_LABEL, false);
        HideBatteryIconUi();
        SetNetworkStatusUiVisible(false);
        return;
    }
    if (music_page_visible_) {
        // 防止表达层内部周期更新把默认表情/时间/状态重新显示到音乐页上。
        if (emote_lock(emote_handle_) == ESP_OK) {
            HideDefaultEmoteForMusicPageUnderLock();
            emote_unlock(emote_handle_);
        }
        return;
    }
    if (intimacy_page_visible_) {
        SetDefaultEmoteUiVisible(false);
        SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_CLOCK_LABEL, false);
        HideBatteryIconUi();
        SetNetworkStatusUiVisible(false);
        return;
    }
    if (picture_page_visible_ || settings_page_visible_ || telnet_dictation_page_visible_ ||
        openclaw_page_visible_) {
        // 全屏页进入时已 SetDefaultEmoteUiVisible(false)；周期刷新勿再打开默认层，否则 toast「连接中」等会叠在听写/OpenClaw 上。
        SetDefaultEmoteUiVisible(false);
        HideBatteryIconUi();
        SetNetworkStatusUiVisible(false);
        return;
    }
    if (ring_menu_visible_) {
        // 主界面仅圆环：关闭底层表情/时钟待机层，时间由圆环中心绘制。
        SetDefaultEmoteUiVisible(false);
        SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_CLOCK_LABEL, false);
        HideBatteryIconUi();
        SetNetworkStatusUiVisible(false);
        RefreshRingMenuCenterClock();
        return;
    }
    if (!home_chat_visible_) {
        // 主界面为圆环目录；未从 Home 进入表情对话时保持默认层隐藏。
        SetDefaultEmoteUiVisible(false);
        SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_CLOCK_LABEL, false);
        HideBatteryIconUi();
        SetNetworkStatusUiVisible(false);
        return;
    }

    if (ShouldShowBatteryIconUi()) {
        RefreshBatteryIconUi();
    } else {
        HideBatteryIconUi();
    }
    RefreshNetworkStatusUi(update_all);
    SetDefaultEmoteUiVisible(true);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_CLOCK_LABEL, false);
    const DeviceState device_state = Application::GetInstance().GetDeviceState();
    if (device_state == kDeviceStateIdle) {
        HideAndStopNamedAnimObj(emote_handle_, EMT_DEF_ELEM_LISTEN_ANIM);
        SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL, false);
        SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_BAT_LEFT_LABEL, false);
        ClearNamedLabelText(emote_handle_, EMT_DEF_ELEM_BAT_LEFT_LABEL);
        return;
    }
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_BAT_LEFT_LABEL, false);
    ClearNamedLabelText(emote_handle_, EMT_DEF_ELEM_BAT_LEFT_LABEL);

    if (device_state == kDeviceStateListening) {
            // 聆听中只保留麦克风/声纹动画，不显示状态文字；用户转写由 SetChatMessage(user) 再显示。
            ClearNamedLabelText(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL);
            ClearNamedLabelText(emote_handle_, EMT_DEF_ELEM_DEFAULT_LABEL);
            SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL, false);
            SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_DEFAULT_LABEL, false);
            SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_LISTEN_ANIM, true);
        } else if (device_state == kDeviceStateSpeaking) {
            // 回答：保留 toast 显示 TTS 字幕（勿每秒清空）
            HideAndStopNamedAnimObj(emote_handle_, EMT_DEF_ELEM_LISTEN_ANIM);
            SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL, true);
        } else {
            // 连接中 / 激活 / 升级等：系统文案在 toast（SYS 事件）
            HideAndStopNamedAnimObj(emote_handle_, EMT_DEF_ELEM_LISTEN_ANIM);
            SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL, true);
    }
}

void EmoteDisplay::ShowSuccessScreen(const char* message)
{
    ESP_LOGI(TAG, "ShowSuccessScreen: %s", message ? message : "");
    if (emote_handle_ == nullptr || message == nullptr) {
        return;
    }

    DisplayLockGuard lock(this);
    ClearWifiConfigHint();
    ClearDefaultEmoteUiTransientText();
    wifi_qr_page_visible_ = false;
    home_chat_visible_ = true;
    suppress_idle_emote_restore_ = false;
    BuildSuccessScreenUi();
    SetWifiQrUiVisible(false);
    HideRingMenuImmediateUnderLock();
    SetDefaultEmoteUiVisible(false);
    SetBatteryIconsLayerVisible(false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_QRCODE, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_EYE_ANIM, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_DEFAULT_LABEL, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_STATUS_ICON, false);
    SetNetworkStatusUiVisible(false);
    if (startup_status_label_) {
        gfx_obj_set_visible(startup_status_label_, false);
        gfx_label_set_text(startup_status_label_, "");
    }
    if (success_screen_label_) {
        const void* cjk_font = emote_get_text_font(emote_handle_);
        if (cjk_font == nullptr) {
            cjk_font = &font_puhui_basic_20_4;
        }
        gfx_label_set_font(success_screen_label_, const_cast<void*>(cjk_font));
        gfx_label_set_text(success_screen_label_, message);
    }
    SetSuccessScreenUiVisible(true);
    if (gfx_core_handle_) {
        if (success_screen_bg_) {
            gfx_emote_raise_child(gfx_core_handle_, success_screen_bg_);
        }
        if (success_screen_icon_) {
            gfx_emote_raise_child(gfx_core_handle_, success_screen_icon_);
        }
        if (success_screen_label_) {
            gfx_emote_raise_child(gfx_core_handle_, success_screen_label_);
        }
    }
    emote_notify_all_refresh(emote_handle_);
}

void EmoteDisplay::BuildSuccessScreenUi()
{
    if (emote_handle_ == nullptr || success_screen_bg_ != nullptr) {
        return;
    }

    const void* cjk_font = emote_get_text_font(emote_handle_);
    if (cjk_font == nullptr) {
        cjk_font = &font_puhui_basic_20_4;
    }

    success_screen_bg_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_success_bg");
    success_screen_icon_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_success_icon");
    success_screen_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_success_text");
    if (success_screen_bg_ == nullptr || success_screen_icon_ == nullptr || success_screen_label_ == nullptr) {
        ESP_LOGE(TAG, "BuildSuccessScreenUi: failed to create success screen UI");
        return;
    }

    gfx_obj_align(success_screen_bg_, GFX_ALIGN_CENTER, 0, 0);
    gfx_obj_set_size(success_screen_bg_, width_, height_);
    gfx_label_set_text(success_screen_bg_, " ");
    gfx_label_set_color(success_screen_bg_, GFX_COLOR_HEX(0x000000));
    gfx_label_set_bg_color(success_screen_bg_, GFX_COLOR_HEX(0x000000));
    gfx_label_set_bg_enable(success_screen_bg_, true);

    gfx_obj_align(success_screen_icon_, GFX_ALIGN_CENTER, 0, -22);
    gfx_obj_set_size(success_screen_icon_, 72, 44);
    gfx_label_set_long_mode(success_screen_icon_, GFX_LABEL_LONG_CLIP);
    gfx_label_set_text_align(success_screen_icon_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_vertical_align(success_screen_icon_, 1);
    gfx_label_set_color(success_screen_icon_, GFX_COLOR_HEX(0x00FF00));
    gfx_label_set_font(success_screen_icon_, (void*)&font_awesome_30_4);
    gfx_label_set_text(success_screen_icon_, FONT_AWESOME_CIRCLE_CHECK);

    gfx_obj_align(success_screen_label_, GFX_ALIGN_CENTER, 0, 44);
    gfx_obj_set_size(success_screen_label_, width_ - 36, 58);
    gfx_label_set_long_mode(success_screen_label_, GFX_LABEL_LONG_WRAP);
    gfx_label_set_text_align(success_screen_label_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_vertical_align(success_screen_label_, 1);
    gfx_label_set_color(success_screen_label_, GFX_COLOR_HEX(0xFFFFFF));
    gfx_label_set_font(success_screen_label_, const_cast<void*>(cjk_font));
    gfx_label_set_text(success_screen_label_, "");

    SetSuccessScreenUiVisible(false);
}

void EmoteDisplay::SetSuccessScreenUiVisible(bool visible)
{
    success_screen_visible_ = visible;
    if (success_screen_bg_) {
        gfx_obj_set_visible(success_screen_bg_, visible);
    }
    if (success_screen_icon_) {
        gfx_obj_set_visible(success_screen_icon_, visible);
    }
    if (success_screen_label_) {
        gfx_obj_set_visible(success_screen_label_, visible);
    }
}

void EmoteDisplay::BuildPowerOverlayUi()
{
    if (emote_handle_ == nullptr || power_overlay_label_ != nullptr) {
        return;
    }

    power_overlay_bg_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_power_overlay_bg");
    power_overlay_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_power_overlay_label");
    if (power_overlay_bg_ == nullptr || power_overlay_label_ == nullptr) {
        ESP_LOGE(TAG, "BuildPowerOverlayUi: failed to create objects");
        return;
    }

    gfx_obj_align(power_overlay_bg_, GFX_ALIGN_CENTER, 0, 0);
    gfx_obj_set_size(power_overlay_bg_, width_, height_);
    gfx_label_set_text(power_overlay_bg_, " ");
    gfx_label_set_color(power_overlay_bg_, GFX_COLOR_HEX(0x071225));
    gfx_label_set_bg_color(power_overlay_bg_, GFX_COLOR_HEX(0x071225));
    gfx_label_set_bg_enable(power_overlay_bg_, true);

    gfx_obj_align(power_overlay_label_, GFX_ALIGN_CENTER, 0, 0);
    gfx_obj_set_size(power_overlay_label_, width_ - 48, 96);
    gfx_label_set_long_mode(power_overlay_label_, GFX_LABEL_LONG_WRAP);
    gfx_label_set_text_align(power_overlay_label_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_vertical_align(power_overlay_label_, 1);
    gfx_label_set_color(power_overlay_label_, GFX_COLOR_HEX(0xFFFFFF));
    const void* cjk_font = emote_get_text_font(emote_handle_);
    if (cjk_font == nullptr) {
        cjk_font = &font_puhui_basic_20_4;
    }
    gfx_label_set_font(power_overlay_label_, const_cast<void*>(cjk_font));
    gfx_label_set_text(power_overlay_label_, "");
    SetPowerOverlayVisible(false);
}

void EmoteDisplay::SetPowerOverlayVisible(bool visible)
{
    if (power_overlay_bg_) {
        gfx_obj_set_visible(power_overlay_bg_, visible);
    }
    if (power_overlay_label_) {
        gfx_obj_set_visible(power_overlay_label_, visible);
    }
}

void EmoteDisplay::ClearPowerOverlayUnderLock()
{
    BuildPowerOverlayUi();
    if (power_overlay_label_) {
        gfx_label_set_text(power_overlay_label_, "");
    }
    SetPowerOverlayVisible(false);
}

void EmoteDisplay::ShowPowerOverlay(const char* message, int hold_ms)
{
    const int hold = hold_ms > 0 ? hold_ms : 2000;
    ESP_LOGI(TAG, "ShowPowerOverlay: %s hold=%d", message ? message : "", hold);
    const char* safe_message = FontSafePowerOverlayTitle(
        (message != nullptr && message[0] != '\0') ? message : Lang::Strings::DEVICE_SHUTDOWN);

    /* 与切换网络一致：先关功放，再展示提示。 */
    if (auto* codec = Board::GetInstance().GetAudioCodec()) {
        codec->EnableInput(false);
        codec->EnableOutput(false);
    }
    Board::GetInstance().SetAudioAnalysisMode(AudioAnalysisMode::DISABLED);

    if (emote_handle_ == nullptr) {
        vTaskDelay(pdMS_TO_TICKS(hold));
        return;
    }

    {
        DisplayLockGuard lock(this);
        ClearPanelResidualFrame();
        BuildPowerOverlayUi();
        ClearWifiConfigHint();
        ClearDefaultEmoteUiTransientText();
        HideRingMenuImmediateUnderLock();
        SetWifiQrUiVisible(false);
        SetDefaultEmoteUiVisible(false);
        if (startup_status_label_) {
            gfx_obj_set_visible(startup_status_label_, false);
            gfx_label_set_text(startup_status_label_, "");
        }
        if (boot_anim_) {
            gfx_anim_stop(boot_anim_);
            gfx_obj_set_visible(boot_anim_, false);
        }
        if (power_overlay_label_) {
            gfx_label_set_text(power_overlay_label_, safe_message);
        }
        if (gfx_core_handle_) {
            if (power_overlay_bg_) {
                gfx_emote_raise_child(gfx_core_handle_, power_overlay_bg_);
            }
            if (power_overlay_label_) {
                gfx_emote_raise_child(gfx_core_handle_, power_overlay_label_);
            }
        }
        SetPowerOverlayVisible(true);
        emote_notify_all_refresh(emote_handle_);
    }

    if (auto* backlight = Board::GetInstance().GetBacklight(); backlight != nullptr) {
        if (backlight->brightness() == 0) {
            backlight->RestoreBrightness();
        }
        if (backlight->brightness() == 0) {
            backlight->SetBrightness(70, false);
        }
    }

    vTaskDelay(pdMS_TO_TICKS(hold));
}

void EmoteDisplay::HidePowerOverlay()
{
    if (emote_handle_ == nullptr) {
        return;
    }

    DisplayLockGuard lock(this);
    ClearPowerOverlayUnderLock();
    emote_notify_all_refresh(emote_handle_);
}

void EmoteDisplay::BuildOtaProgressUi()
{
    if (emote_handle_ == nullptr || ota_progress_bg_ != nullptr) {
        return;
    }

    const void* cjk_font = GetClockCjkFont();
    if (cjk_font == nullptr) {
        cjk_font = &font_puhui_basic_20_4;
    }
    const void* percent_font = &font_puhui_basic_30_4;
    const void* bar_font = &font_puhui_basic_20_4;

    ota_progress_bg_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_ota_bg");
    ota_progress_title_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_ota_title");
    ota_progress_percent_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_ota_percent");
    ota_progress_track_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_ota_track");
    ota_progress_fill_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_ota_fill");
    ota_progress_detail_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xz_ota_detail");
    if (!ota_progress_bg_ || !ota_progress_title_ || !ota_progress_percent_ ||
        !ota_progress_track_ || !ota_progress_fill_ || !ota_progress_detail_) {
        ESP_LOGE(TAG, "BuildOtaProgressUi: failed to create OTA progress UI");
        return;
    }

    gfx_obj_align(ota_progress_bg_, GFX_ALIGN_CENTER, 0, 0);
    StyleIntimacyLabel(ota_progress_bg_, width_, height_, 0x000000, GFX_TEXT_ALIGN_CENTER, bar_font, true, 0x000000);
    gfx_label_set_text(ota_progress_bg_, " ");

    gfx_obj_align(ota_progress_title_, GFX_ALIGN_TOP_MID, 0, 34);
    StyleIntimacyLabel(ota_progress_title_, width_ - 32, 34, 0xFFFFFF, GFX_TEXT_ALIGN_CENTER, cjk_font, false, 0);
    gfx_label_set_text(ota_progress_title_, Lang::Strings::OTA_UPGRADE);

    gfx_obj_align(ota_progress_percent_, GFX_ALIGN_CENTER, 0, -34);
    StyleIntimacyLabel(ota_progress_percent_, width_ - 32, 48, 0xFFFFFF, GFX_TEXT_ALIGN_CENTER, percent_font, false, 0);
    gfx_label_set_text(ota_progress_percent_, "0%");

    constexpr int kTrackW = 304;
    constexpr int kTrackH = 8;
    gfx_obj_align(ota_progress_track_, GFX_ALIGN_CENTER, 0, 22);
    StylePetMetricBarStrip(ota_progress_track_, kTrackW, kTrackH, 0x333333, bar_font);

    gfx_obj_align(ota_progress_fill_, GFX_ALIGN_TOP_LEFT, (width_ - kTrackW) / 2, (height_ / 2) + 22 - kTrackH / 2);
    StylePetMetricBarStrip(ota_progress_fill_, 0, kTrackH, 0x2BFF80, bar_font);

    gfx_obj_align(ota_progress_detail_, GFX_ALIGN_CENTER, 0, 58);
    StyleIntimacyLabel(ota_progress_detail_, width_ - 32, 64, 0xD0D0D0, GFX_TEXT_ALIGN_CENTER, cjk_font, false, 0);
    gfx_label_set_long_mode(ota_progress_detail_, GFX_LABEL_LONG_WRAP);
    gfx_label_set_text(ota_progress_detail_, "");

    SetOtaProgressUiVisible(false);
}

void EmoteDisplay::SetOtaProgressUiVisible(bool visible)
{
    if (ota_progress_bg_) gfx_obj_set_visible(ota_progress_bg_, visible);
    if (ota_progress_title_) gfx_obj_set_visible(ota_progress_title_, visible);
    if (ota_progress_percent_) gfx_obj_set_visible(ota_progress_percent_, visible);
    if (ota_progress_track_) gfx_obj_set_visible(ota_progress_track_, visible);
    if (ota_progress_fill_) gfx_obj_set_visible(ota_progress_fill_, visible);
    if (ota_progress_detail_) gfx_obj_set_visible(ota_progress_detail_, visible);
}

void EmoteDisplay::PrepareExclusiveOtaProgressUnderLock()
{
    ClearPowerOverlayUnderLock();
    ClearWifiConfigHint();
    ClearDefaultEmoteUiTransientText();
    HideRingMenuImmediateUnderLock();
    SetWifiQrUiVisible(false);
    SetDefaultEmoteUiVisible(false);
    SetBatteryIconsLayerVisible(false);

    if (music_notice_timer_) {
        esp_timer_stop(music_notice_timer_);
    }
    if (picture_anim_timer_) {
        esp_timer_stop(picture_anim_timer_);
    }
    if (picture_loop_timer_) {
        esp_timer_stop(picture_loop_timer_);
    }
    if (music_tick_timer_) {
        esp_timer_stop(music_tick_timer_);
    }
    if (music_ui_guard_timer_) {
        esp_timer_stop(music_ui_guard_timer_);
    }

    DismissMusicPageLayerInternal();
    DismissClockPageLayerInternal();
    DismissHourglassPageLayerInternal();
    DismissIntimacyPageInternal(false);

    picture_page_visible_ = false;
    picture_info_visible_ = false;
    SetPictureLayerVisible(false);
    SetPictureInfoVisible(false);

    settings_page_visible_ = false;
    settings_about_visible_ = false;
    settings_wifi_visible_ = false;
    settings_wifi_detail_visible_ = false;
    settings_volume_visible_ = false;
    settings_brightness_visible_ = false;
    settings_language_visible_ = false;
    if (settings_page_bg_) gfx_obj_set_visible(settings_page_bg_, false);
    if (settings_title_label_) gfx_obj_set_visible(settings_title_label_, false);
    if (settings_back_label_) gfx_obj_set_visible(settings_back_label_, false);
    if (settings_hint_label_) gfx_obj_set_visible(settings_hint_label_, false);
    if (settings_realtime_row_label_) gfx_obj_set_visible(settings_realtime_row_label_, false);
    if (settings_doa_row_label_) gfx_obj_set_visible(settings_doa_row_label_, false);
    if (settings_wifi_row_label_) gfx_obj_set_visible(settings_wifi_row_label_, false);
    if (settings_mute_row_label_) gfx_obj_set_visible(settings_mute_row_label_, false);
    if (settings_power_save_row_label_) gfx_obj_set_visible(settings_power_save_row_label_, false);
    if (settings_brightness_row_label_) gfx_obj_set_visible(settings_brightness_row_label_, false);
    if (settings_gyro_row_label_) gfx_obj_set_visible(settings_gyro_row_label_, false);
    if (settings_head_touch_row_label_) gfx_obj_set_visible(settings_head_touch_row_label_, false);
    if (settings_language_row_label_) gfx_obj_set_visible(settings_language_row_label_, false);
    if (settings_about_row_label_) gfx_obj_set_visible(settings_about_row_label_, false);
    if (settings_battery_label_) gfx_obj_set_visible(settings_battery_label_, false);
    if (settings_volume_track_) gfx_obj_set_visible(settings_volume_track_, false);
    if (settings_volume_indicator_) gfx_obj_set_visible(settings_volume_indicator_, false);
    if (settings_volume_knob_) gfx_obj_set_visible(settings_volume_knob_, false);
    if (settings_info_value_0_) gfx_obj_set_visible(settings_info_value_0_, false);
    if (settings_info_value_1_) gfx_obj_set_visible(settings_info_value_1_, false);
    if (settings_info_value_2_) gfx_obj_set_visible(settings_info_value_2_, false);
    if (settings_info_value_3_) gfx_obj_set_visible(settings_info_value_3_, false);
    if (settings_info_value_4_) gfx_obj_set_visible(settings_info_value_4_, false);
    if (settings_info_value_5_) gfx_obj_set_visible(settings_info_value_5_, false);
    if (settings_info_value_6_) gfx_obj_set_visible(settings_info_value_6_, false);

    telnet_dictation_page_visible_ = false;
    telnet_dictation_listening_ = false;
    telnet_dictation_has_content_ = false;
    SetListenAnimTransmitting(telnet_dictation_listen_anim_, false);
    if (telnet_dictation_bg_) gfx_obj_set_visible(telnet_dictation_bg_, false);
    if (telnet_dictation_title_) gfx_obj_set_visible(telnet_dictation_title_, false);
    if (telnet_dictation_hint_) gfx_obj_set_visible(telnet_dictation_hint_, false);
    if (telnet_dictation_target_) gfx_obj_set_visible(telnet_dictation_target_, false);
    if (telnet_dictation_back_) gfx_obj_set_visible(telnet_dictation_back_, false);
    if (telnet_dictation_toggle_) gfx_obj_set_visible(telnet_dictation_toggle_, false);
    if (telnet_dictation_mode_sub_) gfx_obj_set_visible(telnet_dictation_mode_sub_, false);
    if (telnet_dictation_mode_inj_) gfx_obj_set_visible(telnet_dictation_mode_inj_, false);
    if (telnet_dictation_enter_) gfx_obj_set_visible(telnet_dictation_enter_, false);
    if (telnet_dictation_clear_) gfx_obj_set_visible(telnet_dictation_clear_, false);
    if (telnet_dictation_listen_anim_) gfx_obj_set_visible(telnet_dictation_listen_anim_, false);

    openclaw_page_visible_ = false;
    openclaw_mic_active_ = false;
    openclaw_hint_text_.clear();
    SetListenAnimTransmitting(openclaw_listen_anim_, false);
    if (openclaw_bg_) gfx_obj_set_visible(openclaw_bg_, false);
    if (openclaw_title_) gfx_obj_set_visible(openclaw_title_, false);
    if (openclaw_back_) gfx_obj_set_visible(openclaw_back_, false);
    if (openclaw_toggle_) gfx_obj_set_visible(openclaw_toggle_, false);
    if (openclaw_hint_) {
        gfx_label_set_text(openclaw_hint_, "");
        gfx_obj_set_visible(openclaw_hint_, false);
    }
    if (openclaw_listen_anim_) gfx_obj_set_visible(openclaw_listen_anim_, false);

    home_chat_visible_ = false;
    wifi_qr_page_visible_ = false;
    ring_menu_visible_ = false;
    ring_menu_show_pending_ = false;
    ring_menu_pending_animate_from_bottom_ = false;
    hourglass_ui_hidden_for_ring_ = false;

    if (startup_status_label_) {
        gfx_obj_set_visible(startup_status_label_, false);
        gfx_label_set_text(startup_status_label_, "");
    }
    if (boot_anim_) {
        gfx_anim_stop(boot_anim_);
        gfx_obj_set_visible(boot_anim_, false);
    }
}

void EmoteDisplay::ShowOtaProgress(int progress, size_t speed, const char* message)
{
    ESP_LOGI(TAG, "ShowOtaProgress: %d%% %uKB/s %s", progress, static_cast<unsigned>(speed / 1024),
             message ? message : "");
    if (emote_handle_ == nullptr) {
        return;
    }
    progress = std::max(0, std::min(100, progress));

    DisplayLockGuard lock(this);
    BuildOtaProgressUi();
    if (ota_progress_bg_ == nullptr) {
        return;
    }

    PrepareExclusiveOtaProgressUnderLock();

    char percent_text[16];
    std::snprintf(percent_text, sizeof(percent_text), "%d%%", progress);
    gfx_label_set_text(ota_progress_percent_, percent_text);

    constexpr int kTrackW = 304;
    constexpr int kTrackH = 8;
    int fill_w = (kTrackW * progress) / 100;
    if (progress > 0 && fill_w < 2) {
        fill_w = 2;
    }
    gfx_obj_set_size(ota_progress_fill_, static_cast<uint16_t>(fill_w), static_cast<uint16_t>(kTrackH));

    char detail_text[96];
    const char* stage = (message && message[0]) ? message : Lang::Strings::OTA_DOWNLOADING;
    char speed_text[48];
    std::snprintf(speed_text, sizeof(speed_text), Lang::Strings::OTA_DOWNLOAD_SPEED_FMT,
                  static_cast<unsigned>(speed / 1024));
    std::snprintf(detail_text, sizeof(detail_text), "%s\n%s", stage, speed_text);
    gfx_label_set_text(ota_progress_detail_, detail_text);

    if (gfx_core_handle_) {
        gfx_emote_raise_child(gfx_core_handle_, ota_progress_bg_);
        gfx_emote_raise_child(gfx_core_handle_, ota_progress_title_);
        gfx_emote_raise_child(gfx_core_handle_, ota_progress_percent_);
        gfx_emote_raise_child(gfx_core_handle_, ota_progress_track_);
        gfx_emote_raise_child(gfx_core_handle_, ota_progress_fill_);
        gfx_emote_raise_child(gfx_core_handle_, ota_progress_detail_);
    }
    SetOtaProgressUiVisible(true);
    emote_notify_all_refresh(emote_handle_);
}

void EmoteDisplay::HideOtaProgress()
{
    ESP_LOGI(TAG, "HideOtaProgress");
    if (emote_handle_ == nullptr) {
        return;
    }

    DisplayLockGuard lock(this);
    SetOtaProgressUiVisible(false);
    SetDefaultEmoteUiVisible(true);
    UpdateStatusBar(true);
    emote_notify_all_refresh(emote_handle_);
}

bool EmoteDisplay::ShowBootAnimation()
{
    if (emote_handle_ == nullptr || boot_animation_running_) {
        return false;
    }

    {
        DisplayLockGuard lock(this);
        ClearPowerOverlayUnderLock();

        emoji_data_t* boot = nullptr;
        if (!HasBootAnimationAsset(emote_handle_) ||
            emote_get_emoji_data_by_name(emote_handle_, "boot", &boot) != ESP_OK ||
            !boot || !boot->data || boot->size == 0) {
            ESP_LOGW(TAG, "boot.eaf not found in emoji assets");
            emote_notify_all_refresh(emote_handle_);
            return false;
        }

        if (boot_anim_ == nullptr) {
            boot_anim_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_ANIM, "xz_boot_anim");
            if (boot_anim_ == nullptr) {
                ESP_LOGE(TAG, "Failed to create boot animation object");
                return false;
            }
        }

        if (gfx_anim_set_src(boot_anim_, boot->data, boot->size) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to set boot.eaf animation source");
            return false;
        }

        const uint32_t fps = boot->fps > 0 ? static_cast<uint32_t>(boot->fps) : 10u;
        gfx_anim_set_segment(boot_anim_, 0, 0xFFFF, fps, false);
        gfx_anim_set_auto_mirror(boot_anim_, false);
        gfx_obj_align(boot_anim_, GFX_ALIGN_CENTER, 0, 0);

        ClearDefaultEmoteUiTransientText();
        HideRingMenuImmediateUnderLock();
        SetWifiQrUiVisible(false);
        SetDefaultEmoteUiVisible(false);
        ClearPowerOverlayUnderLock();
        if (startup_status_label_) {
            gfx_obj_set_visible(startup_status_label_, false);
            gfx_label_set_text(startup_status_label_, "");
        }
        gfx_obj_set_visible(boot_anim_, true);
        gfx_anim_start(boot_anim_);
        emote_notify_all_refresh(emote_handle_);

        boot_animation_running_ = true;
        boot_animation_finished_ = false;
        if (xTaskCreate(&EmoteDisplay::BootAnimationTask, "boot_anim", 4096, this, 4, nullptr) != pdPASS) {
            ESP_LOGE(TAG, "Failed to create boot animation task");
            gfx_anim_stop(boot_anim_);
            gfx_obj_set_visible(boot_anim_, false);
            boot_animation_running_ = false;
            boot_animation_finished_ = true;
            return false;
        }
    }

    return true;
}

void EmoteDisplay::BootAnimationTask(void* arg)
{
    auto* self = static_cast<EmoteDisplay*>(arg);
    if (self == nullptr) {
        vTaskDelete(nullptr);
        return;
    }

    ESP_LOGI(TAG, "Show boot animation: boot.eaf via gfx_anim");
    vTaskDelay(pdMS_TO_TICKS(kBootAnimationDurationMs));

    if (self->emote_handle_ && emote_lock(self->emote_handle_) == ESP_OK) {
        if (self->boot_anim_ != nullptr) {
            gfx_anim_stop(self->boot_anim_);
        }
        emote_unlock(self->emote_handle_);
        emote_notify_all_refresh(self->emote_handle_);
    }

    vTaskDelay(pdMS_TO_TICKS(kBootLastFrameHoldMs));

    if (self->emote_handle_ && emote_lock(self->emote_handle_) == ESP_OK) {
        if (self->boot_anim_ != nullptr) {
            gfx_obj_set_visible(self->boot_anim_, false);
        }
        emote_unlock(self->emote_handle_);
        emote_notify_all_refresh(self->emote_handle_);
    }

    self->boot_animation_running_ = false;
    self->boot_animation_finished_ = true;
    const bool show_connecting = self->boot_pending_connecting_status_;
    self->boot_pending_connecting_status_ = false;
    if (show_connecting) {
        self->ShowStartupStatus(Lang::Strings::CONNECTING);
    } else if (!self->startup_status_text_.empty()) {
        const std::string status = self->startup_status_text_;
        self->ShowStartupStatus(status.c_str());
    }
    vTaskDelete(nullptr);
}

void EmoteDisplay::ShowQRCode(const char* url, const char* device_name)
{
    ESP_LOGI(TAG, "ShowQRCode: %s", url ? url : "");
    if (emote_handle_ == nullptr || url == nullptr || url[0] == '\0') {
        return;
    }

    DisplayLockGuard lock(this);
    wifi_qr_page_visible_ = true;
    home_chat_visible_ = false;
    wifi_config_hint_active_ = false;
    SetSuccessScreenUiVisible(false);
    BuildWifiQrUi();
    ClearDefaultEmoteUiTransientText();
    HideRingMenuImmediateUnderLock();
    SetDefaultEmoteUiVisible(false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_DEFAULT_LABEL, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_CLOCK_LABEL, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_LISTEN_ANIM, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_QRCODE, false);
    SetBatteryIconsLayerVisible(false);
    SetWifiQrUiVisible(true);
    if (wifi_qrcode_) {
        gfx_qrcode_set_data(wifi_qrcode_, url);
    }
    if (wifi_qr_device_) {
        gfx_label_set_text(wifi_qr_device_, (device_name != nullptr && device_name[0] != '\0') ? device_name : "");
    }
    emote_notify_all_refresh(emote_handle_);
}

void EmoteDisplay::HideQRCode()
{
    ESP_LOGI(TAG, "HideQRCode");
    if (emote_handle_ == nullptr) {
        return;
    }

    DisplayLockGuard lock(this);
    wifi_qr_page_visible_ = false;
    SetWifiQrUiVisible(false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_QRCODE, false);
    ClearDefaultEmoteUiTransientText();
    emote_notify_all_refresh(emote_handle_);
}

void EmoteDisplay::ReleaseWifiQrUi()
{
    if (emote_handle_ == nullptr) {
        return;
    }

    DisplayLockGuard lock(this);
    wifi_qr_page_visible_ = false;
    wifi_config_hint_active_ = false;
    SetWifiQrUiVisible(false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_QRCODE, false);
    auto delete_obj = [](gfx_obj_t*& obj) {
        if (obj != nullptr) {
            gfx_obj_delete(obj);
            obj = nullptr;
        }
    };
    delete_obj(wifi_qr_bg_);
    delete_obj(wifi_qr_title_);
    delete_obj(wifi_qrcode_);
    delete_obj(wifi_qr_device_);
    delete_obj(wifi_qr_hint_);
    emote_notify_all_refresh(emote_handle_);
    ESP_LOGI(TAG, "ReleaseWifiQrUi: provisioning QR widgets released");
}

void EmoteDisplay::BuildWifiQrUi()
{
    if (wifi_qrcode_ != nullptr) {
        return;
    }

    const void* cjk_font = GetClockCjkFont();
    if (cjk_font == nullptr) {
        cjk_font = &font_puhui_basic_20_4;
    }
    const void* small_font = &font_puhui_basic_20_4;

    wifi_qr_bg_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_wifi_qr_bg");
    wifi_qr_title_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_wifi_qr_title");
    wifi_qrcode_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_QRCODE, "xiaozhi_wifi_qrcode");
    wifi_qr_device_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_wifi_qr_device");
    wifi_qr_hint_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_wifi_qr_hint");

    if (!wifi_qr_bg_ || !wifi_qr_title_ || !wifi_qrcode_ || !wifi_qr_device_ || !wifi_qr_hint_) {
        ESP_LOGE(TAG, "BuildWifiQrUi: failed to create QR provisioning UI");
        return;
    }

    gfx_obj_align(wifi_qr_bg_, GFX_ALIGN_TOP_LEFT, 0, 0);
    StyleIntimacyLabel(wifi_qr_bg_, width_, height_, 0x071225, GFX_TEXT_ALIGN_CENTER, small_font, true, 0x071225);
    gfx_label_set_text(wifi_qr_bg_, " ");

    gfx_obj_align(wifi_qr_title_, GFX_ALIGN_TOP_MID, 0, 40);
    StyleIntimacyLabel(wifi_qr_title_, 260, 32, 0xFFFFFF, GFX_TEXT_ALIGN_CENTER, cjk_font, false, 0);
    gfx_label_set_text(wifi_qr_title_, Lang::Strings::WIFI_QR_TITLE);

    gfx_qrcode_set_size(wifi_qrcode_, 178);
    gfx_qrcode_set_color(wifi_qrcode_, GFX_COLOR_HEX(0x000000));
    gfx_qrcode_set_bg_color(wifi_qrcode_, GFX_COLOR_HEX(0xFFFFFF));
    gfx_qrcode_set_ecc(wifi_qrcode_, GFX_QRCODE_ECC_LOW);
    gfx_obj_align(wifi_qrcode_, GFX_ALIGN_TOP_MID, 0, 86);

    gfx_obj_align(wifi_qr_device_, GFX_ALIGN_TOP_MID, 0, 274);
    StyleIntimacyLabel(wifi_qr_device_, 260, 22, 0x45E6FF, GFX_TEXT_ALIGN_CENTER, small_font, false, 0);
    gfx_label_set_long_mode(wifi_qr_device_, GFX_LABEL_LONG_SCROLL);

    gfx_obj_align(wifi_qr_hint_, GFX_ALIGN_TOP_MID, 0, 296);
    StyleIntimacyLabel(wifi_qr_hint_, 280, 52, 0xC8D3E0, GFX_TEXT_ALIGN_CENTER, cjk_font, false, 0);
    gfx_label_set_text(wifi_qr_hint_, Lang::Strings::WIFI_QR_HINT);

    SetWifiQrUiVisible(false);
}

void EmoteDisplay::SetWifiQrUiVisible(bool visible)
{
    if (wifi_qr_bg_) gfx_obj_set_visible(wifi_qr_bg_, visible);
    if (wifi_qr_title_) gfx_obj_set_visible(wifi_qr_title_, visible);
    if (wifi_qrcode_) gfx_obj_set_visible(wifi_qrcode_, visible);
    if (wifi_qr_device_) gfx_obj_set_visible(wifi_qr_device_, visible);
    if (wifi_qr_hint_) gfx_obj_set_visible(wifi_qr_hint_, visible);
}

void EmoteDisplay::SetPowerSaveMode(bool on)
{
    ESP_LOGI(TAG, "SetPowerSaveMode: %s", on ? "ON" : "OFF");
    if (!emote_handle_) {
        return;
    }
}

void EmoteDisplay::SetPreviewImage(const void* image)
{
    if (image) {
        ESP_LOGI(TAG, "SetPreviewImage: Preview image not supported, using default icon");
    }
}

void EmoteDisplay::SetupUI()
{
    Display::SetupUI();
    
    if (!emote_handle_ || !gfx_core_handle_) {
        ESP_LOGW(TAG, "SetupUI: emote or gfx handle missing");
        return;
    }

    {
        EmoteLockGuard lk(emote_handle_);
        SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_CLOCK_LABEL, true);
        if (!lk.ok()) {
            ESP_LOGW(TAG, "SetupUI: emote_lock failed");
            return;
        }
        SetDefaultEmoteUiVisible(true);
        UpdateStatusBar(true);
        emote_notify_all_refresh(emote_handle_);
    }

    // Restore alarms saved in NVS, then start the background scheduler. The
    // scheduler runs regardless of which page is currently visible so alarms
    // still fire when the user is on the chat / music / main pages.
    LoadAlarmsFromNvs();
    StartAlarmTicker();

    // Restore pet metrics (best-effort).
    {
        Settings s("ui", false);
        intimacy_value_ = std::max(0, std::min(100, static_cast<int>(s.GetInt("intimacy", 0))));
        intimacy_tier_ = s.GetString("intimacy_tier", "");
        intimacy_updated_at_ = s.GetString("intimacy_ts", "");
        pet_emotion_show_ = s.GetInt("pet_em_show", -1);
        pet_emotion_tier_ = s.GetString("pet_em_tier", "");
        pet_vitality_value_ = s.GetInt("pet_vitality", -1);
        pet_device_id_ = s.GetString("pet_device_id", "");
    }
}

// music page implementation moved to emote_music_page.cc

void EmoteDisplay::SetIntimacy(const int value)
{
    const int clamped = std::max(0, std::min(100, value));
    intimacy_value_ = clamped;
    {
        Settings s("ui", true);
        s.SetInt("intimacy", clamped);
    }
    UpdateIntimacyUi();
}

void EmoteDisplay::SetIntimacyTier(const char* tier)
{
    intimacy_tier_ = (tier != nullptr) ? std::string(tier) : std::string();
    {
        Settings s("ui", true);
        s.SetString("intimacy_tier", intimacy_tier_);
    }
    UpdateIntimacyUi();
}

void EmoteDisplay::SetIntimacyUpdatedAt(const char* iso_time)
{
    intimacy_updated_at_ = (iso_time != nullptr) ? std::string(iso_time) : std::string();
    {
        Settings s("ui", true);
        s.SetString("intimacy_ts", intimacy_updated_at_);
    }
    UpdateIntimacyUi();
}

void EmoteDisplay::SetPetEmotion(const int show, const char* tier)
{
    pet_emotion_show_ = show;
    pet_emotion_tier_ = (tier != nullptr) ? std::string(tier) : std::string();
    {
        Settings s("ui", true);
        if (show >= 0) {
            s.SetInt("pet_em_show", std::max(0, std::min(100, show)));
        }
        s.SetString("pet_em_tier", pet_emotion_tier_);
    }
    UpdateIntimacyUi();
}

void EmoteDisplay::SetPetVitality(const int value)
{
    pet_vitality_value_ = value;
    {
        Settings s("ui", true);
        if (value >= 0) {
            s.SetInt("pet_vitality", std::max(0, std::min(100, value)));
        }
    }
    UpdateIntimacyUi();
}

void EmoteDisplay::SetPetDeviceId(const char* device_id)
{
    pet_device_id_ = (device_id != nullptr) ? std::string(device_id) : std::string();
    {
        Settings s("ui", true);
        s.SetString("pet_device_id", pet_device_id_);
    }
    UpdateIntimacyUi();
}

void EmoteDisplay::BuildIntimacyUi()
{
    // Use last row percent label as "fully built" marker — partial failures must retry (create_obj_by_name
    // returns existing handles on retry). Guarding on intimacy_title_label_ alone deadlocks after a partial build.
    if (!emote_handle_ || pet_metric_pct_label_[0] != nullptr) {
        return;
    }
    intimacy_title_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_intimacy_title");
    intimacy_back_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_intimacy_back");
    char obj_name[28];
    for (size_t i = 0; i < kPetMetricRows; ++i) {
        std::snprintf(obj_name, sizeof(obj_name), "xiaozhi_pt_ic%u", static_cast<unsigned>(i));
        pet_metric_icon_img_[i] = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_IMAGE, obj_name);
        std::snprintf(obj_name, sizeof(obj_name), "xiaozhi_pt_tt%u", static_cast<unsigned>(i));
        pet_metric_title_label_[i] = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, obj_name);
        std::snprintf(obj_name, sizeof(obj_name), "xiaozhi_pt_pc%u", static_cast<unsigned>(i));
        pet_metric_pct_label_[i] = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, obj_name);
        std::snprintf(obj_name, sizeof(obj_name), "xiaozhi_pt_tr%u", static_cast<unsigned>(i));
        pet_metric_bar_track_[i] = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, obj_name);
        std::snprintf(obj_name, sizeof(obj_name), "xiaozhi_pt_fl%u", static_cast<unsigned>(i));
        pet_metric_bar_fill_[i] = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, obj_name);
        std::snprintf(obj_name, sizeof(obj_name), "xiaozhi_pt_sb%u", static_cast<unsigned>(i));
        pet_metric_sub_label_[i] = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, obj_name);
    }
    intimacy_device_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_intimacy_dev");
    intimacy_hint_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_intimacy_hint");

    bool all_ok = intimacy_title_label_ && intimacy_back_label_ && intimacy_device_label_ && intimacy_hint_label_;
    for (size_t i = 0; i < kPetMetricRows; ++i) {
        all_ok = all_ok && pet_metric_icon_img_[i] && pet_metric_title_label_[i] && pet_metric_pct_label_[i] &&
                 pet_metric_bar_track_[i] && pet_metric_bar_fill_[i] && pet_metric_sub_label_[i];
    }
    if (!all_ok) {
        ESP_LOGE(TAG, "BuildIntimacyUi: failed to create intimacy ui objects");
        return;
    }

    const void* cjk_font = GetClockCjkFont();
    const void* bar_font  = &font_puhui_basic_20_4;

    gfx_obj_align(intimacy_title_label_, GFX_ALIGN_TOP_MID, 0, kIntimacyTitleTopY);
    StyleIntimacyLabel(intimacy_title_label_, 240, 31, 0xFFFFFF, GFX_TEXT_ALIGN_CENTER, cjk_font, false, 0);
    gfx_label_set_text(intimacy_title_label_, Lang::Strings::PET_STATUS_TITLE);

    gfx_obj_align(intimacy_back_label_, GFX_ALIGN_TOP_MID, 0, kIntimacyBackBtnTopY);
    StyleIntimacyLabel(intimacy_back_label_, kIntimacyBackBtnW, kIntimacyBackBtnH, 0x3DC9F0,
                       GFX_TEXT_ALIGN_CENTER, cjk_font, true, 0x12161E);
    gfx_label_set_text(intimacy_back_label_, Lang::Strings::UI_BACK_HOME);

    for (size_t i = 0; i < kPetMetricRows; ++i) {
        TryLoadPetMetricIcon(emote_handle_, pet_metric_icon_img_[i], kPetIconAssetNames[i],
                             &pet_metric_icon_cache_[i], &pet_metric_icon_dsc_[i]);
        gfx_obj_set_size(pet_metric_icon_img_[i], kPetIconSize, kPetIconSize);

        const int base_y = kPetMetricStartY + static_cast<int>(i) * kPetMetricRowH;
        gfx_obj_align(pet_metric_icon_img_[i], GFX_ALIGN_TOP_LEFT, kPetIconPadX, base_y);

        gfx_obj_align(pet_metric_title_label_[i], GFX_ALIGN_TOP_LEFT, kPetIconPadX + kPetIconSize + kPetIconTitleGap, base_y + 2);
        StyleIntimacyLabel(pet_metric_title_label_[i], 120, 26, 0xC0C7D1, GFX_TEXT_ALIGN_LEFT, cjk_font, false, 0);
        gfx_label_set_text(pet_metric_title_label_[i], PetRowTitle(i));

        gfx_obj_align(pet_metric_pct_label_[i], GFX_ALIGN_TOP_RIGHT, -kPetPageHInset, base_y + 2);
        gfx_obj_set_size(pet_metric_pct_label_[i], 96, 30);
        gfx_label_set_long_mode(pet_metric_pct_label_[i], GFX_LABEL_LONG_CLIP);
        gfx_label_set_text_align(pet_metric_pct_label_[i], GFX_TEXT_ALIGN_RIGHT);
        gfx_label_set_vertical_align(pet_metric_pct_label_[i], 1);
        gfx_label_set_color(pet_metric_pct_label_[i], GFX_COLOR_HEX(0xF1F3F7));
        gfx_label_set_font(pet_metric_pct_label_[i], const_cast<void*>(cjk_font));

        const int bar_w = width_ - 2 * kPetPageHInset;
        gfx_obj_align(pet_metric_bar_track_[i], GFX_ALIGN_TOP_MID, 0, base_y + kPetBarTopOfs);
        StylePetMetricBarStrip(pet_metric_bar_track_[i], bar_w, kPetBarH, kPetBarTrackBg, bar_font);

        gfx_obj_align(pet_metric_bar_fill_[i], GFX_ALIGN_TOP_LEFT, kPetPageHInset, base_y + kPetBarTopOfs);
        StylePetMetricBarStrip(pet_metric_bar_fill_[i], std::max(1, bar_w * 50 / 100), kPetBarH, kPetBarFillBg,
                               bar_font);

        gfx_obj_align(pet_metric_sub_label_[i], GFX_ALIGN_TOP_MID, 0,
                       base_y + kPetBarTopOfs + kPetBarH + kPetBarSubGap);
        gfx_obj_set_size(pet_metric_sub_label_[i], width_ - 2 * kPetPageHInset, 16);
        gfx_label_set_long_mode(pet_metric_sub_label_[i], GFX_LABEL_LONG_SCROLL);
        gfx_label_set_text_align(pet_metric_sub_label_[i], GFX_TEXT_ALIGN_CENTER);
        gfx_label_set_vertical_align(pet_metric_sub_label_[i], 1);
        gfx_label_set_color(pet_metric_sub_label_[i], GFX_COLOR_HEX(0xA8B0BC));
        gfx_label_set_font(pet_metric_sub_label_[i], const_cast<void*>(cjk_font));
    }

    gfx_obj_align(intimacy_hint_label_, GFX_ALIGN_TOP_MID, 0, kIntimacyHintTopY);
    gfx_obj_set_size(intimacy_hint_label_, width_ - 2 * kPetPageHInset, kIntimacyHintH);
    gfx_label_set_text_align(intimacy_hint_label_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_vertical_align(intimacy_hint_label_, 1);
    gfx_label_set_color(intimacy_hint_label_, GFX_COLOR_HEX(0xA8B0BC));
    gfx_label_set_font(intimacy_hint_label_, const_cast<void*>(cjk_font));
    gfx_label_set_long_mode(intimacy_hint_label_, GFX_LABEL_LONG_SCROLL);

    gfx_obj_align(intimacy_device_label_, GFX_ALIGN_TOP_MID, 0, kIntimacyDeviceTopY);
    gfx_obj_set_size(intimacy_device_label_, width_ - 2 * kPetPageHInset, kIntimacyDeviceH);
    gfx_label_set_long_mode(intimacy_device_label_, GFX_LABEL_LONG_SCROLL);
    gfx_label_set_text_align(intimacy_device_label_, GFX_TEXT_ALIGN_CENTER);
    gfx_label_set_vertical_align(intimacy_device_label_, 1);
    gfx_label_set_color(intimacy_device_label_, GFX_COLOR_HEX(0x8896A8));
    gfx_label_set_font(intimacy_device_label_, const_cast<void*>(cjk_font));

    SetIntimacyUiVisible(false);
    UpdateIntimacyUi();
}

void EmoteDisplay::UpdateIntimacyUi()
{
    if (!emote_handle_ || !pet_metric_pct_label_[0]) {
        return;
    }

    char pct0[16];
    char pct1[16];
    char pct2[16];
    std::snprintf(pct0, sizeof(pct0), "%d%%", std::max(0, std::min(100, intimacy_value_)));
    if (pet_emotion_show_ < 0) {
        pct1[0] = '\xe2';
        pct1[1] = '\x80';
        pct1[2] = '\x94';
        pct1[3] = '\0';
    } else {
        std::snprintf(pct1, sizeof(pct1), "%d%%", std::max(0, std::min(100, pet_emotion_show_)));
    }
    if (pet_vitality_value_ < 0) {
        pct2[0] = '\xe2';
        pct2[1] = '\x80';
        pct2[2] = '\x94';
        pct2[3] = '\0';
    } else {
        std::snprintf(pct2, sizeof(pct2), "%d%%", std::max(0, std::min(100, pet_vitality_value_)));
    }

    gfx_label_set_text(pet_metric_pct_label_[0], pct0);
    gfx_label_set_text(pet_metric_pct_label_[1], pct1);
    gfx_label_set_text(pet_metric_pct_label_[2], pct2);

    const int bar_w = width_ - 2 * kPetPageHInset;
    const int i0 = std::max(0, std::min(100, intimacy_value_));
    const int eb = pet_emotion_show_ >= 0 ? std::max(0, std::min(100, pet_emotion_show_)) : 0;
    const int vb = pet_vitality_value_ >= 0 ? std::max(0, std::min(100, pet_vitality_value_)) : 0;
    UpdatePetMetricBarFill(pet_metric_bar_fill_[0], i0, bar_w, kPetBarH);
    UpdatePetMetricBarFill(pet_metric_bar_fill_[1], eb, bar_w, kPetBarH);
    UpdatePetMetricBarFill(pet_metric_bar_fill_[2], vb, bar_w, kPetBarH);

    gfx_label_set_text(pet_metric_sub_label_[0], TranslatePetTier(intimacy_tier_));
    gfx_label_set_text(pet_metric_sub_label_[1], TranslatePetTier(pet_emotion_tier_));
    gfx_label_set_text(pet_metric_sub_label_[2], "");

    if (intimacy_hint_label_ != nullptr) {
        if (!intimacy_updated_at_.empty()) {
            std::string hint = Lang::Strings::PET_UPDATED_FMT;
            hint += intimacy_updated_at_;
            gfx_label_set_text(intimacy_hint_label_, hint.c_str());
        } else {
            gfx_label_set_text(intimacy_hint_label_, "");
        }
    }

    if (intimacy_device_label_ != nullptr) {
        if (!pet_device_id_.empty()) {
            char dev_buf[160];
            std::snprintf(dev_buf, sizeof(dev_buf), Lang::Strings::PET_DEVICE_FMT, pet_device_id_.c_str());
            gfx_label_set_text(intimacy_device_label_, dev_buf);
        } else {
            gfx_label_set_text(intimacy_device_label_, "");
        }
    }
}

void EmoteDisplay::SetIntimacyUiVisible(const bool visible)
{
    intimacy_ui_on_screen_ = visible;
    if (intimacy_title_label_) gfx_obj_set_visible(intimacy_title_label_, visible);
    if (intimacy_back_label_) gfx_obj_set_visible(intimacy_back_label_, visible);
    for (size_t i = 0; i < kPetMetricRows; ++i) {
        if (pet_metric_icon_img_[i]) gfx_obj_set_visible(pet_metric_icon_img_[i], visible);
        if (pet_metric_title_label_[i]) gfx_obj_set_visible(pet_metric_title_label_[i], visible);
        if (pet_metric_pct_label_[i]) gfx_obj_set_visible(pet_metric_pct_label_[i], visible);
        if (pet_metric_bar_track_[i]) gfx_obj_set_visible(pet_metric_bar_track_[i], visible);
        if (pet_metric_bar_fill_[i]) gfx_obj_set_visible(pet_metric_bar_fill_[i], visible);
        if (pet_metric_sub_label_[i]) gfx_obj_set_visible(pet_metric_sub_label_[i], visible);
    }
    if (intimacy_hint_label_) gfx_obj_set_visible(intimacy_hint_label_, visible);
    if (intimacy_device_label_) gfx_obj_set_visible(intimacy_device_label_, visible);
    if (visible) {
        UpdateIntimacyUi();
    }
}

void EmoteDisplay::DismissIntimacyPageInternal(const bool restore_main_emote_ui)
{
    if (!emote_handle_) {
        return;
    }
    intimacy_page_visible_ = false;
    SetIntimacyUiVisible(false);
    if (restore_main_emote_ui) {
        SetDefaultEmoteUiVisible(true);
        UpdateStatusBar(true);
    }
}

void EmoteDisplay::ShowIntimacyPage(const bool show)
{
    if (!emote_handle_) {
        if (!show) {
            intimacy_page_visible_ = false;
            intimacy_ui_on_screen_ = false;
        }
        return;
    }
    EmoteLockGuard lk(emote_handle_);
    if (!lk.ok()) {
        if (!show) {
            Application::GetInstance().Schedule([this]() { ShowIntimacyPage(false); });
        }
        return;
    }
    if (!show && !intimacy_page_visible_ && !intimacy_ui_on_screen_ && pet_metric_pct_label_[0] == nullptr) {
        return;
    }
    BuildIntimacyUi();
    if (show) {
        home_chat_visible_ = false;
        if (pet_metric_pct_label_[0] == nullptr) {
            ESP_LOGE(TAG, "ShowIntimacyPage: intimacy UI not built; keeping main UI visible");
            intimacy_page_visible_ = false;
            SetDefaultEmoteUiVisible(true);
            UpdateStatusBar(true);
            emote_notify_all_refresh(emote_handle_);
            return;
        }
        DismissMusicPageLayerInternal();
        DismissClockPageLayerInternal();
        intimacy_page_visible_ = true;
        SetIntimacyUiVisible(true);
        // Hide other fullscreen/non-default pages if needed.
        SetDefaultEmoteUiVisible(false);
        SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_CLOCK_LABEL, false);
        if (IsRingMenuVisible()) {
            HideRingMenuImmediateUnderLock();
        }
        Application::GetInstance().GetAudioService().EnableWakeWordDetection(false);
    } else {
        DismissIntimacyPageInternal();
    }
    emote_notify_all_refresh(emote_handle_);
}

bool EmoteDisplay::HandleIntimacyTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey)
{
    if (!IsIntimacyPageVisible() || !emote_handle_) {
        return false;
    }

    const int tx = (ex >= 0) ? ex : sx;
    const int ty = (ey >= 0) ? ey : sy;
    if (tx < 0 || ty < 0) {
        return false;
    }

    const int adx = sdx >= 0 ? sdx : -sdx;
    const int ady = sdy >= 0 ? sdy : -sdy;
    constexpr int kMinDownSwipePx = 70;
    const bool downward_swipe = (sdy >= kMinDownSwipePx) && (ady > adx);
    const bool back_hit = ty >= kIntimacyBackBtnTopY - 10 &&
                          ty <= kIntimacyBackBtnTopY + kIntimacyBackBtnH + 16 &&
                          ady < 40;

    ESP_LOGI(TAG, "Intimacy touch: back=%d down_swipe=%d tap ty=%d", back_hit, downward_swipe, ty);
    if (back_hit) {
        ScheduleReturnToMainMenu();
    }
    return true;
}

void EmoteDisplay::ScheduleReturnToMainMenu()
{
    if (return_to_main_menu_scheduled_) {
        return;
    }
    return_to_main_menu_scheduled_ = true;
    Application::GetInstance().Schedule([this]() {
        return_to_main_menu_scheduled_ = false;
        ReturnToMainMenu();
    });
}

void EmoteDisplay::BuildRingMenuImage()
{
    constexpr int kPixelCount = kRingOuterDiameter * kRingOuterDiameter;
    constexpr int kRgbBytes = kPixelCount * 2;
    constexpr int kAlphaBytes = kPixelCount;

    ring_menu_image_data_.assign(kRgbBytes + kAlphaBytes, 0);
    uint8_t* rgb = ring_menu_image_data_.data();
    uint8_t* alpha = ring_menu_image_data_.data() + kRgbBytes;

    const float kTwoPi = 6.28318530718f;
    const float kSegAngle = kTwoPi / static_cast<float>(kRingVisibleIconCount);
    const float outer_r = kRingOuterDiameter * 0.5f;
    const float inner_r = kRingInnerDiameter * 0.5f;
    const float cx = outer_r - 0.5f;
    const float cy = outer_r - 0.5f;
    constexpr float kOuterEdgeAaWidth = 1.6f;
    constexpr float kInnerEdgeAaWidth = 2.0f;

    for (int y = 0; y < kRingOuterDiameter; ++y) {
        for (int x = 0; x < kRingOuterDiameter; ++x) {
            const int idx = y * kRingOuterDiameter + x;
            const float dx = static_cast<float>(x) - cx;
            const float dy = static_cast<float>(y) - cy;
            const float r = std::sqrt(dx * dx + dy * dy);
            if (r > outer_r) {
                continue;
            }

            uint16_t c565 = 0;
            float edge_alpha = 1.0f;
            if (r <= inner_r) {
                c565 = 0x0000;
            } else {
                float angle = std::atan2(dy, dx);
                if (angle < 0.0f) {
                    angle += kTwoPi;
                }
                int seg = static_cast<int>(angle / kSegAngle);
                if (seg < 0) seg = 0;
                if (seg >= static_cast<int>(kRingVisibleIconCount)) {
                    seg = static_cast<int>(kRingVisibleIconCount) - 1;
                }

                const bool is_pressed = (ring_pressed_segment_ >= 0 && ring_pressed_segment_ == seg);
                const uint32_t corrected = is_pressed ? kRingPressedColor : kRingBaseColor;
                const uint16_t ring_c565 = GFX_COLOR_HEX(corrected).full;
                float ring_coverage = 1.0f;
                const float dist_to_inner = r - inner_r;
                if (dist_to_inner < kInnerEdgeAaWidth) {
                    ring_coverage = std::max(0.0f, dist_to_inner / kInnerEdgeAaWidth);
                }
                c565 = BlendRgb565(ring_c565, 0x0000, ring_coverage);

                const float dist_to_outer = outer_r - r;
                if (dist_to_outer < kOuterEdgeAaWidth) {
                    edge_alpha = std::max(0.0f, dist_to_outer / kOuterEdgeAaWidth);
                }
            }

            const uint16_t c565_swapped = (c565 >> 8) | (c565 << 8);
            rgb[idx * 2]     = static_cast<uint8_t>(c565_swapped & 0xFF);
            rgb[idx * 2 + 1] = static_cast<uint8_t>((c565_swapped >> 8) & 0xFF);
            alpha[idx] = static_cast<uint8_t>(edge_alpha * 255.0f);
        }
    }

    ring_menu_image_dsc_.header.magic = C_ARRAY_HEADER_MAGIC;
    ring_menu_image_dsc_.header.cf = GFX_COLOR_FORMAT_RGB565A8;
    ring_menu_image_dsc_.header.flags = 0;
    ring_menu_image_dsc_.header.w = kRingOuterDiameter;
    ring_menu_image_dsc_.header.h = kRingOuterDiameter;
    ring_menu_image_dsc_.header.stride = kRingOuterDiameter * 2;
    ring_menu_image_dsc_.header.reserved = 0;
    ring_menu_image_dsc_.data_size = static_cast<uint32_t>(ring_menu_image_data_.size());
    ring_menu_image_dsc_.data = ring_menu_image_data_.data();
    ring_menu_image_dsc_.reserved = nullptr;
    ring_menu_image_dsc_.reserved_2 = nullptr;
}

void EmoteDisplay::RefreshRingMenuImage()
{
    BuildRingMenuImage();
    if (ring_menu_img_ != nullptr) {
        gfx_img_set_src(ring_menu_img_, &ring_menu_image_dsc_);
    }
}

bool EmoteDisplay::BuildRingMenuIcons()
{
    for (size_t i = 0; i < kRingIconCount; ++i) {
        if (ring_icon_objs_[i] != nullptr) {
            continue;
        }
        ring_icon_objs_[i] = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_IMAGE, kRingIconNames[i]);
        if (ring_icon_objs_[i] == nullptr) {
            ESP_LOGW(TAG, "BuildRingMenuIcons: failed to create icon object %s", kRingIconNames[i]);
            continue;
        }
        if (emote_set_custom_icon_image(emote_handle_, ring_icon_objs_[i], kRingIconNames[i],
                                        &ring_icon_caches_[i], &ring_icon_dscs_[i], false) != ESP_OK) {
            // Keep ring animation smooth: hide unsupported icon instead of aborting whole ring menu.
            ESP_LOGW(TAG, "BuildRingMenuIcons: unsupported icon format, hide %s", kRingIconNames[i]);
            gfx_obj_set_visible(ring_icon_objs_[i], false);
            ring_icon_dscs_[i] = {};
        }
    }
    return true;
}

void EmoteDisplay::BuildRingMenuCenterClockUi()
{
    if (emote_handle_ == nullptr) {
        return;
    }

    auto setup_label = [this](gfx_obj_t*& obj, const char* name, const void* font, int w, int h) {
        if (obj != nullptr) {
            return;
        }
        obj = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, name);
        if (obj == nullptr) {
            ESP_LOGW(TAG, "BuildRingMenuCenterClockUi: failed to create %s", name);
            return;
        }
        gfx_obj_set_size(obj, static_cast<uint16_t>(w), static_cast<uint16_t>(h));
        gfx_label_set_long_mode(obj, GFX_LABEL_LONG_CLIP);
        gfx_label_set_text_align(obj, GFX_TEXT_ALIGN_CENTER);
        gfx_label_set_vertical_align(obj, 1);
        gfx_label_set_color(obj, GFX_COLOR_HEX(0xFFFFFF));
        gfx_label_set_font(obj, const_cast<void*>(font));
        gfx_label_set_bg_enable(obj, false);
        gfx_label_set_text(obj, "");
        gfx_obj_set_visible(obj, false);
    };

    setup_label(ring_center_date_label_, "xz_ring_date", &font_puhui_basic_20_4, 220, 28);
    setup_label(ring_center_time_label_, "xz_ring_time", &font_puhui_basic_30_4, 220, 40);
}

void EmoteDisplay::RefreshRingMenuCenterClock()
{
    if (!ring_menu_visible_ || emote_handle_ == nullptr) {
        return;
    }

    time_t now = time(nullptr);
    struct tm tm_info = {};
    localtime_r(&now, &tm_info);

    char date_buf[32];
    char time_buf[8];
    snprintf(date_buf, sizeof(date_buf), "%04d-%02d-%02d",
             tm_info.tm_year + 1900, tm_info.tm_mon + 1, tm_info.tm_mday);
    snprintf(time_buf, sizeof(time_buf), "%02d:%02d", tm_info.tm_hour, tm_info.tm_min);

    if (ring_center_date_label_ != nullptr) {
        gfx_label_set_text(ring_center_date_label_, date_buf);
    }
    if (ring_center_time_label_ != nullptr) {
        gfx_label_set_text(ring_center_time_label_, time_buf);
    }
}

void EmoteDisplay::SetRingMenuCenterClockPosition(const int ring_x, const int ring_y)
{
    const int center_x = ring_x + kRingOuterDiameter / 2;
    const int center_y = ring_y + kRingOuterDiameter / 2;
    if (ring_center_date_label_ != nullptr) {
        gfx_obj_set_pos(ring_center_date_label_, center_x - 110, center_y - 34);
    }
    if (ring_center_time_label_ != nullptr) {
        gfx_obj_set_pos(ring_center_time_label_, center_x - 110, center_y - 2);
    }
}

void EmoteDisplay::SetRingMenuCenterClockVisible(const bool visible)
{
    if (ring_center_date_label_ != nullptr) {
        gfx_obj_set_visible(ring_center_date_label_, visible);
    }
    if (ring_center_time_label_ != nullptr) {
        gfx_obj_set_visible(ring_center_time_label_, visible);
    }
}

void EmoteDisplay::OnRingMenuShown()
{
    auto& app = Application::GetInstance();
    app.SwitchToIdle();
    // 圆环主菜单：允许「你好小智」唤醒并切回 Home 表情页（见 EnterHomeChatFromRingMenuIfVisible）。
    app.GetAudioService().EnableWakeWordDetection(app.GetAudioService().IsAfeWakeWord());
}

void EmoteDisplay::OnRingMenuHidden()
{
    // 仅当倒计时 UI 因圆环暂隐、且未切到其它全屏子页时,才恢复(避免与重进倒计时/表情层叠层)。
    if (hourglass_page_visible_ && hourglass_ui_hidden_for_ring_ && emote_handle_ &&
        !music_page_visible_ && !picture_page_visible_ &&
        !clock_page_visible_ && !settings_page_visible_ && !intimacy_page_visible_ &&
        !telnet_dictation_page_visible_ && !openclaw_page_visible_) {
        if (emote_lock(emote_handle_) == ESP_OK) {
            hourglass_ui_hidden_for_ring_ = false;
            ClearDefaultEmoteUiTransientText();
            SetDefaultEmoteUiVisible(false);
            SetHourglassUiVisible(true);
            UpdateHourglassUi();
            emote_notify_all_refresh(emote_handle_);
            emote_unlock(emote_handle_);
        }
    }
    auto& app = Application::GetInstance();
    if (app.GetDeviceState() != kDeviceStateIdle) {
        return;
    }
    if (settings_page_visible_ || music_page_visible_ || picture_page_visible_ ||
        clock_page_visible_ || intimacy_page_visible_ || telnet_dictation_page_visible_ ||
        openclaw_page_visible_ || hourglass_page_visible_) {
        return;
    }
    app.GetAudioService().EnableWakeWordDetection(app.GetAudioService().IsAfeWakeWord());
}

bool EmoteDisplay::ShouldIgnoreHeadTouchForMenuUi() const
{
    if (ring_menu_visible_) {
        return true;
    }
    if (home_chat_visible_) {
        return false;
    }
    return music_page_visible_ || picture_page_visible_ || clock_page_visible_ ||
           settings_page_visible_ || intimacy_page_visible_ ||
           telnet_dictation_page_visible_ || openclaw_page_visible_ ||
           hourglass_page_visible_;
}

void EmoteDisplay::EnterHomeChatFromRing()
{
    if (openclaw_page_visible_) {
        ShowOpenClawPage(false, false);
    }
    if (telnet_dictation_page_visible_) {
        ShowTelnetDictationPage(false, false);
    }
    // 倒计时页可通过底部上拉调出圆环菜单(底层 UI 保留),用户若进而点击 Home
    // 进入小智主页则需先收掉倒计时 UI,否则两层会叠在一起。
    if (hourglass_page_visible_) {
        StopHourglassCountdown(false);
        hourglass_finished_ = false;
        ShowHourglassPage(false);
    }
    if (settings_page_visible_) {
        ShowSettingsPage(false);
    }
    if (music_page_visible_) {
        ShowMusicPage(false);
    }
    if (picture_page_visible_) {
        ShowPicturePage(false);
    }
    if (clock_page_visible_) {
        ShowClockPage(false);
    }
    if (intimacy_page_visible_) {
        ShowIntimacyPage(false);
    }
    if (emote_handle_ == nullptr) {
        return;
    }
    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }
    home_chat_visible_ = true;
    if (ring_menu_visible_) {
        HideRingMenuImmediateUnderLock();
    }
    SetDefaultEmoteUiVisible(true);
    emote_notify_all_refresh(emote_handle_);
    emote_unlock(emote_handle_);

}

void EmoteDisplay::ReturnToMainMenu()
{
    auto& app = Application::GetInstance();
    home_chat_visible_ = false;
    suppress_idle_emote_restore_ = true;

    if (auto* player = Board::GetInstance().GetMusic(); player != nullptr) {
        if (music_page_visible_ || player->MusicPlaying() || player->IsPaused()) {
            player->StopStreaming();
        }
    }

    if (openclaw_page_visible_) {
        ShowOpenClawPage(false, false);
    }
    if (telnet_dictation_page_visible_) {
        ShowTelnetDictationPage(false, false);
    }
    if (hourglass_page_visible_) {
        StopHourglassCountdown(false);
        hourglass_finished_ = false;
        ShowHourglassPage(false);
    }
    if (music_page_visible_) {
        ShowMusicPage(false);
    }
    if (picture_page_visible_) {
        ShowPicturePage(false);
    }
    if (clock_page_visible_) {
        ShowClockPage(false);
    }
    if (settings_page_visible_) {
        ShowSettingsPage(false);
    }

    if (emote_handle_ != nullptr) {
        EmoteLockGuard lk(emote_handle_);
        if (!lk.ok()) {
            ESP_LOGW(TAG, "ReturnToMainMenu: emote_lock failed, retry");
            suppress_idle_emote_restore_ = false;
            ScheduleReturnToMainMenu();
            return;
        }
        SetDefaultEmoteUiVisible(false);
        ClearDefaultEmoteUiTransientText();
        DismissIntimacyPageInternal(false);
        TriggerRingMenuFromBottomUnderLock(false);
        ESP_LOGI(TAG, "ReturnToMainMenu: intimacy_ui=%d ring=%d",
                 intimacy_ui_on_screen_ ? 1 : 0, ring_menu_visible_ ? 1 : 0);
    }

    app.EndDictationHold(false);
    DictationForwardSetEnabled(false);
    app.SwitchToIdle();
    suppress_idle_emote_restore_ = false;
}

void EmoteDisplay::SetRingMenuPosition(const int x, const int y)
{
    if (ring_menu_img_ == nullptr) {
        return;
    }
    gfx_obj_set_pos(ring_menu_img_, x, y);

    const float center_x = static_cast<float>(x + kRingOuterDiameter / 2);
    const float center_y = static_cast<float>(y + kRingOuterDiameter / 2);
    const float kTwoPi = 6.28318530718f;
    const float kSegAngle = kTwoPi / static_cast<float>(kRingVisibleIconCount);
    const float start_angle = 0.0f;
    for (size_t i = 0; i < kRingIconCount; ++i) {
        if (ring_icon_objs_[i] == nullptr) {
            continue;
        }
        if (i >= kRingVisibleIconCount) {
            gfx_obj_set_visible(ring_icon_objs_[i], false);
            continue;
        }
        gfx_obj_set_size(ring_icon_objs_[i], kRingIconDrawSize, kRingIconDrawSize);
        const float angle = start_angle + (static_cast<float>(i) + 0.5f) * kSegAngle;
        const int draw_w = kRingIconDrawSize;
        const int draw_h = kRingIconDrawSize;
        const int place_r = RingIconPlaceRadiusPx(i);
        const int icon_x = static_cast<int>(std::round(center_x + std::cos(angle) * static_cast<float>(place_r))) - draw_w / 2;
        const int icon_y = static_cast<int>(std::round(center_y + std::sin(angle) * static_cast<float>(place_r))) - draw_h / 2;
        gfx_obj_set_pos(ring_icon_objs_[i], icon_x, icon_y);
    }
    SetRingMenuCenterClockPosition(x, y);
}

void EmoteDisplay::SetRingMenuVisible(const bool visible)
{
    if (ring_menu_img_ != nullptr) {
        gfx_obj_set_visible(ring_menu_img_, visible);
    }
    for (size_t i = 0; i < ring_icon_objs_.size(); ++i) {
        auto* icon_obj = ring_icon_objs_[i];
        if (icon_obj != nullptr) {
            gfx_obj_set_visible(icon_obj, visible && i < kRingVisibleIconCount);
        }
    }
    SetRingMenuCenterClockVisible(visible);
    if (visible) {
        RefreshRingMenuCenterClock();
    }
}

void EmoteDisplay::BuildRingMenuUi()
{
    if (ring_menu_img_ != nullptr || emote_handle_ == nullptr) {
        return;
    }
    RefreshRingMenuImage();
    ring_menu_img_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_IMAGE, "xiaozhi_ring_menu");
    if (ring_menu_img_ == nullptr) {
        ESP_LOGE(TAG, "BuildRingMenuUi: failed to create ring image object");
        return;
    }
    RefreshRingMenuImage();
    if (!BuildRingMenuIcons()) {
        ESP_LOGE(TAG, "BuildRingMenuUi: failed to build icon objects");
    }
    BuildRingMenuCenterClockUi();
    SetRingMenuVisible(false);
}

void EmoteDisplay::StartRingMenuAnimation(int from_y, int to_y, const bool hiding)
{
    ring_anim_from_y_ = from_y;
    ring_anim_to_y_ = to_y;
    ring_anim_step_ = 0;
    ring_anim_total_steps_ = 10;
    ring_anim_hiding_ = hiding;
    esp_timer_stop(ring_anim_timer_);
    esp_timer_start_periodic(ring_anim_timer_, 32000);
}

void EmoteDisplay::TriggerRingMenuFromBottomUnderLock(bool animate_from_bottom)
{
    home_chat_visible_ = false;
    if (ring_anim_timer_) {
        esp_timer_stop(ring_anim_timer_);
    }
    ring_anim_hiding_ = false;
    // Close any other fullscreen layer so ring sits on the main emote, not on music/clock/intimacy.
    DismissMusicPageLayerInternal();
    DismissClockPageLayerInternal();
    DismissIntimacyPageInternal(false);
    SetDefaultEmoteUiVisible(false);
    UpdateStatusBar(true);
    BuildRingMenuUi();
    if (ring_menu_img_ == nullptr) {
        ESP_LOGE(TAG, "TriggerRingMenuFromBottom: ring_menu_img_ null after build");
        return;
    }
    if (picture_page_visible_) {
        picture_page_visible_ = false;
        SetPictureLayerVisible(false);
    }
    // 倒计时全屏底在圆环之后创建,会盖住圆环;呼出菜单时先隐去倒计时 UI,收起后再恢复。
    if (hourglass_page_visible_) {
        hourglass_ui_hidden_for_ring_ = true;
        SetHourglassUiVisible(false);
    }
    const int center_x = (width_ - kRingOuterDiameter) / 2;
    const int final_y = (height_ - kRingOuterDiameter) / 2;
    const int start_y = height_ + 8;
    if (animate_from_bottom) {
        SetRingMenuPosition(center_x, start_y);
    } else {
        SetRingMenuPosition(center_x, final_y);
    }
    SetRingMenuVisible(true);
    ring_menu_visible_ = true;
    OnRingMenuShown();
    emote_notify_all_refresh(emote_handle_);
    if (animate_from_bottom) {
        StartRingMenuAnimation(start_y, final_y, false);
    }
}

void EmoteDisplay::TriggerRingMenuFromBottom(bool animate_from_bottom)
{
    EmoteLockGuard lk(emote_handle_);
    if (!lk.ok()) {
        ESP_LOGW(TAG, "TriggerRingMenuFromBottom: emote_lock busy, will retry");
        RetryShowRingMenuSoon(animate_from_bottom);
        return;
    }
    TriggerRingMenuFromBottomUnderLock(animate_from_bottom);
}

void EmoteDisplay::RetryShowRingMenuSoon(bool animate_from_bottom)
{
    ring_menu_show_pending_ = true;
    ring_menu_pending_animate_from_bottom_ = animate_from_bottom;
    if (ring_menu_retry_timer_ == nullptr) {
        esp_timer_create_args_t args = {
            .callback = [](void* arg) {
                auto* self = static_cast<EmoteDisplay*>(arg);
                if (self == nullptr || !self->ring_menu_show_pending_ || self->emote_handle_ == nullptr) {
                    return;
                }
                EmoteLockGuard lk(self->emote_handle_);
                if (!lk.ok()) {
                    return;
                }
                self->ring_menu_show_pending_ = false;
                ESP_LOGI(TAG, "TriggerRingMenuFromBottom: retry success");
                self->TriggerRingMenuFromBottomUnderLock(self->ring_menu_pending_animate_from_bottom_);
            },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "ring_menu_retry",
            .skip_unhandled_events = true,
        };
        esp_timer_create(&args, &ring_menu_retry_timer_);
    }
    // Retry quickly; repeats as long as caller keeps requesting (we leave timer periodic).
    esp_timer_stop(ring_menu_retry_timer_);
    esp_timer_start_periodic(ring_menu_retry_timer_, 50000); // 50ms
}

void EmoteDisplay::DeferredForceShowRingMenuCallback(void* user_data)
{
    auto* self = static_cast<EmoteDisplay*>(user_data);
    if (self == nullptr || self->emote_handle_ == nullptr) {
        return;
    }
    // We are running on the gfx/emote task; do not take emote_lock here.
    ESP_LOGW(TAG, "ForceShowRingMenuNow: deferred callback enter");
    // Tear down any fullscreen layers that could visually occlude the ring.
    ESP_LOGW(TAG, "ForceShowRingMenuNow: deferred dismiss music");
    self->DismissMusicPageLayerInternal();
    ESP_LOGW(TAG, "ForceShowRingMenuNow: deferred dismiss clock");
    self->DismissClockPageLayerInternal();
    ESP_LOGW(TAG, "ForceShowRingMenuNow: deferred dismiss intimacy");
    self->DismissIntimacyPageInternal(false);
    if (self->picture_page_visible_) {
        ESP_LOGW(TAG, "ForceShowRingMenuNow: deferred hide picture layer");
        self->picture_page_visible_ = false;
        self->SetPictureLayerVisible(false);
    }
    if (self->settings_page_visible_) {
        ESP_LOGW(TAG, "ForceShowRingMenuNow: deferred clear settings flag");
        self->settings_page_visible_ = false;
    }
    if (self->telnet_dictation_page_visible_) {
        ESP_LOGW(TAG, "ForceShowRingMenuNow: deferred clear telnet flag");
        self->telnet_dictation_page_visible_ = false;
    }
    if (self->openclaw_page_visible_) {
        ESP_LOGW(TAG, "ForceShowRingMenuNow: deferred clear openclaw flag");
        self->openclaw_page_visible_ = false;
    }
    if (self->hourglass_page_visible_) {
        ESP_LOGW(TAG, "ForceShowRingMenuNow: deferred clear hourglass flag");
        self->hourglass_page_visible_ = false;
        self->hourglass_ui_hidden_for_ring_ = false;
    }
    ESP_LOGW(TAG, "ForceShowRingMenuNow: deferred trigger ring");
    self->TriggerRingMenuFromBottomUnderLock(false);
    ESP_LOGW(TAG, "ForceShowRingMenuNow: ring_menu_visible=%d", self->ring_menu_visible_ ? 1 : 0);
}

void EmoteDisplay::ForceShowRingMenuNow()
{
    ESP_LOGW(TAG, "ForceShowRingMenuNow: enter");
    TriggerRingMenuFromBottom(false);
    ESP_LOGW(TAG, "ForceShowRingMenuNow: ring_menu_visible=%d", ring_menu_visible_ ? 1 : 0);
}

void EmoteDisplay::HideRingMenuImmediateUnderLock()
{
    if (!emote_handle_) {
        return;
    }
    if (ring_anim_timer_) {
        esp_timer_stop(ring_anim_timer_);
    }
    ring_anim_hiding_ = false;
    ring_pressed_segment_ = -1;
    SetRingMenuVisible(false);
    ring_menu_visible_ = false;
    OnRingMenuHidden();
}

void EmoteDisplay::HideRingMenuImmediate()
{
    EmoteLockGuard lk(emote_handle_);
    if (!lk.ok()) {
        return;
    }
    HideRingMenuImmediateUnderLock();
    emote_notify_all_refresh(emote_handle_);
}

void EmoteDisplay::HideRingMenu()
{
    EmoteLockGuard lk(emote_handle_);
    if (!lk.ok()) {
        return;
    }
    if (ring_menu_img_ == nullptr || !ring_menu_visible_) {
        return;
    }
    gfx_coord_t cur_x = 0;  // 改为 gfx_coord_t
    gfx_coord_t cur_y = 0;  // 改为 gfx_coord_t
    gfx_obj_get_pos(ring_menu_img_, &cur_x, &cur_y);
    const int hide_to_y = height_ + 8;
    ring_pressed_segment_ = -1;
    RefreshRingMenuImage();
    StartRingMenuAnimation(cur_y, hide_to_y, true);
}

void EmoteDisplay::SetRingMenuPressedSegment(int segment)
{
    if (segment < 0 || segment >= static_cast<int>(kRingVisibleIconCount)) {
        return;
    }
    EmoteLockGuard lk(emote_handle_);
    if (!lk.ok() || !ring_menu_visible_) {
        return;
    }
    if (ring_pressed_segment_ == segment) {
        return;
    }
    ring_pressed_segment_ = segment;
    RefreshRingMenuImage();
}

void EmoteDisplay::ClearRingMenuPressedSegment()
{
    EmoteLockGuard lk(emote_handle_);
    if (!lk.ok()) {
        return;
    }
    if (ring_pressed_segment_ < 0) {
        return;
    }
    ring_pressed_segment_ = -1;
    RefreshRingMenuImage();
}

// music page implementation moved to emote_music_page.cc

void EmoteDisplay::SetDefaultEmoteUiVisible(bool visible)
{
    if (visible && !IsDefaultEmoteAllowed()) {
        visible = false;
    }
    if (suppress_idle_emote_restore_ && visible) {
        return;
    }
    ESP_LOGD(TAG, "SetDefaultEmoteUiVisible: %s", visible ? "true" : "false");
    // 进入音乐页时隐藏默认表情层对象，退出后恢复，避免与音乐页文本叠层。
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_EYE_ANIM, visible);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_DEFAULT_LABEL, visible);
    if (!visible) {
        HideAndStopNamedAnimObj(emote_handle_, EMT_DEF_ELEM_LISTEN_ANIM);
    }
    // 配网提示只允许在聊天主界面显示；圆环/全屏应用仍隐藏默认层。
    const bool keep_status_visible = visible && wifi_config_hint_active_;
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_STATUS_ICON, false);
    SetNetworkStatusUiVisible(visible && home_chat_visible_);
    SetBatteryIconsLayerVisible(visible && ShouldShowBatteryIconUi());
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL, keep_status_visible);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_CLOCK_LABEL, visible);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_EMERG_DLG, visible);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_QRCODE, visible);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_TIMER_STATUS, visible);
    emote_notify_all_refresh(emote_handle_);
}

void EmoteDisplay::HideDefaultEmoteForMusicPageUnderLock()
{
    if (emote_handle_ == nullptr) {
        return;
    }
    // StopAnimDialog() -> emote_stop_anim_dialog() 会 SHOW_OBJ(EYE)，与音乐页“无表情”冲突。
    HideAndStopNamedAnimObj(emote_handle_, EMT_DEF_ELEM_EMERG_DLG);
    HideAndStopNamedAnimObj(emote_handle_, EMT_DEF_ELEM_EYE_ANIM);
    HideAndStopNamedAnimObj(emote_handle_, EMT_DEF_ELEM_LISTEN_ANIM);
    ClearDefaultEmoteUiTransientText();
    SetDefaultEmoteUiVisible(false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_EYE_ANIM, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_EMERG_DLG, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_LISTEN_ANIM, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_DEFAULT_LABEL, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_CLOCK_LABEL, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_STATUS_ICON, false);
    HideBatteryIconUi();
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_QRCODE, false);
    SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_TIMER_STATUS, false);
}

void EmoteDisplay::SetWifiConfigHint(const char* const status, const char* const hint)
{
    if (wifi_qr_page_visible_) {
        return;
    }
    ESP_LOGI(TAG, "SetWifiConfigHint: status=%s hint=%s",
             status ? status : "(null)", hint ? hint : "(null)");
    wifi_config_hint_active_ = true;
    // 写入状态栏 + 系统气泡；两者底层都使用默认 UI label，仅聊天主界面显示。
    if (status != nullptr && status[0] != '\0') {
        SetStatus(status);
    }
    if (hint != nullptr && hint[0] != '\0') {
        SetChatMessage("system", hint);
    }
    // 主动把承载文字的 label 设为可见,防止之前 TriggerRingMenuFromBottom 把它隐藏了。
    if (emote_handle_ != nullptr) {
        if (!IsDefaultEmoteAllowed()) {
            SuppressDefaultEmoteUi();
            return;
        }
        SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL, true);
        SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_DEFAULT_LABEL, true);
        SetNamedObjVisible(emote_handle_, EMT_DEF_ELEM_STATUS_ICON, false);
        SetNetworkStatusUiVisible(home_chat_visible_);
        if (ShouldShowBatteryIconUi()) {
            RefreshBatteryIconUi();
        }
        emote_notify_all_refresh(emote_handle_);
    }
}

void EmoteDisplay::ClearWifiConfigHint()
{
    if (!wifi_config_hint_active_) {
        return;
    }
    ESP_LOGI(TAG, "ClearWifiConfigHint");
    wifi_config_hint_active_ = false;
    ClearDefaultEmoteUiTransientText();
}

void EmoteDisplay::ClearDefaultEmoteUiTransientText()
{
    ClearNamedLabelText(emote_handle_, EMT_DEF_ELEM_TOAST_LABEL);
    ClearNamedLabelText(emote_handle_, EMT_DEF_ELEM_DEFAULT_LABEL);
    ClearNamedLabelText(emote_handle_, EMT_DEF_ELEM_CLOCK_LABEL);
}

// music page implementation moved to emote_music_page.cc

void EmoteDisplay::OnRingAnimTick(void* arg)
{
    auto* self = static_cast<EmoteDisplay*>(arg);
    if (self == nullptr || self->ring_menu_img_ == nullptr) {
        return;
    }
    EmoteLockGuard lk(self->emote_handle_);
    if (!lk.ok()) {
        return;
    }
    if (!self->ring_menu_visible_) {
        esp_timer_stop(self->ring_anim_timer_);
        return;
    }
    self->ring_anim_step_++;
    if (self->ring_anim_step_ >= self->ring_anim_total_steps_) {
        self->ring_anim_step_ = self->ring_anim_total_steps_;
        esp_timer_stop(self->ring_anim_timer_);
    }
    const int center_x = (self->width_ - kRingOuterDiameter) / 2;
    const float t = static_cast<float>(self->ring_anim_step_) / static_cast<float>(self->ring_anim_total_steps_);
    const int y = self->ring_anim_from_y_ + static_cast<int>((self->ring_anim_to_y_ - self->ring_anim_from_y_) * t);
    self->SetRingMenuPosition(center_x, y);
    if (self->ring_anim_step_ >= self->ring_anim_total_steps_ && self->ring_anim_hiding_) {
        self->SetRingMenuVisible(false);
        self->ring_menu_visible_ = false;
        self->ring_anim_hiding_ = false;
        self->OnRingMenuHidden();
        if (self->picture_page_visible_) {
            self->SetPictureLayerVisible(true);
        }
        emote_notify_all_refresh(self->emote_handle_);
    }
}

void EmoteDisplay::SetTheme(Theme* const theme)
{
    ESP_LOGI(TAG, "SetTheme: %p", theme);
}

bool EmoteDisplay::Lock(const int timeout_ms)
{
    (void)timeout_ms;
    if (emote_handle_ == nullptr) {
        return true;
    }
    return emote_lock(emote_handle_) == ESP_OK;
}

void EmoteDisplay::Unlock()
{
    if (emote_handle_ == nullptr) {
        return;
    }
    emote_unlock(emote_handle_);
}

bool EmoteDisplay::StopAnimDialog()
{
    ESP_LOGI(TAG, "StopAnimDialog");
    if (emote_handle_) {
        return emote_stop_anim_dialog(emote_handle_);
    }
    return false;
}

bool EmoteDisplay::InsertAnimDialog(const char* emoji_name, uint32_t duration_ms)
{
    ESP_LOGI(TAG, "InsertAnimDialog: %s, %" PRIu32, emoji_name, duration_ms);
    if (emote_handle_ && emoji_name) {
        return emote_insert_anim_dialog(emote_handle_, emoji_name, duration_ms);
    }
    return false;
}

void EmoteDisplay::RefreshAll()
{
    if (emote_handle_) {
        emote_notify_all_refresh(emote_handle_);
        return;
    }
}

bool EmoteDisplay::CreateBindListenAnim(gfx_obj_t** out, const char* unique_name)
{
    if (!emote_handle_ || !out || !unique_name) {
        return false;
    }
    if (*out) {
        return true;
    }
    gfx_obj_t* anim = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_ANIM, unique_name);
    if (!anim) {
        ESP_LOGW(TAG, "CreateBindListenAnim: create failed (%s)", unique_name);
        return false;
    }
    // 「listen」在资源包里通常登记在 icon 表（与 EMOTE_ICON_LISTEN / listen_anim 一致），不是 emoji 表。
    icon_data_t* ic = nullptr;
    if (emote_get_icon_data_by_name(emote_handle_, "listen", &ic) == ESP_OK && ic && ic->data && ic->size > 0) {
        if (gfx_anim_set_src(anim, ic->data, ic->size) != ESP_OK) {
            ESP_LOGW(TAG, "CreateBindListenAnim: set_src failed (icon listen)");
            gfx_obj_delete(anim);
            return false;
        }
        gfx_anim_set_segment(anim, 0, 0xFFFF, 15, true);
        gfx_anim_set_auto_mirror(anim, false);
        gfx_obj_set_visible(anim, false);
        *out = anim;
        return true;
    }
    emoji_data_t* ed = nullptr;
    if (emote_get_emoji_data_by_name(emote_handle_, "listen", &ed) != ESP_OK || !ed) {
        ESP_LOGW(TAG, "CreateBindListenAnim: no listen icon/emoji in assets");
        gfx_obj_delete(anim);
        return false;
    }
    if (gfx_anim_set_src(anim, ed->data, ed->size) != ESP_OK) {
        ESP_LOGW(TAG, "CreateBindListenAnim: set_src failed");
        gfx_obj_delete(anim);
        return false;
    }
    const uint32_t fps = ed->fps > 0 ? static_cast<uint32_t>(ed->fps) : 15u;
    gfx_anim_set_segment(anim, 0, 0xFFFF, fps, ed->loop);
    gfx_anim_set_auto_mirror(anim, false);
    gfx_obj_set_visible(anim, false);
    *out = anim;
    return true;
}

void EmoteDisplay::SetListenAnimTransmitting(gfx_obj_t* anim, bool on)
{
    if (!anim || !emote_handle_) {
        return;
    }
    if (on) {
        gfx_anim_start(anim);
        gfx_obj_set_visible(anim, true);
    } else {
        gfx_anim_stop(anim);
        gfx_obj_set_visible(anim, false);
    }
}

} // namespace emote
