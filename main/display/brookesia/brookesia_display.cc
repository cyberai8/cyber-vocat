#include "brookesia_display.h"

#include "brookesia/brookesia_font.h"
#include "brookesia/brookesia_mmap_icon.h"
#include "gif/lvgl_gif.h"
#include "application.h"
#include "assets.h"
#include "assets/lang_config.h"
#include "backlight.h"
#include "board.h"
#include "dual_network_board.h"
#include "settings.h"

#include <cmath>
#include <cstring>
#include <cstdio>
#include <algorithm>
#include <array>

#include <esp_log.h>
#include <esp_lv_adapter.h>
#include <esp_lv_fs.h>

#include <esp_heap_caps.h>
#include <esp_memory_utils.h>
#include <esp_cache.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>

#include <font_awesome.h>
#include "misc/lv_color.h"
#include "psram_task.h"
#include "boards/common/TF_menthod.h"

#if LV_USE_QRCODE
#include "libs/qrcode/lv_qrcode.h"
#endif

#define TAG "BrookesiaDisplay"

LV_FONT_DECLARE(font_vocat_big_30);
LV_FONT_DECLARE(font_awesome_20_4);
LV_FONT_DECLARE(font_puhui_basic_20_4);

namespace vocat {

namespace {

bool LookupRawAsset(mmap_assets_handle_t assets, const char* file_name, const void** mem, size_t* size)
{
    if (assets == nullptr || file_name == nullptr || mem == nullptr || size == nullptr) {
        return false;
    }
    const int count = mmap_assets_get_stored_files(assets);
    for (int i = 0; i < count; ++i) {
        const char* name = mmap_assets_get_name(assets, i);
        if (name != nullptr && std::strcmp(name, file_name) == 0) {
            *mem = mmap_assets_get_mem(assets, i);
            /* get_mem() already skips the 2-byte 0x5A5A prefix; asset_size is file length. */
            *size = static_cast<size_t>(mmap_assets_get_size(assets, i));
            return *mem != nullptr && *size > 0;
        }
    }
    return false;
}

constexpr int kEmotionAreaYOffset = 10;
// 开机动画至少展示的时间：OTA 重启时音频/图标加载会抢占刷新，
// 需要覆盖完整启动音效，避免视觉先收尾造成“动画没播完”的观感。
constexpr uint32_t kBootAnimationMinMs = 3200;
// 开机动画最长等待时间（防止极端情况下卡在开机动画）。
constexpr uint32_t kBootAnimationMaxMs = 8000;
constexpr uint32_t kBootLastFrameHoldMs = 900;

/** Idle 待命轮换：选用不同 EAF 的逻辑名（≥5）。 */
constexpr const char* kIdleEmotions[] = {
    "neutral",  // winking.eaf
    "idle",     // neutral.eaf
    "happy",    // Happy.eaf
    "sleepy",   // sleep.eaf
    "thinking", // confused.eaf
    "shocked",  // shocked.eaf
};
constexpr size_t kIdleEmotionCount = sizeof(kIdleEmotions) / sizeof(kIdleEmotions[0]);
constexpr uint64_t kIdleEmotionIntervalUs = 10ULL * 1000ULL * 1000ULL;

/**
 * 开机启动阶段（联网/激活完成、进入 Idle 之前）。
 * 该阶段只在屏幕居中显示状态文字，不显示顶部状态栏，也不显示表情。
 */
bool IsStartupPhase()
{
    const DeviceState state = Application::GetInstance().GetDeviceState();
    return state == kDeviceStateUnknown ||
           state == kDeviceStateStarting ||
           state == kDeviceStateActivating ||
           state == kDeviceStateWifiConfiguring;
}

void RestoreBacklightImmediateFromSettings(Backlight* preferred_backlight)
{
    auto* backlight = preferred_backlight != nullptr ? preferred_backlight : Board::GetInstance().GetBacklight();
    if (backlight == nullptr || backlight->brightness() != 0) {
        return;
    }

    Settings settings("display");
    int brightness = settings.GetInt("brightness", 75);
    if (brightness <= 0) {
        brightness = 75;
    }
    if (brightness > 100) {
        brightness = 100;
    }
    backlight->SetBrightnessImmediate(static_cast<uint8_t>(brightness));
}

bool IsChineseLocale()
{
    const char* code = Lang::GetCode();
    return code != nullptr && std::strcmp(code, "zh-CN") == 0;
}

bool IsRussianLocale()
{
    const char* code = Lang::GetCode();
    return code != nullptr && std::strcmp(code, "ru-RU") == 0;
}

bool IsLowBatteryPowerText(const char* text)
{
    if (text == nullptr || text[0] == '\0') {
        return false;
    }
    return std::strcmp(text, Lang::Strings::BATTERY_LOW_SHUTDOWN) == 0 ||
           std::strstr(text, "低电量") != nullptr ||
           std::strstr(text, "Low battery") != nullptr ||
           std::strstr(text, "Низ") != nullptr;
}

const char* FontSafePowerOverlayTitle(const char* message)
{
    const bool low_battery = IsLowBatteryPowerText(message);
    if (IsChineseLocale()) {
        return low_battery ? "低电量\n设备即将关机" : "设备即将关机";
    }
    if (IsRussianLocale()) {
        return low_battery ? "Low battery\nPower off" : "Power off";
    }
    return low_battery ? "Low battery\nShutting down" : "Shutting down";
}

const char* FontSafePowerOverlaySubtitle()
{
    if (IsChineseLocale()) {
        return "请稍候...";
    }
    if (IsRussianLocale()) {
        return "Please wait...";
    }
    return "Please wait...";
}

const char* PanelSafeProvisioningSuccessTitle()
{
    if (IsChineseLocale()) {
        return "WiFi 配置成功";
    }
    if (IsRussianLocale()) {
        return "Wi-Fi ready";
    }
    return "Wi-Fi ready";
}

const char* PanelSafeRestartingSoonText()
{
    if (IsChineseLocale()) {
        return "正在重启...";
    }
    if (IsRussianLocale()) {
        return "Restarting...";
    }
    return "Restarting...";
}

const char* PanelSafeActionHintTitle(const char* message)
{
    if (!IsRussianLocale()) {
        return message;
    }
    if (message == nullptr || message[0] == '\0') {
        return "Please wait...";
    }
    if (std::strcmp(message, Lang::Strings::SETTINGS_LANG_RESTART) == 0) {
        return "Language changed\nRestarting";
    }
    if (std::strcmp(message, Lang::Strings::ENTERING_WIFI_CONFIG_MODE) == 0 ||
        std::strcmp(message, Lang::Strings::WIFI_CONFIG_MODE) == 0) {
        return "Wi-Fi setup";
    }
    if (std::strcmp(message, Lang::Strings::SWITCH_TO_WIFI_NETWORK) == 0) {
        return "Switching to Wi-Fi";
    }
    if (std::strcmp(message, Lang::Strings::SWITCH_TO_4G_NETWORK) == 0) {
        return "Switching to 4G";
    }
    if (std::strcmp(message, Lang::Strings::PROVISIONING_SUCCESS) == 0) {
        return PanelSafeProvisioningSuccessTitle();
    }
    if (std::strcmp(message, Lang::Strings::RESTARTING_SOON) == 0) {
        return PanelSafeRestartingSoonText();
    }
    if (std::strcmp(message, Lang::Strings::PLEASE_WAIT) == 0) {
        return "Please wait...";
    }
    return "Please wait...";
}

const char* PanelSafeActionHintSubtitle(const char* subtitle)
{
    if (!IsRussianLocale()) {
        return subtitle;
    }
    if (subtitle == nullptr || subtitle[0] == '\0' ||
        std::strcmp(subtitle, Lang::Strings::PLEASE_WAIT) == 0) {
        return "Please wait...";
    }
    if (std::strcmp(subtitle, Lang::Strings::BATTERY_NEED_CHARGE) == 0) {
        return "Charge battery";
    }
    if (std::strcmp(subtitle, Lang::Strings::RESTARTING_SOON) == 0) {
        return PanelSafeRestartingSoonText();
    }
    return "Please wait...";
}


void ApplyWifiQrHintStyle(lv_obj_t* hint)
{
    if (hint == nullptr) {
        return;
    }
    /* Russian: one-line circular marquee so long hint is not clipped by the round bezel.
     * Other locales keep wrapped multi-line hint.
     * Duration ~8s so motion is obvious while waiting on the BLUFI QR page. */
    if (IsRussianLocale()) {
        lv_obj_set_width(hint, 220);
        lv_label_set_long_mode(hint, LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_obj_set_style_anim_duration(hint, 8000, 0);
        lv_obj_set_height(hint, LV_SIZE_CONTENT);
    } else {
        lv_obj_set_width(hint, 240);
        lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
    }
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
}

bool ShouldMirrorStatusToToast(const char* status)
{
    if (status == nullptr || status[0] == '\0') {
        return false;
    }
    auto starts_with = [](const char* text, const char* prefix) {
        return text != nullptr && prefix != nullptr && prefix[0] != '\0' &&
               std::strncmp(text, prefix, std::strlen(prefix)) == 0;
    };
    if (starts_with(status, Lang::Strings::CONNECT_TO) ||
        starts_with(status, Lang::Strings::CONNECTED_TO) ||
        starts_with(status, Lang::Strings::CONNECT_TO_HOTSPOT)) {
        return true;
    }
#define MATCH_STATUS(S) (std::strcmp(status, Lang::Strings::S) == 0)
    return MATCH_STATUS(CHECKING_NEW_VERSION) || MATCH_STATUS(LOADING_PROTOCOL) ||
           MATCH_STATUS(WIFI_CONNECTED) || MATCH_STATUS(MOBILE_NETWORK_CONNECTED) ||
           MATCH_STATUS(ACTIVATION) || MATCH_STATUS(CONNECTING) || MATCH_STATUS(REGISTERING_NETWORK) ||
           MATCH_STATUS(DETECTING_MODULE) || MATCH_STATUS(INITIALIZING) || MATCH_STATUS(SCANNING_WIFI) ||
           MATCH_STATUS(PIN_ERROR) || MATCH_STATUS(REG_ERROR) || MATCH_STATUS(MODEM_INIT_ERROR) ||
           MATCH_STATUS(SERVER_NOT_FOUND) || MATCH_STATUS(SERVER_NOT_CONNECTED) ||
           MATCH_STATUS(SERVER_TIMEOUT) || MATCH_STATUS(SERVER_ERROR) ||
           MATCH_STATUS(PLEASE_WAIT) || MATCH_STATUS(LOADING_ASSETS) || MATCH_STATUS(UPGRADING) ||
           MATCH_STATUS(OTA_UPGRADE) || MATCH_STATUS(WIFI_CONFIG_MODE) ||
           MATCH_STATUS(ENTERING_WIFI_CONFIG_MODE);
#undef MATCH_STATUS
}

bool ShouldShowStatusBarOnly(const char* status)
{
    if (status == nullptr || status[0] == '\0') {
        return false;
    }
#define MATCH_STATUS(S) (std::strcmp(status, Lang::Strings::S) == 0)
    return MATCH_STATUS(CONNECTING);
#undef MATCH_STATUS
}

constexpr int kRingIconCount = 9;

constexpr std::array<const char*, kRingIconCount> kRingIconNames = {
    "clock", "picture", "hourglass", "music", "openclaw", "settings", "qin3", "home", "telnet",
};

/** Same square slot for every ring icon so they sit evenly in the donut. */
constexpr int kRingIconDrawSize = 52;

/** Fill the ring menu's inner hole (same as BrookesiaDisplay::kRingInnerDiameter). */
constexpr int kRingClockFaceSize = 220;
constexpr int kRingClockCenter = kRingClockFaceSize / 2;
constexpr int kRingClockRimWidth = 4;
/* Tick tips sit just inside the inner rim so they belong to the dial. */
constexpr int kRingClockTickOuterRadius = kRingClockCenter - kRingClockRimWidth - 2;
constexpr int kRingClockMajorTickInnerRadius = kRingClockTickOuterRadius - 16;
constexpr int kRingClockMinorTickInnerRadius = kRingClockTickOuterRadius - 7;
constexpr int kRingClockHourHandLength = kRingClockFaceSize * 39 / 170;
constexpr int kRingClockMinuteHandLength = kRingClockFaceSize * 56 / 170;
constexpr int kRingClockSecondHandLength = kRingClockFaceSize * 63 / 170;
/* Digit centers sit just inside the major ticks, on the same polar grid. */
constexpr int kRingClockDigitRadius = kRingClockMajorTickInnerRadius - 18;
/** Whole dial (ticks, digits, hands) counterclockwise from screen-up, in degrees. */
constexpr float kRingClockCcwDeg = 2.0F;

/* Idle ring matches the previous solid donut (#101820); only the pressed sector recolors. */
constexpr uint32_t kRingBaseColor = 0x101820;
/* Cool ice-blue accent — clearly blue, not yellow/pink. */
constexpr uint32_t kRingPressedColor = 0x45E6FF;

static uint16_t Rgb888To565(uint32_t rgb)
{
    return static_cast<uint16_t>(((rgb >> 19) & 0x1F) << 11 | ((rgb >> 10) & 0x3F) << 5 | ((rgb >> 3) & 0x1F));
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

static lv_point_precise_t ClockPoint(float angle_degrees, int radius)
{
    const float radians = (angle_degrees - kRingClockCcwDeg) * static_cast<float>(M_PI) / 180.0F;
    const float center = static_cast<float>(kRingClockCenter);
    const float r = static_cast<float>(radius);
    /* Keep sub-pixel coords so ticks stay radial; lround made inner/outer snap apart. */
    return {
        static_cast<lv_value_precise_t>(center + std::sin(radians) * r),
        static_cast<lv_value_precise_t>(center - std::cos(radians) * r),
    };
}

/* esp_lv_adapter flush 会对 RGB565 做字节序交换；直写 panel 也必须同样交换，
 * 否则颜色错乱。0x0000 黑在两种字节序下相同。 */
static inline uint16_t ToPanelRgb565(uint16_t native_rgb565)
{
    return static_cast<uint16_t>((native_rgb565 << 8) | (native_rgb565 >> 8));
}

/*
 * QSPI color TX is async (trans_queue_depth>1). Reusing a DMA bounce buffer before the
 * previous draw finishes shreds glyphs into vertical stripes — solid fills hide it.
 * After LVGL deinit we install this done-cb and wait after every draw_bitmap.
 */
static SemaphoreHandle_t s_panel_color_done_sem = nullptr;
static bool s_exclusive_paint_sync = false;

static bool IRAM_ATTR OnExclusivePanelColorDone(esp_lcd_panel_io_handle_t, esp_lcd_panel_io_event_data_t*,
                                                void*)
{
    BaseType_t hp_task = pdFALSE;
    if (s_panel_color_done_sem != nullptr) {
        xSemaphoreGiveFromISR(s_panel_color_done_sem, &hp_task);
    }
    return hp_task == pdTRUE;
}

static void EnsurePanelColorDoneSem()
{
    if (s_panel_color_done_sem == nullptr) {
        s_panel_color_done_sem = xSemaphoreCreateBinary();
    }
}

static void WaitPanelColorDone(TickType_t ticks)
{
    if (s_panel_color_done_sem == nullptr) {
        return;
    }
    (void)xSemaphoreTake(s_panel_color_done_sem, ticks);
}

static void DrawPanelBitmapSynced(esp_lcd_panel_handle_t panel, int x0, int y0, int x1, int y1,
                                  const void* color)
{
    if (panel == nullptr || color == nullptr) {
        return;
    }
    if (s_exclusive_paint_sync && s_panel_color_done_sem != nullptr) {
        while (xSemaphoreTake(s_panel_color_done_sem, 0) == pdTRUE) {
        }
    }
    esp_lcd_panel_draw_bitmap(panel, x0, y0, x1, y1, color);
    if (s_exclusive_paint_sync) {
        WaitPanelColorDone(pdMS_TO_TICKS(200));
    }
}

static uint32_t Utf8NextCodepoint(const char** utf8)
{
    const auto* s = reinterpret_cast<const uint8_t*>(*utf8);
    if (s == nullptr || s[0] == 0) {
        return 0;
    }
    uint32_t cp = 0;
    if (s[0] < 0x80) {
        cp = s[0];
        *utf8 += 1;
    } else if ((s[0] & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
        cp = (static_cast<uint32_t>(s[0] & 0x1F) << 6) | (s[1] & 0x3F);
        *utf8 += 2;
    } else if ((s[0] & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        cp = (static_cast<uint32_t>(s[0] & 0x0F) << 12) |
             (static_cast<uint32_t>(s[1] & 0x3F) << 6) | (s[2] & 0x3F);
        *utf8 += 3;
    } else if ((s[0] & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 &&
               (s[3] & 0xC0) == 0x80) {
        cp = (static_cast<uint32_t>(s[0] & 0x07) << 18) |
             (static_cast<uint32_t>(s[1] & 0x3F) << 12) |
             (static_cast<uint32_t>(s[2] & 0x3F) << 6) | (s[3] & 0x3F);
        *utf8 += 4;
    } else {
        *utf8 += 1;
        cp = '?';
    }
    return cp;
}

static uint16_t BlendRgb565(uint16_t fg, uint16_t bg, uint8_t a4)
{
    if (a4 == 0) {
        return bg;
    }
    if (a4 >= 15) {
        return fg;
    }
    const int a = a4 + 1; /* 1..15 */
    const int inv = 16 - a;
    const int fr = (fg >> 11) & 0x1F;
    const int fg_g = (fg >> 5) & 0x3F;
    const int fb = fg & 0x1F;
    const int br = (bg >> 11) & 0x1F;
    const int bg_g = (bg >> 5) & 0x3F;
    const int bb = bg & 0x1F;
    const int r = (fr * a + br * inv) >> 4;
    const int g = (fg_g * a + bg_g * inv) >> 4;
    const int b = (fb * a + bb * inv) >> 4;
    return static_cast<uint16_t>((r << 11) | (g << 5) | b);
}

static void ClearPanelResidualFrame(esp_lcd_panel_handle_t panel, int width, int height)
{
    if (panel == nullptr || width <= 0 || height <= 0) {
        return;
    }

    constexpr int kClearRows = 16;
    const size_t pixels = static_cast<size_t>(width) * kClearRows;
    auto* line = static_cast<uint16_t*>(heap_caps_calloc(pixels, sizeof(uint16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
    if (line == nullptr) {
        ESP_LOGW(TAG, "ClearPanelResidualFrame: no DMA memory");
        return;
    }

    for (int y = 0; y < height; y += kClearRows) {
        const int y2 = std::min(height, y + kClearRows);
        DrawPanelBitmapSynced(panel, 0, y, width, y2, line);
    }
    heap_caps_free(line);
}

}  // namespace

BrookesiaDisplay::BrookesiaDisplay(esp_lcd_panel_handle_t panel, esp_lcd_panel_io_handle_t panel_io, int width, int height)
    : pages_(this), panel_(panel), panel_io_(panel_io)
{
    width_ = width;
    height_ = height;

    /* Wipe GRAM before LVGL; backlight stays off until SetupUI (see board). */
    ClearPanelResidualFrame(panel_, width_, height_);

    if (!lvgl_.Init(panel_, panel_io_, width_, height_)) {
        ESP_LOGE(TAG, "LVGL init failed");
        return;
    }
    if (!lvgl_.WaitUntilReady(2000)) {
        ESP_LOGW(TAG, "LVGL adapter not ready after init");
    } else if (lvgl_.Lock(1000)) {
        /* Default LVGL screen is white — paint black before backlight comes on. */
        if (lv_obj_t* scr = lv_screen_active(); scr != nullptr) {
            lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
            lv_obj_invalidate(scr);
        }
        if (lvgl_.display != nullptr) {
            lv_obj_t* layer_top = lv_display_get_layer_top(lvgl_.display);
            if (layer_top != nullptr) {
                lv_obj_set_style_bg_opa(layer_top, LV_OPA_TRANSP, 0);
            }
        }
        lvgl_.Unlock();
        /* Give LVGL task one tick to flush black before board enables backlight. */
        vTaskDelay(pdMS_TO_TICKS(40));
    }

    const esp_timer_create_args_t ring_anim_args = {
        .callback = &BrookesiaDisplay::OnRingAnimTick,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "ring_anim",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&ring_anim_args, &ring_anim_timer_));

    const esp_timer_create_args_t notify_args = {
        .callback = &BrookesiaDisplay::OnNotificationTimer,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "notify",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&notify_args, &notification_timer_));

    const esp_timer_create_args_t idle_emotion_args = {
        .callback = &BrookesiaDisplay::OnIdleEmotionTimer,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "idle_emo",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&idle_emotion_args, &idle_emotion_timer_));
}

BrookesiaDisplay::~BrookesiaDisplay()
{
    StopIdleEmotionRotation();
    StopEmotionEaf();
    if (idle_emotion_timer_) {
        esp_timer_stop(idle_emotion_timer_);
        esp_timer_delete(idle_emotion_timer_);
        idle_emotion_timer_ = nullptr;
    }
    if (notification_timer_) {
        esp_timer_stop(notification_timer_);
        esp_timer_delete(notification_timer_);
        notification_timer_ = nullptr;
    }
    if (ring_anim_timer_) {
        esp_timer_stop(ring_anim_timer_);
        esp_timer_delete(ring_anim_timer_);
        ring_anim_timer_ = nullptr;
    }
    if (pointer_drag_timer_ != nullptr) {
        if (Lock(200)) {
            lv_timer_delete(pointer_drag_timer_);
            pointer_drag_timer_ = nullptr;
            ReleaseRingMenuImage();
            Unlock();
        }
    } else if (Lock(200)) {
        ReleaseRingMenuImage();
        Unlock();
    }
    if (fs_handle_ != nullptr) {
        esp_lv_adapter_fs_unmount(fs_handle_);
        fs_handle_ = nullptr;
    }
    if (assets_ != nullptr) {
        mmap_assets_del(assets_);
        assets_ = nullptr;
    }
    lvgl_.Deinit();
}

bool BrookesiaDisplay::Lock(int timeout_ms)
{
    /* BLUFI suspend deinits the LVGL adapter; skip lock to avoid mutex-not-init spam. */
    if (lvgl_suspended_ || lvgl_.display == nullptr) {
        return false;
    }
    return lvgl_.Lock(timeout_ms);
}

void BrookesiaDisplay::Unlock()
{
    if (lvgl_suspended_ || lvgl_.display == nullptr) {
        return;
    }
    lvgl_.Unlock();
}

bool BrookesiaDisplay::TrimForBlufiProvisioning()
{
    if (lvgl_suspended_) {
        ESP_LOGW(TAG, "TrimForBlufiProvisioning: LVGL suspended, skip");
        return false;
    }
    if (!Lock(5000)) {
        ESP_LOGW(TAG, "TrimForBlufiProvisioning: display lock timeout");
        return false;
    }

    if (ring_anim_timer_ != nullptr) {
        esp_timer_stop(ring_anim_timer_);
    }
    if (notification_timer_ != nullptr) {
        esp_timer_stop(notification_timer_);
    }
    StopIdleEmotionRotation();

    ring_menu_visible_ = false;
    HideAllSubPages();
    StopEmotionEaf();
    if (ring_screen_ != nullptr) {
        lv_obj_add_flag(ring_screen_, LV_OBJ_FLAG_HIDDEN);
    }
    SetHomeLayerVisible(false);

    /* Drop pixel caches for WiFi/BLUFI RAM — must clear lv_image src first or
     * dsc.data dangles and ring icons render as RGB snow until reloaded. */
    ReleaseRingIconPixelCaches();
    ReleaseRingMenuImage();
    if (emotion_img_ != nullptr) {
        lv_image_set_src(emotion_img_, nullptr);
    }
    std::memset(&emotion_icon_dsc_, 0, sizeof(emotion_icon_dsc_));
    emotion_icon_buf_.clear();
    emotion_icon_buf_.shrink_to_fit();
    ring_icons_loaded_ = false;

    Unlock();
    ESP_LOGI(TAG, "UI trimmed for BLUFI (LVGL kept alive)");
    return true;
}

bool BrookesiaDisplay::SuspendForBlufiProvisioning()
{
    if (lvgl_suspended_) {
        return true;
    }

    /* Soft keep: QR bind UI needs a live LVGL task for label marquees
     * (WIFI_QR_HINT / device id). Hard deinit freezes the last panel frame
     * and kills LV_LABEL_LONG_SCROLL_CIRCULAR. Trim already dropped heavy caches. */
    if (wifi_qr_page_visible_ && lvgl_.display != nullptr && wifi_qr_screen_ != nullptr) {
        if (!Lock(5000)) {
            ESP_LOGW(TAG, "SuspendForBlufiProvisioning: soft-keep lock timeout");
            return false;
        }
        if (ring_anim_timer_ != nullptr) {
            esp_timer_stop(ring_anim_timer_);
        }
        if (notification_timer_ != nullptr) {
            esp_timer_stop(notification_timer_);
        }
        StopIdleEmotionRotation();
        ring_menu_visible_ = false;
        HideAllSubPages();
        if (ring_screen_ != nullptr) {
            lv_obj_add_flag(ring_screen_, LV_OBJ_FLAG_HIDDEN);
        }
        SetHomeLayerVisible(false);
        if (wifi_qr_hint_ != nullptr) {
            ApplyWifiQrHintStyle(wifi_qr_hint_);
            lv_label_set_text(wifi_qr_hint_, Lang::Strings::WIFI_QR_HINT);
        }
        lv_obj_clear_flag(wifi_qr_screen_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(wifi_qr_screen_);
        lv_obj_invalidate(wifi_qr_screen_);
        lv_refr_now(lvgl_.display);
        Unlock();
        ESP_LOGI(TAG, "LVGL kept alive for WiFi QR marquee during BLUFI");
        return true;
    }

    if (!Lock(5000)) {
        ESP_LOGW(TAG, "SuspendForBlufiProvisioning: display lock timeout");
        return false;
    }

    if (ring_anim_timer_ != nullptr) {
        esp_timer_stop(ring_anim_timer_);
    }
    if (notification_timer_ != nullptr) {
        esp_timer_stop(notification_timer_);
    }
    StopIdleEmotionRotation();

    wifi_qr_page_visible_ = false;
    wifi_qr_ui_built_ = false;
    wifi_config_hint_active_ = false;
    ring_menu_visible_ = false;
    subpages_initialized_ = false;

    ReleaseRingIconPixelCaches();
    ReleaseRingMenuImage();
    emotion_icon_buf_.clear();
    emotion_icon_buf_.shrink_to_fit();
    std::memset(&emotion_icon_dsc_, 0, sizeof(emotion_icon_dsc_));
    ring_icons_loaded_ = false;

    if (fs_handle_ != nullptr) {
        esp_lv_adapter_fs_unmount(fs_handle_);
        fs_handle_ = nullptr;
    }
    if (assets_ != nullptr) {
        mmap_assets_del(assets_);
        assets_ = nullptr;
    }

    root_screen_ = nullptr;
    home_screen_ = nullptr;
    ring_screen_ = nullptr;
    subpage_screen_ = nullptr;
    emotion_box_ = nullptr;
    emotion_img_ = nullptr;
    boot_overlay_ = nullptr;
    boot_img_ = nullptr;
    status_label_ = nullptr;
    chat_label_ = nullptr;
    clock_label_ = nullptr;
    power_overlay_label_ = nullptr;
    toast_label_ = nullptr;
    network_label_ = nullptr;
    network_4g_label_ = nullptr;
    battery_label_ = nullptr;
    network_icon_ = nullptr;
    battery_icon_ = nullptr;
    wifi_qr_screen_ = nullptr;
    wifi_qr_title_ = nullptr;
    wifi_qrcode_ = nullptr;
    wifi_qr_device_ = nullptr;
    wifi_qr_hint_ = nullptr;
    ring_panel_ = nullptr;
    ring_menu_img_ = nullptr;
    ring_clock_face_ = nullptr;
    ring_clock_ticks_.fill(nullptr);
    ring_clock_digits_.fill(nullptr);
    ring_clock_hands_.fill(nullptr);
    ring_icon_objs_.fill(nullptr);

    Unlock();
    if (lvgl_.display != nullptr) {
        lvgl_.Deinit();
    }

    /* LVGL unregister 后 SPI on_color_trans_done 仍可能指向已释放的 bridge；
     * 直写 panel 会在 ISR 里抢残留锁，触发 Interrupt WDT。必须清掉。 */
    DetachLvglPanelIoCallbacks();

    lvgl_suspended_ = true;
    ESP_LOGI(TAG, "LVGL suspended for BLUFI provisioning");
    return true;
}

bool BrookesiaDisplay::ResumeProvisioningUi()
{
    if (!lvgl_suspended_) {
        return true;
    }
    if (provisioning_resume_abandoned_) {
        ESP_LOGW(TAG, "ResumeProvisioningUi skipped (previously abandoned)");
        return false;
    }

    /* BLE/WiFi 刚活跃时立刻重挂 LVGL 容易把锁打挂；稍等再 Init。 */
    vTaskDelay(pdMS_TO_TICKS(300));

    /* 背光已亮：Init 前先抹黑 GRAM，避免 LVGL 默认白屏被刷到面板上。 */
    ClearPanelResidualFrame(panel_, width_, height_);
    s_exclusive_paint_sync = false;

    if (!lvgl_.Init(panel_, panel_io_, width_, height_, true)) {
        ESP_LOGE(TAG, "ResumeProvisioningUi: LVGL init failed");
        provisioning_resume_abandoned_ = true;
        PaintProvisioningSuccessPanel();
        return false;
    }

    /* 立刻把默认活动屏刷成深色并强制刷新（与构造路径一致），否则会先闪白。 */
    if (lvgl_.Lock(1000)) {
        if (lv_obj_t* scr = lv_screen_active(); scr != nullptr) {
            lv_obj_set_style_bg_color(scr, lv_color_hex(0x071225), 0);
            lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
            lv_obj_invalidate(scr);
        }
        if (lvgl_.display != nullptr) {
            if (lv_obj_t* layer_top = lv_display_get_layer_top(lvgl_.display); layer_top != nullptr) {
                lv_obj_set_style_bg_opa(layer_top, LV_OPA_TRANSP, 0);
            }
            lv_refr_now(lvgl_.display);
        }
        lvgl_.Unlock();
        vTaskDelay(pdMS_TO_TICKS(40));
    }

    /* 确认 LVGL 任务健康：能反复拿到/释放锁，再开 UI；否则 panel flush 卡住时避免死等。 */
    int healthy = 0;
    for (int i = 0; i < 40 && healthy < 2; ++i) {
        if (lvgl_.Lock(150)) {
            lvgl_.Unlock();
            ++healthy;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (healthy < 2) {
        ESP_LOGW(TAG, "ResumeProvisioningUi: LVGL lock unhealthy, abandon resume");
        lvgl_.Deinit();
        provisioning_resume_abandoned_ = true;
        PaintProvisioningSuccessPanel();
        return false;
    }

    if (!Lock(3000)) {
        ESP_LOGW(TAG, "ResumeProvisioningUi: display lock timeout");
        lvgl_.Deinit();
        provisioning_resume_abandoned_ = true;
        PaintProvisioningSuccessPanel();
        return false;
    }

    if (!MountEafAssets()) {
        Unlock();
        lvgl_.Deinit();
        ESP_LOGE(TAG, "ResumeProvisioningUi: asset mount failed");
        provisioning_resume_abandoned_ = true;
        PaintProvisioningSuccessPanel();
        return false;
    }

    root_screen_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_screen_);
    lv_obj_set_size(root_screen_, width_, height_);
    lv_obj_set_style_bg_color(root_screen_, lv_color_hex(0x071225), 0);
    lv_obj_set_style_bg_opa(root_screen_, LV_OPA_COVER, 0);
    brookesia_ui::ApplyTextFont(root_screen_);
    lv_screen_load(root_screen_);
    if (lvgl_.display != nullptr) {
        lv_obj_invalidate(root_screen_);
        lv_refr_now(lvgl_.display);
    }

    lvgl_suspended_ = false;
    Unlock();
    ESP_LOGI(TAG, "LVGL resumed for provisioning UI");
    return true;
}

void BrookesiaDisplay::PaintPanelSolid(uint16_t rgb565)
{
    PaintPanelRect(0, 0, width_, height_, rgb565);
}

void BrookesiaDisplay::DetachLvglPanelIoCallbacks()
{
    if (panel_io_ == nullptr) {
        return;
    }
    /*
     * 不要把 color-done 置空：QSPI 直写仍异步排队，复用 bounce 缓冲会竖向撕裂文字。
     * 改为独占直写同步回调，每次 draw 后 Wait。
     */
    EnsurePanelColorDoneSem();
    while (xSemaphoreTake(s_panel_color_done_sem, 0) == pdTRUE) {
    }

    const esp_lcd_panel_io_callbacks_t cbs = {
        .on_color_trans_done = OnExclusivePanelColorDone,
    };
    const esp_err_t err = esp_lcd_panel_io_register_event_callbacks(panel_io_, &cbs, this);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Attach exclusive paint color-done failed: %s", esp_err_to_name(err));
        s_exclusive_paint_sync = false;
    } else {
        s_exclusive_paint_sync = true;
        ESP_LOGI(TAG, "Panel IO color-done armed for synced direct paint");
    }
}

void BrookesiaDisplay::PaintPanelRect(int x, int y, int w, int h, uint16_t rgb565)
{
    if (panel_ == nullptr || width_ <= 0 || height_ <= 0 || w <= 0 || h <= 0) {
        return;
    }
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (x >= width_ || y >= height_) {
        return;
    }
    w = std::min(w, width_ - x);
    h = std::min(h, height_ - y);
    if (w <= 0 || h <= 0) {
        return;
    }

    /* 配网成功时内部 RAM 紧张：先 DMA 内部分配，失败则退到 1 行缓冲。 */
    int rows_per_chunk = 8;
    size_t pixels = static_cast<size_t>(w) * static_cast<size_t>(rows_per_chunk);
    auto* line = static_cast<uint16_t*>(
        heap_caps_malloc(pixels * sizeof(uint16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
    if (line == nullptr) {
        rows_per_chunk = 1;
        pixels = static_cast<size_t>(w);
        line = static_cast<uint16_t*>(
            heap_caps_malloc(pixels * sizeof(uint16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
    }
    if (line == nullptr) {
        ESP_LOGW(TAG, "PaintPanelRect: no DMA memory (%dx%d)", w, h);
        return;
    }
    const uint16_t panel_color = ToPanelRgb565(rgb565);
    for (size_t i = 0; i < pixels; ++i) {
        line[i] = panel_color;
    }
    for (int row = 0; row < h; row += rows_per_chunk) {
        const int rows = std::min(rows_per_chunk, h - row);
        DrawPanelBitmapSynced(panel_, x, y + row, x + w, y + row + rows, line);
    }
    heap_caps_free(line);
}

int BrookesiaDisplay::MeasurePanelUtf8Width(const char* utf8) const
{
    if (utf8 == nullptr || utf8[0] == '\0') {
        return 0;
    }
    /* 直写成功页时 assets 已卸载：禁止走 BigFont()（fallback 可能指向已 unmount 的 CJK）。 */
    const lv_font_t* font = &font_vocat_big_30;
    int width = 0;
    const char* p = utf8;
    while (true) {
        const char* before = p;
        const uint32_t cp = Utf8NextCodepoint(&p);
        if (cp == 0 || p == before) {
            break;
        }
        lv_font_glyph_dsc_t g{};
        if (lv_font_get_glyph_dsc(font, &g, cp, 0)) {
            width += g.adv_w;
        } else {
            width += font->line_height / 2;
        }
    }
    return width;
}

void BrookesiaDisplay::PaintPanelUtf8Centered(const char* utf8, int center_y, uint16_t fg_rgb565,
                                              uint16_t bg_rgb565)
{
    if (panel_ == nullptr || utf8 == nullptr || utf8[0] == '\0' || width_ <= 0) {
        return;
    }

    const lv_font_t* font = &font_vocat_big_30;
    const int text_w = MeasurePanelUtf8Width(utf8);
    if (text_w <= 0) {
        return;
    }

    const int line_h = font->line_height;
    const int buf_w = std::min(width_, text_w + 8);
    const int pos_y = center_y - line_h / 2;
    const int start_x = (width_ - text_w) / 2;
    const size_t pixels = static_cast<size_t>(buf_w) * static_cast<size_t>(line_h);

    /*
     * Compose in PSRAM (full glyph canvas can be ~25KB). Only the panel draw path
     * needs a tiny DMA bounce buffer — BLUFI success screen often has largest≈10KB.
     */
    auto* canvas = static_cast<uint16_t*>(
        heap_caps_malloc(pixels * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (canvas == nullptr) {
        canvas = static_cast<uint16_t*>(
            heap_caps_malloc(pixels * sizeof(uint16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
    }
    if (canvas == nullptr) {
        ESP_LOGW(TAG, "PaintPanelUtf8Centered: no canvas memory (%ux%u)", buf_w, line_h);
        return;
    }
    const bool canvas_needs_dma_bounce = !esp_ptr_dma_capable(canvas);

    const uint16_t panel_bg = ToPanelRgb565(bg_rgb565);
    for (size_t i = 0; i < pixels; ++i) {
        canvas[i] = panel_bg;
    }

    int pen_x = (buf_w - text_w) / 2;
    const char* p = utf8;
    while (true) {
        const char* before = p;
        const uint32_t cp = Utf8NextCodepoint(&p);
        if (cp == 0 || p == before) {
            break;
        }

        lv_font_glyph_dsc_t g{};
        if (!lv_font_get_glyph_dsc(font, &g, cp, 0) || g.box_w == 0 || g.box_h == 0) {
            pen_x += (g.adv_w > 0) ? g.adv_w : (font->line_height / 2);
            continue;
        }

        g.req_raw_bitmap = 1;
        const auto* bitmap = static_cast<const uint8_t*>(font->get_glyph_bitmap(&g, nullptr));
        if (bitmap == nullptr) {
            pen_x += g.adv_w;
            continue;
        }

        const int glyph_top = (line_h - font->base_line) - g.box_h - g.ofs_y;
        for (int gy = 0; gy < g.box_h; ++gy) {
            const int row_i = glyph_top + gy;
            if (row_i < 0 || row_i >= line_h) {
                continue;
            }
            const int bit_index_base = gy * g.box_w;
            uint16_t* row = canvas + static_cast<size_t>(row_i) * static_cast<size_t>(buf_w);
            for (int gx = 0; gx < g.box_w; ++gx) {
                const int px = pen_x + g.ofs_x + gx;
                if (px < 0 || px >= buf_w) {
                    continue;
                }
                const int bit_i = bit_index_base + gx;
                const uint8_t byte = bitmap[bit_i >> 1];
                const uint8_t a4 = ((bit_i & 1) == 0) ? static_cast<uint8_t>(byte >> 4)
                                                      : static_cast<uint8_t>(byte & 0x0F);
                if (a4 == 0) {
                    continue;
                }
                row[px] = ToPanelRgb565(BlendRgb565(fg_rgb565, bg_rgb565, a4));
            }
        }
        pen_x += g.adv_w;
    }

    constexpr int kRows = 8;
    uint16_t* dma_bounce = nullptr;
    int bounce_rows = 0;
    if (canvas_needs_dma_bounce) {
        bounce_rows = kRows;
        dma_bounce = static_cast<uint16_t*>(heap_caps_malloc(
            static_cast<size_t>(buf_w) * static_cast<size_t>(bounce_rows) * sizeof(uint16_t),
            MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
        if (dma_bounce == nullptr) {
            bounce_rows = 1;
            dma_bounce = static_cast<uint16_t*>(heap_caps_malloc(
                static_cast<size_t>(buf_w) * sizeof(uint16_t),
                MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
        }
        if (dma_bounce == nullptr) {
            ESP_LOGW(TAG, "PaintPanelUtf8Centered: no DMA bounce, skip draw");
            heap_caps_free(canvas);
            return;
        }
    }

    for (int row = 0; row < line_h; ) {
        const int chunk = (dma_bounce != nullptr) ? bounce_rows : kRows;
        const int rows = std::min(chunk, line_h - row);
        const int dst_y = pos_y + row;
        if (dst_y >= height_ || dst_y + rows <= 0) {
            row += rows;
            continue;
        }
        int y0 = dst_y;
        int y1 = dst_y + rows;
        int src_row = row;
        if (y0 < 0) {
            src_row += -y0;
            y0 = 0;
        }
        if (y1 > height_) {
            y1 = height_;
        }
        const int draw_rows = y1 - y0;
        if (draw_rows <= 0) {
            row += rows;
            continue;
        }

        const int dst_x = start_x - ((buf_w - text_w) / 2);
        const int draw_x = std::max(0, dst_x);
        const int skip = draw_x - dst_x;
        const int draw_w = std::min(buf_w - skip, width_ - draw_x);
        if (draw_w <= 0) {
            row += rows;
            continue;
        }

        if (dma_bounce != nullptr) {
            for (int r = 0; r < draw_rows; ++r) {
                const uint16_t* src =
                    canvas + static_cast<size_t>(src_row + r) * static_cast<size_t>(buf_w) + skip;
                if (skip == 0 && draw_w == buf_w) {
                    std::memcpy(dma_bounce + static_cast<size_t>(r) * static_cast<size_t>(buf_w),
                                src, static_cast<size_t>(buf_w) * sizeof(uint16_t));
                } else {
                    std::memcpy(dma_bounce + static_cast<size_t>(r) * static_cast<size_t>(draw_w),
                                src, static_cast<size_t>(draw_w) * sizeof(uint16_t));
                }
            }
            if (skip == 0 && draw_w == buf_w) {
                DrawPanelBitmapSynced(panel_, draw_x, y0, draw_x + draw_w, y0 + draw_rows, dma_bounce);
            } else {
                for (int r = 0; r < draw_rows; ++r) {
                    DrawPanelBitmapSynced(
                        panel_, draw_x, y0 + r, draw_x + draw_w, y0 + r + 1,
                        dma_bounce + static_cast<size_t>(r) * static_cast<size_t>(draw_w));
                }
            }
        } else if (skip == 0 && draw_w == buf_w) {
            DrawPanelBitmapSynced(panel_, draw_x, y0, draw_x + draw_w, y0 + draw_rows,
                                  canvas + static_cast<size_t>(src_row) * static_cast<size_t>(buf_w));
        } else {
            for (int r = 0; r < draw_rows; ++r) {
                DrawPanelBitmapSynced(
                    panel_, draw_x, y0 + r, draw_x + draw_w, y0 + r + 1,
                    canvas + static_cast<size_t>(src_row + r) * static_cast<size_t>(buf_w) + skip);
            }
        }
        row += rows;
    }

    if (dma_bounce != nullptr) {
        heap_caps_free(dma_bounce);
    }
    heap_caps_free(canvas);
}

int BrookesiaDisplay::PaintPanelUtf8WrappedCentered(const char* utf8, int first_center_y, int max_width,
                                                    int max_lines, int line_step, uint16_t fg_rgb565,
                                                    uint16_t bg_rgb565)
{
    if (utf8 == nullptr || utf8[0] == '\0' || max_width <= 0 || max_lines <= 0) {
        return first_center_y;
    }

    std::vector<std::string> lines;
    std::string current;
    std::string token;

    auto push_current = [&]() {
        if (!current.empty() && static_cast<int>(lines.size()) < max_lines) {
            lines.push_back(current);
        }
        current.clear();
    };

    auto append_token = [&](const std::string& word) {
        if (word.empty() || static_cast<int>(lines.size()) >= max_lines) {
            return;
        }

        std::string candidate = current.empty() ? word : (current + " " + word);
        if (MeasurePanelUtf8Width(candidate.c_str()) <= max_width) {
            current = candidate;
            return;
        }

        push_current();
        if (static_cast<int>(lines.size()) >= max_lines) {
            return;
        }

        if (MeasurePanelUtf8Width(word.c_str()) <= max_width) {
            current = word;
            return;
        }

        const char* p = word.c_str();
        while (p != nullptr && *p != '\0' && static_cast<int>(lines.size()) < max_lines) {
            const char* before = p;
            const uint32_t cp = Utf8NextCodepoint(&p);
            if (cp == 0 || p == before) {
                break;
            }
            std::string piece(before, p - before);
            candidate = current + piece;
            if (!current.empty() && MeasurePanelUtf8Width(candidate.c_str()) > max_width) {
                push_current();
                if (static_cast<int>(lines.size()) >= max_lines) {
                    return;
                }
                current = piece;
            } else {
                current = candidate;
            }
        }
    };

    const char* p = utf8;
    while (p != nullptr && *p != '\0' && static_cast<int>(lines.size()) < max_lines) {
        const char* before = p;
        const uint32_t cp = Utf8NextCodepoint(&p);
        if (cp == 0 || p == before) {
            break;
        }
        if (cp == '\n') {
            append_token(token);
            token.clear();
            push_current();
        } else if (cp == ' ' || cp == '\t') {
            append_token(token);
            token.clear();
        } else {
            token.append(before, p - before);
        }
    }
    append_token(token);
    push_current();

    int y = first_center_y;
    for (const auto& line : lines) {
        PaintPanelUtf8Centered(line.c_str(), y, fg_rgb565, bg_rgb565);
        y += line_step;
    }
    return y;
}

void BrookesiaDisplay::PaintProvisioningSuccessPanel(const char* message)
{
    /* 再清一次回调：Resume 失败路径也可能直写。 */
    DetachLvglPanelIoCallbacks();

    /* 先铺纯黑（RGB565 0x0000 无字节序歧义），盖住配网二维码白底；再画深蓝底、对勾与文字。 */
    constexpr uint16_t kBlack = 0x0000;
    constexpr uint16_t kBg = 0x10A4;     /* #071225 */
    constexpr uint16_t kAccent = 0x3ED1; /* #3DDB8A */
    constexpr uint16_t kTitle = 0xFFFF;  /* white */
    constexpr uint16_t kHint = 0x9CD3;   /* #9AB0C4 近似 */

    PaintPanelSolid(kBlack);
    PaintPanelSolid(kBg);

    const int cx = width_ / 2;
    const int cy = height_ / 2;

    /* 顶部分割条 + 对勾（偏上，给文字留空） */
    PaintPanelRect(cx - 36, cy - 88, 72, 4, kAccent);
    PaintPanelRect(cx - 34, cy - 40, 10, 8, kAccent);
    PaintPanelRect(cx - 26, cy - 34, 10, 8, kAccent);
    PaintPanelRect(cx - 18, cy - 28, 10, 8, kAccent);
    PaintPanelRect(cx - 10, cy - 34, 10, 8, kAccent);
    PaintPanelRect(cx - 2, cy - 40, 10, 8, kAccent);
    PaintPanelRect(cx + 6, cy - 46, 10, 8, kAccent);
    PaintPanelRect(cx + 14, cy - 52, 10, 8, kAccent);
    PaintPanelRect(cx + 22, cy - 58, 10, 8, kAccent);

    const char* title = PanelSafeProvisioningSuccessTitle();
    if (!IsRussianLocale() && message != nullptr && message[0] != '\0' &&
        MeasurePanelUtf8Width(message) <= width_ - 88) {
        title = message;
    }
    const int next_y = PaintPanelUtf8WrappedCentered(title, cy + 2, width_ - 88, 2, 34, kTitle, kBg);
    PaintPanelUtf8WrappedCentered(PanelSafeRestartingSoonText(), std::max(next_y + 8, cy + 54),
                                  width_ - 104, 2, 30, kHint, kBg);

    ESP_LOGI(TAG, "PaintProvisioningSuccessPanel done %dx%d title=%s", width_, height_, title);
}

void BrookesiaDisplay::ShowProvisioningFallbackMessage(const char* message)
{
    /* LVGL 无法安全恢复时：直写深色成功底，绝不能停在面板/ LVGL 默认白屏。 */
    if (lvgl_.display != nullptr) {
        lvgl_.Deinit();
        lvgl_suspended_ = true;
        root_screen_ = nullptr;
    }
    PaintProvisioningSuccessPanel(message);
    if (auto* backlight = Board::GetInstance().GetBacklight(); backlight != nullptr) {
        if (backlight->brightness() == 0) {
            backlight->RestoreBrightness();
        }
    }
    ESP_LOGW(TAG, "Provisioning fallback panel painted (no LVGL): %s",
             message != nullptr ? message : "");
}

void BrookesiaDisplay::EnsureActionHintBacklightOn()
{
    if (auto* backlight = Board::GetInstance().GetBacklight(); backlight != nullptr) {
        /* 关机/提示必须瞬时亮起：渐变从 0→75 要数百毫秒，启动阶段会黑屏关掉。 */
        const uint8_t level = backlight->brightness() > 40 ? backlight->brightness() : 80;
        backlight->SetBrightnessImmediate(level);
    }
}

void BrookesiaDisplay::PaintFullscreenActionHintPanel(const char* message, const char* subtitle)
{
    /* Direct GRAM paint — works before SetupUI and when LVGL objects are unavailable. */
    constexpr uint16_t kBlack = 0x0000;
    constexpr uint16_t kBg = 0x10A4;     /* #071225 */
    constexpr uint16_t kAccent = 0x473F; /* ≈ #45E6FF */
    constexpr uint16_t kTitle = 0xFFFF;
    constexpr uint16_t kHint = 0x9CD3;   /* ≈ #9AB0C4 */

    PaintPanelSolid(kBlack);
    PaintPanelSolid(kBg);

    const int cx = width_ / 2;
    const int cy = height_ / 2;
    PaintPanelRect(cx - 36, cy - 100, 72, 4, kAccent);

    char copy[192];
    const char* safe_message = PanelSafeActionHintTitle(
        (message != nullptr && message[0] != '\0') ? message : Lang::Strings::PLEASE_WAIT);
    std::snprintf(copy, sizeof(copy), "%s",
                  (safe_message != nullptr && safe_message[0] != '\0') ? safe_message : "Please wait...");

    const int y = PaintPanelUtf8WrappedCentered(copy, cy - 54, width_ - 88, 4, 34, kTitle, kBg);

    const char* hint = PanelSafeActionHintSubtitle(
        (subtitle != nullptr && subtitle[0] != '\0') ? subtitle : Lang::Strings::PLEASE_WAIT);
    PaintPanelUtf8WrappedCentered(hint, std::max(y + 10, cy + 52), width_ - 104, 2, 30, kHint, kBg);
}

bool BrookesiaDisplay::PaintEarlyLvglActionHint(const char* message, const char* subtitle)
{
    if (lvgl_suspended_ || lvgl_.display == nullptr) {
        return false;
    }
    if (!lvgl_.Lock(500)) {
        ESP_LOGW(TAG, "PaintEarlyLvglActionHint: LVGL lock timeout");
        return false;
    }

    bool painted = false;
    lv_obj_t* screen = lv_screen_active();
    if (screen != nullptr) {
        const char* text = (message != nullptr && message[0] != '\0') ? message : Lang::Strings::PLEASE_WAIT;
        const char* hint_text = (subtitle != nullptr && subtitle[0] != '\0') ? subtitle : Lang::Strings::PLEASE_WAIT;

        lv_obj_clean(screen);
        lv_obj_set_style_bg_color(screen, lv_color_hex(0x071225), 0);
        lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);

        lv_obj_t* accent = lv_obj_create(screen);
        lv_obj_remove_style_all(accent);
        lv_obj_set_size(accent, 72, 4);
        lv_obj_set_style_bg_color(accent, lv_color_hex(0x45E6FF), 0);
        lv_obj_set_style_bg_opa(accent, LV_OPA_COVER, 0);
        lv_obj_align(accent, LV_ALIGN_CENTER, 0, -104);

        lv_obj_t* title = lv_label_create(screen);
        lv_obj_set_width(title, width_ - 48);
        lv_label_set_long_mode(title, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_color(title, lv_color_white(), 0);
        lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(title, brookesia_ui::BigFont(), 0);
        lv_label_set_text(title, text);
        lv_obj_align(title, LV_ALIGN_CENTER, 0, -30);

        lv_obj_t* hint = lv_label_create(screen);
        lv_obj_set_width(hint, width_ - 64);
        lv_obj_set_style_text_color(hint, lv_color_hex(0x9AB0C4), 0);
        lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(hint, brookesia_ui::BigFont(), 0);
        lv_label_set_text(hint, hint_text);
        lv_obj_align(hint, LV_ALIGN_CENTER, 0, 74);

        lv_obj_invalidate(screen);
        lv_refr_now(lvgl_.display);
        painted = true;
        ESP_LOGI(TAG, "PaintEarlyLvglActionHint done: %s / %s", text, hint_text);
    } else {
        ESP_LOGW(TAG, "PaintEarlyLvglActionHint: active screen is null");
    }

    lvgl_.Unlock();
    return painted;
}

void BrookesiaDisplay::StopLvglForExclusivePanelPaint()
{
    boot_animation_running_ = false;
    if (notification_timer_ != nullptr) {
        esp_timer_stop(notification_timer_);
    }
    if (ring_anim_timer_ != nullptr) {
        esp_timer_stop(ring_anim_timer_);
    }

    if (lvgl_suspended_) {
        DetachLvglPanelIoCallbacks();
        return;
    }

    /* 与配网 Suspend 相同：先干净收尾 UI，再 Deinit，再清 color-done。 */
    if (Lock(800)) {
        pending_notification_.clear();
        status_toast_active_ = false;
        if (toast_label_ != nullptr) {
            lv_obj_add_flag(toast_label_, LV_OBJ_FLAG_HIDDEN);
        }
        pages_.DismissAlarmRinging();
        StopEmotionEaf();
        HideAllSubPages();
        SetRingMenuVisible(false);
        SetHomeLayerVisible(false);
        if (wifi_qr_screen_ != nullptr) {
            lv_obj_add_flag(wifi_qr_screen_, LV_OBJ_FLAG_HIDDEN);
        }
        wifi_qr_page_visible_ = false;
        if (fullscreen_action_overlay_ != nullptr) {
            lv_obj_delete(fullscreen_action_overlay_);
            fullscreen_action_overlay_ = nullptr;
        }
        Unlock();
    } else {
        StopEmotionEaf();
    }

    if (lvgl_.display != nullptr) {
        lvgl_.Deinit();
    }
    DetachLvglPanelIoCallbacks();
    lvgl_suspended_ = true;
    root_screen_ = nullptr;
    home_screen_ = nullptr;
    ring_screen_ = nullptr;
    subpage_screen_ = nullptr;
    toast_label_ = nullptr;
    fullscreen_action_overlay_ = nullptr;
    emotion_img_ = nullptr;
    emotion_box_ = nullptr;
    boot_overlay_ = nullptr;
    boot_img_ = nullptr;
    status_label_ = nullptr;
    chat_label_ = nullptr;
    power_overlay_label_ = nullptr;
    wifi_qr_screen_ = nullptr;
    /* Drain any LVGL SPI still in flight, then exclusive paint is sync-waited. */
    vTaskDelay(pdMS_TO_TICKS(40));
    if (panel_ != nullptr) {
        uint16_t flush_px = 0;
        DrawPanelBitmapSynced(panel_, 0, 0, 1, 1, &flush_px);
    }
}

void BrookesiaDisplay::ShowFullscreenActionHint(const char* message, const char* subtitle, int hold_ms,
                                                bool keep_barrier)
{
    const char* text = (message != nullptr && message[0] != '\0') ? message : Lang::Strings::PLEASE_WAIT;
    const char* hint_text = (subtitle != nullptr && subtitle[0] != '\0') ? subtitle : Lang::Strings::PLEASE_WAIT;
    ESP_LOGI(TAG, "ShowFullscreenActionHint: %s / %s (%d ms)%s", text, hint_text, hold_ms,
             keep_barrier ? " [keep]" : "");
    last_action_hint_title_ = text;
    last_action_hint_subtitle_ = hint_text;

    if (root_screen_ == nullptr) {
        fullscreen_action_hint_active_ = true;
        boot_animation_running_ = false;
        if (PaintEarlyLvglActionHint(text, hint_text)) {
            if (hold_ms > 0) {
                vTaskDelay(pdMS_TO_TICKS(hold_ms));
            }
            fullscreen_action_hint_active_ = keep_barrier;
            return;
        }
        ESP_LOGW(TAG, "ShowFullscreenActionHint early fallback to panel paint");
        PaintFullscreenActionHintPanel(text, hint_text);
        if (hold_ms > 0) {
            vTaskDelay(pdMS_TO_TICKS(hold_ms));
        }
        fullscreen_action_hint_active_ = keep_barrier;
        return;
    }

    if (auto* codec = Board::GetInstance().GetAudioCodec()) {
        codec->EnableInput(false);
        codec->EnableOutput(false);
    }
    Board::GetInstance().SetAudioAnalysisMode(AudioAnalysisMode::DISABLED);

    fullscreen_action_hint_active_ = true;
    boot_animation_running_ = false;

    if (keep_barrier) {
        /*
         * 关机/重启：必须先停 LVGL 再刷屏。
         * 持锁直写仍会被「飞行中」的 40 行 DMA 撕成半屏；配网成功页已验证 Deinit→直写可行。
         * 只画一次，hold 期间不再复描，否则会整屏闪烁。
         */
        StopLvglForExclusivePanelPaint();
        PaintFullscreenActionHintPanel(text, hint_text);
        EnsureActionHintBacklightOn();

        if (hold_ms > 0) {
            vTaskDelay(pdMS_TO_TICKS(hold_ms));
        }
        fullscreen_action_hint_active_ = true;
        return;
    }

    /*
     * 临时提示（等待充电）：尽量不动 LVGL 生命周期。
     * 持锁期间直写，降低条带刷新抢屏概率。
     */
    const bool locked = Lock(2000);
    if (locked) {
        if (notification_timer_ != nullptr) {
            esp_timer_stop(notification_timer_);
        }
        StopEmotionEaf();
        if (toast_label_ != nullptr) {
            lv_obj_add_flag(toast_label_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    PaintFullscreenActionHintPanel(text, hint_text);
    EnsureActionHintBacklightOn();

    int remaining = hold_ms > 0 ? hold_ms : 0;
    while (remaining > 0) {
        const int slice = remaining > 200 ? 200 : remaining;
        vTaskDelay(pdMS_TO_TICKS(slice));
        remaining -= slice;
    }

    if (locked) {
        Unlock();
    }
    fullscreen_action_hint_active_ = false;
}

void BrookesiaDisplay::ShowNetworkRestartHint(const char* message, int hold_ms)
{
    const char* text = (message != nullptr && message[0] != '\0') ? message : Lang::Strings::RESTARTING_SOON;
    /* 调用方随后会重启；keep_barrier 保证提示完整不被条带刷新撕开。 */
    ShowFullscreenActionHint(text, Lang::Strings::PLEASE_WAIT, hold_ms, true);
}

void BrookesiaDisplay::ShowTemporaryFullscreenHint(const char* message, int hold_ms)
{
    const char* text = (message != nullptr && message[0] != '\0') ? message : Lang::Strings::PLEASE_WAIT;
    /* 不 stop LVGL，供启动等待充电等后续仍要 SetupUI 的场景。 */
    ShowFullscreenActionHint(text, Lang::Strings::BATTERY_NEED_CHARGE, hold_ms, false);
}

bool BrookesiaDisplay::LoadMmapIcon(const char* icon_name, lv_image_dsc_t* out_dsc, std::vector<uint8_t>* cache)
{
    if (assets_ == nullptr || icon_name == nullptr || out_dsc == nullptr || cache == nullptr) {
        return false;
    }
    return LoadGfxIconFromMmap(assets_, icon_name, out_dsc, cache);
}

bool BrookesiaDisplay::TryDismissAlarmFromHeadTouch()
{
    if (!pages_.IsAlarmRinging()) {
        return false;
    }
    if (!Lock(100)) {
        return false;
    }
    pages_.DismissAlarmRinging();
    RestoreHomeAfterAlarmDismiss();
    Unlock();
    return true;
}

void BrookesiaDisplay::BuildWifiQrUi()
{
    if (wifi_qr_ui_built_ || root_screen_ == nullptr) {
        return;
    }

    wifi_qr_screen_ = lv_obj_create(root_screen_);
    lv_obj_remove_style_all(wifi_qr_screen_);
    lv_obj_set_size(wifi_qr_screen_, width_, height_);
    lv_obj_set_style_bg_color(wifi_qr_screen_, lv_color_hex(0x071225), 0);
    lv_obj_set_style_bg_opa(wifi_qr_screen_, LV_OPA_COVER, 0);
    lv_obj_add_flag(wifi_qr_screen_, LV_OBJ_FLAG_HIDDEN);

    wifi_qr_title_ = lv_label_create(wifi_qr_screen_);
    lv_obj_set_width(wifi_qr_title_, 220);
    lv_label_set_long_mode(wifi_qr_title_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(wifi_qr_title_, lv_color_white(), 0);
    lv_obj_set_style_text_align(wifi_qr_title_, LV_TEXT_ALIGN_CENTER, 0);
    brookesia_ui::ApplyTextFont(wifi_qr_title_);
    lv_label_set_text(wifi_qr_title_, Lang::Strings::WIFI_QR_TITLE);
    lv_obj_align(wifi_qr_title_, LV_ALIGN_TOP_MID, 0, 28);

#if LV_USE_QRCODE
    wifi_qrcode_ = lv_qrcode_create(wifi_qr_screen_);
    lv_qrcode_set_size(wifi_qrcode_, 178);
    lv_qrcode_set_dark_color(wifi_qrcode_, lv_color_black());
    lv_qrcode_set_light_color(wifi_qrcode_, lv_color_white());
    lv_obj_align(wifi_qrcode_, LV_ALIGN_TOP_MID, 0, 96);
#else
    wifi_qrcode_ = lv_label_create(wifi_qr_screen_);
    lv_obj_set_width(wifi_qrcode_, width_ - 48);
    lv_obj_set_style_text_color(wifi_qrcode_, lv_color_white(), 0);
    lv_obj_set_style_text_align(wifi_qrcode_, LV_TEXT_ALIGN_CENTER, 0);
    brookesia_ui::ApplyTextFont(wifi_qrcode_);
    lv_label_set_text(wifi_qrcode_, "(QR disabled)");
    lv_obj_align(wifi_qrcode_, LV_ALIGN_TOP_MID, 0, 120);
#endif

    wifi_qr_device_ = lv_label_create(wifi_qr_screen_);
    lv_obj_set_width(wifi_qr_device_, 260);
    lv_label_set_long_mode(wifi_qr_device_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_color(wifi_qr_device_, lv_color_hex(0x45E6FF), 0);
    lv_obj_set_style_text_align(wifi_qr_device_, LV_TEXT_ALIGN_CENTER, 0);
    brookesia_ui::ApplyTextFont(wifi_qr_device_);
    lv_obj_align(wifi_qr_device_, LV_ALIGN_TOP_MID, 0, 274);

    wifi_qr_hint_ = lv_label_create(wifi_qr_screen_);
    lv_obj_set_style_text_color(wifi_qr_hint_, lv_color_hex(0xC8D3E0), 0);
    brookesia_ui::ApplyTextFont(wifi_qr_hint_);
    ApplyWifiQrHintStyle(wifi_qr_hint_);
    lv_label_set_text(wifi_qr_hint_, Lang::Strings::WIFI_QR_HINT);
    lv_obj_align(wifi_qr_hint_, LV_ALIGN_TOP_MID, 0, 300);

    wifi_qr_ui_built_ = true;
    ESP_LOGI(TAG, "WiFi QR UI built");
}

void BrookesiaDisplay::SetWifiQrUiVisible(bool visible)
{
    if (wifi_qr_screen_ == nullptr) {
        return;
    }
    if (visible) {
        lv_obj_clear_flag(wifi_qr_screen_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(wifi_qr_screen_);
    } else {
        lv_obj_add_flag(wifi_qr_screen_, LV_OBJ_FLAG_HIDDEN);
    }
}

void BrookesiaDisplay::ShowQRCode(const char* url, const char* device_name)
{
    ESP_LOGI(TAG, "ShowQRCode: %s", url ? url : "");
    if (url == nullptr || url[0] == '\0') {
        return;
    }
    if (!Lock(3000)) {
        ESP_LOGW(TAG, "ShowQRCode: display lock timeout");
        return;
    }

    wifi_qr_page_visible_ = true;
    wifi_config_hint_active_ = false;
    HideAllSubPages();
    if (ring_anim_timer_) {
        esp_timer_stop(ring_anim_timer_);
    }
    ring_menu_visible_ = false;
    if (ring_screen_ != nullptr) {
        lv_obj_add_flag(ring_screen_, LV_OBJ_FLAG_HIDDEN);
        UpdateRingMenuGeometry(360);
    }
    SetHomeLayerVisible(false);
    if (chat_label_ != nullptr) {
        lv_obj_add_flag(chat_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (status_label_ != nullptr) {
        lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
    }
    /* Activation / version-check toasts must not cover the QR. */
    status_toast_active_ = false;
    if (toast_label_ != nullptr) {
        lv_label_set_text(toast_label_, "");
        lv_obj_add_flag(toast_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (notification_timer_ != nullptr) {
        esp_timer_stop(notification_timer_);
    }
    pending_notification_.clear();

    BuildWifiQrUi();
#if LV_USE_QRCODE
    if (wifi_qrcode_ != nullptr) {
        const lv_result_t res = lv_qrcode_update(wifi_qrcode_, url, static_cast<uint32_t>(std::strlen(url)));
        if (res != LV_RESULT_OK) {
            ESP_LOGW(TAG, "lv_qrcode_update failed");
        }
    }
#else
    if (wifi_qrcode_ != nullptr) {
        lv_label_set_text(wifi_qrcode_, url);
    }
#endif
    if (wifi_qr_title_ != nullptr) {
        lv_label_set_text(wifi_qr_title_, Lang::Strings::WIFI_QR_TITLE);
    }
    if (wifi_qr_hint_ != nullptr) {
        ApplyWifiQrHintStyle(wifi_qr_hint_);
        lv_label_set_text(wifi_qr_hint_, Lang::Strings::WIFI_QR_HINT);
    }
    if (wifi_qr_device_ != nullptr) {
        lv_label_set_text(wifi_qr_device_, (device_name != nullptr && device_name[0] != '\0') ? device_name : "");
    }
    SetWifiQrUiVisible(true);
    if (wifi_qr_screen_ != nullptr) {
        lv_obj_move_foreground(wifi_qr_screen_);
    }
    if (root_screen_ != nullptr) {
        lv_obj_invalidate(root_screen_);
    }
    if (lvgl_.display != nullptr) {
        lv_refr_now(lvgl_.display);
    }
    Unlock();
}

void BrookesiaDisplay::HideQRCode()
{
    ESP_LOGI(TAG, "HideQRCode");
    if (!Lock(3000)) {
        return;
    }
    wifi_qr_page_visible_ = false;
    SetWifiQrUiVisible(false);

    // ShowQRCode hides the complete home layer. Restore it after activation
    // succeeds, otherwise the display can remain on a black background until
    // another state change happens to redraw the UI.
    home_chat_visible_ = true;
    if (home_screen_ != nullptr) {
        lv_obj_clear_flag(home_screen_, LV_OBJ_FLAG_HIDDEN);
    }
    if (!IsStartupPhase() && !boot_animation_running_) {
        if (status_label_ != nullptr) {
            lv_obj_clear_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
        }
        SetStatusIconsVisible(true);
        RefreshNetworkStatusIcon(true);
        RefreshBatteryStatusIcon();
    }
    RaiseHomeChrome();
    ApplyEmotionIcon(current_emotion_file_.c_str());
    if (root_screen_ != nullptr) {
        lv_obj_invalidate(root_screen_);
    }
    Unlock();
}

void BrookesiaDisplay::ReleaseWifiQrUi()
{
    ESP_LOGI(TAG, "ReleaseWifiQrUi");
    /* BLUFI 已销毁 LVGL 对象树：指针早已置空，勿再抢锁（会直接失败）。 */
    if (lvgl_suspended_ || lvgl_.display == nullptr) {
        wifi_qr_page_visible_ = false;
        wifi_config_hint_active_ = false;
        wifi_qr_screen_ = nullptr;
        wifi_qr_title_ = nullptr;
        wifi_qrcode_ = nullptr;
        wifi_qr_device_ = nullptr;
        wifi_qr_hint_ = nullptr;
        wifi_qr_ui_built_ = false;
        return;
    }
    if (!Lock(3000)) {
        return;
    }
    wifi_qr_page_visible_ = false;
    wifi_config_hint_active_ = false;
    SetWifiQrUiVisible(false);
    if (wifi_qr_screen_ != nullptr) {
        lv_obj_delete(wifi_qr_screen_);
        wifi_qr_screen_ = nullptr;
        wifi_qr_title_ = nullptr;
        wifi_qrcode_ = nullptr;
        wifi_qr_device_ = nullptr;
        wifi_qr_hint_ = nullptr;
        wifi_qr_ui_built_ = false;
    }
    Unlock();
}

void BrookesiaDisplay::SetWifiConfigHint(const char* status, const char* hint)
{
    if (wifi_qr_page_visible_) {
        return;
    }
    ESP_LOGI(TAG, "SetWifiConfigHint: status=%s hint=%s", status ? status : "(null)", hint ? hint : "(null)");
    if (!Lock(1000)) {
        ESP_LOGW(TAG, "SetWifiConfigHint: display lock timeout");
        return;
    }
    wifi_config_hint_active_ = true;
    HideAllSubPages();
    if (ring_anim_timer_) {
        esp_timer_stop(ring_anim_timer_);
    }
    ring_menu_visible_ = false;
    if (ring_screen_ != nullptr) {
        lv_obj_add_flag(ring_screen_, LV_OBJ_FLAG_HIDDEN);
        UpdateRingMenuGeometry(360);
    }
    home_chat_visible_ = true;
    if (home_screen_ != nullptr) {
        lv_obj_clear_flag(home_screen_, LV_OBJ_FLAG_HIDDEN);
    }
    // Clear ordinary notifications too: they may still cover the center after
    // their timer has been stopped, even when status_toast_active_ is false.
    status_toast_active_ = false;
    if (toast_label_ != nullptr) {
        lv_label_set_text(toast_label_, "");
        lv_obj_add_flag(toast_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (notification_timer_ != nullptr) {
        esp_timer_stop(notification_timer_);
    }
    pending_notification_.clear();

    SetStatusIconsVisible(false);
    if (clock_label_ != nullptr) {
        lv_obj_add_flag(clock_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (emotion_img_ != nullptr) {
        lv_obj_add_flag(emotion_img_, LV_OBJ_FLAG_HIDDEN);
    }
    if (emotion_box_ != nullptr) {
        lv_obj_add_flag(emotion_box_, LV_OBJ_FLAG_HIDDEN);
    }
    if (status != nullptr && status[0] != '\0') {
        last_startup_status_ = status;
    }
    if (chat_label_ != nullptr) {
        // The hotspot instructions own the center; wrap so SSID and URL remain
        // readable together instead of scrolling through a bottom subtitle.
        lv_obj_set_width(chat_label_, width_ - 88);
        lv_label_set_long_mode(chat_label_, LV_LABEL_LONG_WRAP);
        if (hint != nullptr && hint[0] != '\0') {
            lv_label_set_text(chat_label_, hint);
            lv_obj_align(chat_label_, LV_ALIGN_CENTER, 0, 0);
            lv_obj_clear_flag(chat_label_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(chat_label_);
        } else {
            lv_label_set_text(chat_label_, "");
            lv_obj_add_flag(chat_label_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (status_label_ != nullptr) {
        if (status != nullptr && status[0] != '\0') {
            lv_label_set_text(status_label_, status);
            lv_obj_clear_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(status_label_);
        } else {
            lv_label_set_text(status_label_, "");
            lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (root_screen_ != nullptr) {
        lv_obj_invalidate(root_screen_);
    }
    if (lvgl_.display != nullptr) {
        lv_refr_now(lvgl_.display);
    }
    Unlock();
}

void BrookesiaDisplay::ClearWifiConfigHint()
{
    if (!wifi_config_hint_active_) {
        return;
    }
    ESP_LOGI(TAG, "ClearWifiConfigHint");
    wifi_config_hint_active_ = false;
    if (!Lock(100)) {
        return;
    }
    if (chat_label_ != nullptr) {
        lv_label_set_text(chat_label_, "");
        lv_obj_add_flag(chat_label_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_width(chat_label_, width_ - 48);
        lv_label_set_long_mode(chat_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_obj_align(chat_label_, LV_ALIGN_BOTTOM_MID, 0, -36);
    }
    Unlock();
}

bool BrookesiaDisplay::MountEafAssets()
{
    if (assets_ != nullptr) {
        return true;
    }

    mmap_assets_config_t cfg = {
        .partition_label = "assets",
        .max_files = 128,
        .checksum = 0,
        .flags = {
            .mmap_enable = true,
            .app_bin_check = false,
        },
    };

    if (mmap_assets_new(&cfg, &assets_) != ESP_OK) {
        ESP_LOGE(TAG, "mmap assets init failed");
        return false;
    }

    const size_t file_count = mmap_assets_get_stored_files(assets_);
    if (file_count == 0) {
        ESP_LOGE(TAG, "No files in assets partition");
        return false;
    }

    fs_cfg_t fs_cfg = {
        .fs_letter = 'A',
        .fs_nums = static_cast<int>(file_count),
        .fs_assets = assets_,
    };

    if (esp_lv_adapter_fs_mount(&fs_cfg, &fs_handle_) != ESP_OK) {
        ESP_LOGE(TAG, "LVGL FS mount failed");
        return false;
    }

    brookesia_ui::InitTextFontFromMmap(assets_);

    ESP_LOGI(TAG, "Mounted %u mmap assets on A:", static_cast<unsigned>(file_count));
    if (file_count < 30) {
        ESP_LOGW(TAG, "Assets partition looks like default build (%u files); ring icons need emote assets (reflash with FLASH_EXPRESSION_ASSETS)",
                 static_cast<unsigned>(file_count));
    }
    return true;
}

void BrookesiaDisplay::BuildHomeScreen()
{
    home_screen_ = lv_obj_create(root_screen_);
    lv_obj_remove_style_all(home_screen_);
    lv_obj_set_size(home_screen_, width_, height_);
    lv_obj_set_style_bg_color(home_screen_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(home_screen_, LV_OPA_COVER, 0);
    lv_obj_center(home_screen_);

    status_label_ = lv_label_create(home_screen_);
    lv_obj_set_width(status_label_, width_ - 140);
    lv_label_set_long_mode(status_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_color(status_label_, lv_color_white(), 0);
    lv_obj_set_style_text_align(status_label_, LV_TEXT_ALIGN_CENTER, 0);
    brookesia_ui::ApplyTextFont(status_label_);
    lv_label_set_text(status_label_, "");
    lv_obj_align(status_label_, LV_ALIGN_TOP_MID, 0, 36);
    lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);

    /* Network / battery status icons — Emote layout (360 round): left signal, right battery. */
    network_label_ = lv_label_create(home_screen_);
    lv_obj_set_style_text_font(network_label_, &font_awesome_20_4, 0);
    lv_obj_set_style_text_color(network_label_, lv_color_white(), 0);
    lv_label_set_text(network_label_, FONT_AWESOME_SIGNAL_OFF);
    lv_obj_align(network_label_, LV_ALIGN_TOP_MID, -100, 37);
    network_icon_ = FONT_AWESOME_SIGNAL_OFF;
    lv_obj_add_flag(network_label_, LV_OBJ_FLAG_HIDDEN);

    network_4g_label_ = lv_label_create(home_screen_);
    lv_obj_set_style_text_font(network_4g_label_, &font_puhui_basic_20_4, 0);
    lv_obj_set_style_text_color(network_4g_label_, lv_color_white(), 0);
    lv_label_set_text(network_4g_label_, "4G");
    lv_obj_align(network_4g_label_, LV_ALIGN_TOP_MID, -126, 39);
    lv_obj_add_flag(network_4g_label_, LV_OBJ_FLAG_HIDDEN);

    battery_label_ = lv_label_create(home_screen_);
    lv_obj_set_style_text_font(battery_label_, &font_awesome_20_4, 0);
    lv_obj_set_style_text_color(battery_label_, lv_color_white(), 0);
    lv_label_set_text(battery_label_, FONT_AWESOME_BATTERY_FULL);
    /* Was -48 — too close to the round rim; nudge toward center. */
    lv_obj_align(battery_label_, LV_ALIGN_TOP_RIGHT, -72, 35);
    battery_icon_ = FONT_AWESOME_BATTERY_FULL;
    lv_obj_add_flag(battery_label_, LV_OBJ_FLAG_HIDDEN);

    clock_label_ = lv_label_create(home_screen_);
    lv_obj_set_style_text_color(clock_label_, lv_color_white(), 0);
    brookesia_ui::ApplyTextFont(clock_label_);
    lv_obj_align(clock_label_, LV_ALIGN_TOP_MID, 0, 36);
    lv_obj_add_flag(clock_label_, LV_OBJ_FLAG_HIDDEN);

    emotion_box_ = lv_obj_create(home_screen_);
    lv_obj_remove_style_all(emotion_box_);
    // Match Emote eye_anim: nearly full-width mirrored pair on 360 screen.
    lv_obj_set_size(emotion_box_, width_, std::max(180, height_ / 2));
    lv_obj_set_style_bg_opa(emotion_box_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(emotion_box_, 0, 0);
    lv_obj_set_style_pad_all(emotion_box_, 0, 0);
    lv_obj_add_flag(emotion_box_, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    lv_obj_align(emotion_box_, LV_ALIGN_LEFT_MID, 0, kEmotionAreaYOffset);

    emotion_img_ = lv_image_create(emotion_box_);
    lv_obj_set_style_bg_opa(emotion_img_, LV_OPA_TRANSP, 0);
    lv_image_set_inner_align(emotion_img_, LV_IMAGE_ALIGN_TOP_LEFT);
    lv_image_set_scale(emotion_img_, 256);
    lv_image_set_pivot(emotion_img_, 0, 0);
    lv_image_set_antialias(emotion_img_, true);
    lv_obj_align(emotion_img_, LV_ALIGN_LEFT_MID, kEmotionEyeLeftX, 0);
    lv_obj_add_flag(emotion_img_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(emotion_box_, LV_OBJ_FLAG_HIDDEN);

    chat_label_ = lv_label_create(home_screen_);
    lv_obj_set_width(chat_label_, width_ - 48);
    lv_label_set_long_mode(chat_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_color(chat_label_, lv_color_white(), 0);
    lv_obj_set_style_text_align(chat_label_, LV_TEXT_ALIGN_CENTER, 0);
    brookesia_ui::ApplyTextFont(chat_label_);
    lv_obj_align(chat_label_, LV_ALIGN_BOTTOM_MID, 0, -36);
    lv_obj_add_flag(chat_label_, LV_OBJ_FLAG_HIDDEN);

    power_overlay_label_ = lv_label_create(home_screen_);
    lv_obj_set_width(power_overlay_label_, width_ - 40);
    lv_label_set_long_mode(power_overlay_label_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(power_overlay_label_, lv_color_white(), 0);
    lv_obj_set_style_text_align(power_overlay_label_, LV_TEXT_ALIGN_CENTER, 0);
    brookesia_ui::ApplyTextFont(power_overlay_label_);
    lv_obj_center(power_overlay_label_);
    lv_obj_add_flag(power_overlay_label_, LV_OBJ_FLAG_HIDDEN);

    RaiseHomeChrome();
}

void BrookesiaDisplay::RaiseHomeChrome()
{
    if (network_label_ != nullptr) {
        lv_obj_move_foreground(network_label_);
    }
    if (network_4g_label_ != nullptr) {
        lv_obj_move_foreground(network_4g_label_);
    }
    if (battery_label_ != nullptr) {
        lv_obj_move_foreground(battery_label_);
    }
    if (status_label_ != nullptr) {
        lv_obj_move_foreground(status_label_);
    }
    if (clock_label_ != nullptr) {
        lv_obj_move_foreground(clock_label_);
    }
    if (chat_label_ != nullptr) {
        lv_obj_move_foreground(chat_label_);
    }
    if (power_overlay_label_ != nullptr) {
        lv_obj_move_foreground(power_overlay_label_);
    }
}

void BrookesiaDisplay::SetStatusIconsVisible(bool visible)
{
    if (network_label_ != nullptr) {
        if (visible) {
            lv_obj_clear_flag(network_label_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(network_label_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (network_4g_label_ != nullptr) {
        /* Always hide — status bar shows network icon only. */
        lv_obj_add_flag(network_4g_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (battery_label_ != nullptr) {
        if (visible) {
            lv_obj_clear_flag(battery_label_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(battery_label_, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void BrookesiaDisplay::RefreshNetworkStatusIcon(bool force_update)
{
    if (network_label_ == nullptr) {
        return;
    }
    bool is_4g = false;
    auto* dual_board = dynamic_cast<DualNetworkBoard*>(&Board::GetInstance());
    if (dual_board != nullptr) {
        is_4g = dual_board->GetNetworkType() == NetworkType::ML307;
    }

    static int64_t s_last_us = 0;
    static bool s_cached_4g = false;
    const int64_t now_us = esp_timer_get_time();
    const bool due = force_update || s_last_us == 0 || (now_us - s_last_us) >= 10LL * 1000 * 1000 ||
                     s_cached_4g != is_4g;
    if (due) {
        const char* icon = Board::GetInstance().GetNetworkStateIcon();
        network_icon_ = icon != nullptr ? icon : FONT_AWESOME_SIGNAL_OFF;
        s_cached_4g = is_4g;
        s_last_us = now_us;
        lv_label_set_text(network_label_, network_icon_);
    }

    if (!IsStartupPhase() && home_chat_visible_ && !ring_menu_visible_ && !wifi_qr_page_visible_ &&
        !IsModuleSubPageVisible()) {
        lv_obj_clear_flag(network_label_, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(network_label_, LV_OBJ_FLAG_HIDDEN);
    }
    /* Icon only — do not show "4G"/"WIFI" text beside the network glyph. */
    if (network_4g_label_ != nullptr) {
        lv_obj_add_flag(network_4g_label_, LV_OBJ_FLAG_HIDDEN);
    }
}

void BrookesiaDisplay::RefreshBatteryStatusIcon()
{
    if (battery_label_ == nullptr) {
        return;
    }

    const bool show = !IsStartupPhase() && home_chat_visible_ && !ring_menu_visible_ && !wifi_qr_page_visible_ &&
                      !IsModuleSubPageVisible();
    if (!show) {
        lv_obj_add_flag(battery_label_, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    int battery_level = 0;
    bool charging = false;
    bool discharging = false;
    if (!Board::GetInstance().GetBatteryLevel(battery_level, charging, discharging)) {
        lv_obj_add_flag(battery_label_, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    const char* icon = nullptr;
    if (charging) {
        icon = FONT_AWESOME_BATTERY_BOLT;
    } else {
        const char* levels[] = {
            FONT_AWESOME_BATTERY_EMPTY,
            FONT_AWESOME_BATTERY_QUARTER,
            FONT_AWESOME_BATTERY_HALF,
            FONT_AWESOME_BATTERY_THREE_QUARTERS,
            FONT_AWESOME_BATTERY_FULL,
            FONT_AWESOME_BATTERY_FULL,
        };
        icon = levels[std::max(0, std::min(100, battery_level)) / 20];
    }
    if (battery_icon_ != icon) {
        battery_icon_ = icon;
        lv_label_set_text(battery_label_, battery_icon_);
    }
    lv_obj_clear_flag(battery_label_, LV_OBJ_FLAG_HIDDEN);
}


bool BrookesiaDisplay::ShouldAnimateEmotionEaf() const
{
    return home_chat_visible_ && !ring_menu_visible_ && !IsModuleSubPageVisible();
}

void BrookesiaDisplay::StopIdleEmotionRotation()
{
    if (idle_emotion_timer_ != nullptr) {
        esp_timer_stop(idle_emotion_timer_);
    }
    idle_emotion_rotation_active_ = false;
}

void BrookesiaDisplay::RestartIdleEmotionTimer()
{
    if (idle_emotion_timer_ == nullptr || !idle_emotion_rotation_active_) {
        return;
    }
    esp_timer_stop(idle_emotion_timer_);
    esp_timer_start_periodic(idle_emotion_timer_, kIdleEmotionIntervalUs);
}

void BrookesiaDisplay::SyncIdleEmotionIndexFromCurrent()
{
    for (size_t i = 0; i < kIdleEmotionCount; ++i) {
        if (current_emotion_file_ == kIdleEmotions[i]) {
            idle_emotion_index_ = i;
            return;
        }
    }
}

void BrookesiaDisplay::SyncIdleEmotionRotation()
{
    const auto state = Application::GetInstance().GetDeviceState();
    const bool want = state == kDeviceStateIdle && ShouldAnimateEmotionEaf() && !boot_animation_running_ &&
                      !IsStartupPhase() && !wifi_config_hint_active_;
    if (!want) {
        StopIdleEmotionRotation();
        return;
    }
    if (idle_emotion_rotation_active_) {
        return;
    }
    if (idle_emotion_timer_ == nullptr) {
        return;
    }
    SyncIdleEmotionIndexFromCurrent();
    idle_emotion_rotation_active_ = true;
    esp_timer_stop(idle_emotion_timer_);
    esp_timer_start_periodic(idle_emotion_timer_, kIdleEmotionIntervalUs);
}

void BrookesiaDisplay::AdvanceIdleEmotion()
{
    if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
        StopIdleEmotionRotation();
        return;
    }
    if (!ShouldAnimateEmotionEaf() || boot_animation_running_ || IsStartupPhase() || wifi_config_hint_active_) {
        return;
    }
    idle_emotion_index_ = (idle_emotion_index_ + 1) % kIdleEmotionCount;
    const char* next = kIdleEmotions[idle_emotion_index_];
    DisplayLockGuard guard(this);
    if (!guard.locked()) {
        return;
    }
    idle_emotion_advancing_ = true;
    ApplyEmotionIcon(next);
    idle_emotion_advancing_ = false;
}

void BrookesiaDisplay::OnIdleEmotionTimer(void* arg)
{
    auto* self = static_cast<BrookesiaDisplay*>(arg);
    if (self == nullptr) {
        return;
    }
    Application::GetInstance().Schedule([self]() { self->AdvanceIdleEmotion(); });
}

void BrookesiaDisplay::ConfigureEmotionImageLayout(int pair_w, int pair_h)
{
    if (emotion_box_ == nullptr || emotion_img_ == nullptr || pair_w <= 0 || pair_h <= 0) {
        return;
    }

    // Emote places eye_anim at LEFT_MID (x=10) and lets gfx auto-mirror fill the screen.
    // Keep 1:1 scale so the mirrored pair matches the original Vocat look.
    lv_obj_set_size(emotion_box_, width_, std::max(pair_h + 40, height_ / 2));
    lv_obj_align(emotion_box_, LV_ALIGN_LEFT_MID, 0, kEmotionAreaYOffset);
    lv_obj_set_size(emotion_img_, pair_w, pair_h);
    lv_image_set_pivot(emotion_img_, 0, 0);
    lv_image_set_scale(emotion_img_, 256);
    lv_obj_align(emotion_img_, LV_ALIGN_LEFT_MID, kEmotionEyeLeftX, 0);
}

void BrookesiaDisplay::ConfigureEmotionImageLayoutCentered(int frame_w, int frame_h)
{
    if (emotion_box_ == nullptr || emotion_img_ == nullptr || frame_w <= 0 || frame_h <= 0) {
        return;
    }
    lv_obj_set_size(emotion_box_, width_, height_);
    lv_obj_align(emotion_box_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_size(emotion_img_, frame_w, frame_h);
    lv_image_set_pivot(emotion_img_, 0, 0);
    lv_image_set_scale(emotion_img_, 256);
    lv_obj_align(emotion_img_, LV_ALIGN_CENTER, 0, 0);
}

bool BrookesiaDisplay::ComposeMirroredEmotionFrame(const uint16_t* eye_rgb565, int eye_w, int eye_h,
                                                   uint16_t* pair_rgb565, int pair_w, int pair_h) const
{
    if (eye_rgb565 == nullptr || pair_rgb565 == nullptr || eye_w <= 0 || eye_h <= 0 || pair_w <= 0 ||
        pair_h <= 0 || pair_h < eye_h) {
        return false;
    }

    // Same formula as gfx_anim auto-mirror: gap = parent_w - (eye_w + left_x) * 2
    const int gap = width_ - ((eye_w + kEmotionEyeLeftX) * 2);
    const int expected_w = eye_w * 2 + std::max(gap, 0);
    if (pair_w < expected_w) {
        return false;
    }

    std::memset(pair_rgb565, 0, static_cast<size_t>(pair_w) * pair_h * sizeof(uint16_t));
    const int right_base = eye_w + std::max(gap, 0);
    for (int y = 0; y < eye_h; ++y) {
        const uint16_t* src = eye_rgb565 + static_cast<size_t>(y) * eye_w;
        uint16_t* dst = pair_rgb565 + static_cast<size_t>(y) * pair_w;
        for (int x = 0; x < eye_w; ++x) {
            const uint16_t px = src[x];
            dst[x] = px;
            dst[right_base + (eye_w - 1 - x)] = px;
        }
    }
    return true;
}

void BrookesiaDisplay::ShowEmotionFallbackIcon(const char* emotion)
{
    if (emotion_img_ == nullptr) {
        return;
    }
    if (boot_animation_running_) {
        // 开机动画正在使用 emotion_img_ 播放，绝不能在此期间隐藏/覆盖它，
        // 否则会出现“动画开头显示、没播完就变黑”的问题（SetupUI 的初始占位调用与
        // 开机动画任务存在竞态）。
        return;
    }
    if (IsStartupPhase()) {
        // 启动阶段不显示表情/占位图标，保持中间状态文字为唯一内容。
        lv_obj_add_flag(emotion_img_, LV_OBJ_FLAG_HIDDEN);
        if (emotion_box_ != nullptr) {
            lv_obj_add_flag(emotion_box_, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    const char* icon = "home";
    if (emotion != nullptr && (std::strcmp(emotion, "boot") == 0 || std::strcmp(emotion, "loading") == 0)) {
        icon = "qin3";
    }
    if (assets_ != nullptr && LoadGfxIconFromMmap(assets_, icon, &emotion_icon_dsc_, &emotion_icon_buf_)) {
        lv_image_set_src(emotion_img_, &emotion_icon_dsc_);
        lv_obj_clear_flag(emotion_img_, LV_OBJ_FLAG_HIDDEN);
        if (emotion_box_ != nullptr) {
            lv_obj_clear_flag(emotion_box_, LV_OBJ_FLAG_HIDDEN);
        }
        RaiseHomeChrome();
        return;
    }
    lv_obj_add_flag(emotion_img_, LV_OBJ_FLAG_HIDDEN);
}

void BrookesiaDisplay::StopEmotionEaf()
{
    ++emotion_eaf_token_;
    emotion_eaf_player_.Close();
    StopBootGifPlaybackLocked();
    FreeEmotionRgb565Buffers();
    if (emotion_eye_scratch_ != nullptr) {
        heap_caps_free(emotion_eye_scratch_);
        emotion_eye_scratch_ = nullptr;
        emotion_eye_scratch_cap_ = 0;
    }
    emotion_pair_w_ = 0;
    emotion_pair_h_ = 0;
    emotion_eaf_display_buf_ = 0;
    emotion_eaf_ready_buf_ = -1;
    emotion_eaf_invalidate_scheduled_ = false;
    std::memset(&emotion_eaf_display_dsc_, 0, sizeof(emotion_eaf_display_dsc_));
}

bool BrookesiaDisplay::EnsureBootAnimationOverlayLocked()
{
    if (root_screen_ == nullptr) {
        return false;
    }

    if (boot_overlay_ == nullptr) {
        boot_overlay_ = lv_obj_create(root_screen_);
        lv_obj_remove_style_all(boot_overlay_);
        lv_obj_set_size(boot_overlay_, width_, height_);
        lv_obj_set_style_bg_color(boot_overlay_, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(boot_overlay_, LV_OPA_COVER, 0);
        lv_obj_clear_flag(boot_overlay_, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(boot_overlay_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_center(boot_overlay_);

        boot_img_ = lv_image_create(boot_overlay_);
        lv_obj_set_style_bg_opa(boot_img_, LV_OPA_TRANSP, 0);
        lv_image_set_inner_align(boot_img_, LV_IMAGE_ALIGN_TOP_LEFT);
        lv_image_set_scale(boot_img_, 256);
        lv_image_set_pivot(boot_img_, 0, 0);
        lv_image_set_antialias(boot_img_, true);
        lv_obj_add_flag(boot_img_, LV_OBJ_FLAG_HIDDEN);
    }

    lv_obj_clear_flag(boot_overlay_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(boot_overlay_);
    return boot_img_ != nullptr;
}

void BrookesiaDisplay::HideBootAnimationOverlayLocked()
{
    if (boot_img_ != nullptr) {
        lv_image_set_src(boot_img_, nullptr);
        lv_obj_add_flag(boot_img_, LV_OBJ_FLAG_HIDDEN);
    }
    if (boot_overlay_ != nullptr) {
        lv_obj_add_flag(boot_overlay_, LV_OBJ_FLAG_HIDDEN);
    }
    boot_logo_showing_ = false;
}

void BrookesiaDisplay::StopBootGifPlaybackLocked(bool hide_overlay)
{
    ++boot_animation_token_;
    if (boot_gif_player_ != nullptr) {
        boot_gif_player_->Stop();
        boot_gif_player_.reset();
    }
    boot_logo_showing_ = false;
    if (hide_overlay) {
        HideBootAnimationOverlayLocked();
    }
}

void BrookesiaDisplay::FreeEmotionRgb565Buffers()
{
    for (int i = 0; i < 2; ++i) {
        if (emotion_eaf_rgb565_buf_[i] != nullptr) {
            heap_caps_free(emotion_eaf_rgb565_buf_[i]);
            emotion_eaf_rgb565_buf_[i] = nullptr;
        }
        emotion_eaf_rgb565_cap_[i] = 0;
    }
}

bool BrookesiaDisplay::EnsureEmotionRgb565Buffer(int index, size_t bytes)
{
    if (index < 0 || index > 1 || bytes == 0) {
        return false;
    }
    if (emotion_eaf_rgb565_buf_[index] != nullptr && emotion_eaf_rgb565_cap_[index] >= bytes) {
        return true;
    }
    if (emotion_eaf_rgb565_buf_[index] != nullptr) {
        heap_caps_free(emotion_eaf_rgb565_buf_[index]);
        emotion_eaf_rgb565_buf_[index] = nullptr;
        emotion_eaf_rgb565_cap_[index] = 0;
    }
    emotion_eaf_rgb565_buf_[index] = static_cast<uint8_t*>(heap_caps_aligned_alloc(
        kEmotionEafCacheLine, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (emotion_eaf_rgb565_buf_[index] == nullptr) {
        /* Never fall back to internal SRAM — mirrored EAF frames are 100KB+ and would
         * collapse the ~20KB free-SRAM headroom used by WiFi/TLS. */
        ESP_LOGW(TAG, "Emotion RGB565 PSRAM alloc failed (%u bytes)", static_cast<unsigned>(bytes));
        return false;
    }
    emotion_eaf_rgb565_cap_[index] = bytes;
    return true;
}

void BrookesiaDisplay::SyncEmotionRgb565Cache(const uint8_t* data, size_t bytes)
{
    if (data == nullptr || bytes == 0 || !esp_ptr_external_ram(data)) {
        return;
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(data);
    const uintptr_t aligned_addr = addr & ~(kEmotionEafCacheLine - 1);
    const size_t prefix = static_cast<size_t>(addr - aligned_addr);
    const size_t sync_size = ((bytes + prefix + kEmotionEafCacheLine - 1) / kEmotionEafCacheLine) * kEmotionEafCacheLine;
    esp_cache_msync(reinterpret_cast<void*>(aligned_addr), sync_size, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
}

bool BrookesiaDisplay::UpdateEmotionEafFramebuffer(uint32_t token)
{
    if (token != emotion_eaf_token_ || !emotion_eaf_player_.IsOpen() || emotion_img_ == nullptr) {
        return false;
    }
    int frame_w = 0;
    int frame_h = 0;
    if (!emotion_eaf_player_.GetFrameSize(frame_w, frame_h) || frame_w <= 0 || frame_h <= 0) {
        return false;
    }

    const size_t frame_bytes = static_cast<size_t>(frame_w) * frame_h * sizeof(uint16_t);
    if (emotion_eye_scratch_ == nullptr || emotion_eye_scratch_cap_ < frame_bytes) {
        if (emotion_eye_scratch_ != nullptr) {
            heap_caps_free(emotion_eye_scratch_);
            emotion_eye_scratch_ = nullptr;
            emotion_eye_scratch_cap_ = 0;
        }
        emotion_eye_scratch_ = static_cast<uint8_t*>(heap_caps_aligned_alloc(
            kEmotionEafCacheLine, frame_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (emotion_eye_scratch_ == nullptr) {
            ESP_LOGW(TAG, "Emotion eye scratch PSRAM alloc failed (%u bytes)",
                     static_cast<unsigned>(frame_bytes));
            return false;
        }
        emotion_eye_scratch_cap_ = frame_bytes;
    }

    if (!emotion_eaf_player_.DecodeCurrentFrame(reinterpret_cast<uint16_t*>(emotion_eye_scratch_),
                                                frame_bytes)) {
        return false;
    }

    /* If a previous frame is still waiting to present, flush it first so we do not
     * overwrite the only ready buffer (frame drop / hitch). */
    if (emotion_eaf_ready_buf_ >= 0) {
        PresentEmotionEafFrameLocked();
    }

    const int write_buf = 1 - emotion_eaf_display_buf_;
    int out_w = frame_w;
    int out_h = frame_h;
    size_t out_bytes = frame_bytes;

    if (emotion_eaf_mirror_) {
        // Original Emote EAF is a single eye; gfx_anim mirror:auto draws the other eye.
        const int gap = std::max(0, width_ - ((frame_w + kEmotionEyeLeftX) * 2));
        out_w = frame_w * 2 + gap;
        out_h = frame_h;
        out_bytes = static_cast<size_t>(out_w) * out_h * sizeof(uint16_t);
        if (!EnsureEmotionRgb565Buffer(write_buf, out_bytes)) {
            return false;
        }
        if (!ComposeMirroredEmotionFrame(reinterpret_cast<const uint16_t*>(emotion_eye_scratch_), frame_w,
                                         frame_h, reinterpret_cast<uint16_t*>(emotion_eaf_rgb565_buf_[write_buf]),
                                         out_w, out_h)) {
            return false;
        }
    } else {
        if (!EnsureEmotionRgb565Buffer(write_buf, out_bytes)) {
            return false;
        }
        std::memcpy(emotion_eaf_rgb565_buf_[write_buf], emotion_eye_scratch_, out_bytes);
    }

    emotion_pair_w_ = out_w;
    emotion_pair_h_ = out_h;
    emotion_eaf_ready_buf_ = write_buf;
    if (emotion_eaf_display_dsc_.header.magic != LV_IMAGE_HEADER_MAGIC ||
        emotion_eaf_display_dsc_.header.w != out_w || emotion_eaf_display_dsc_.header.h != out_h) {
        std::memset(&emotion_eaf_display_dsc_, 0, sizeof(emotion_eaf_display_dsc_));
        emotion_eaf_display_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
        emotion_eaf_display_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
        emotion_eaf_display_dsc_.header.w = out_w;
        emotion_eaf_display_dsc_.header.h = out_h;
        emotion_eaf_display_dsc_.header.stride = static_cast<uint32_t>(out_w) * sizeof(uint16_t);
    }
    return true;
}

void BrookesiaDisplay::PresentEmotionEafFrameLocked()
{
    if (emotion_eaf_ready_buf_ < 0 || emotion_img_ == nullptr) {
        return;
    }
    emotion_eaf_display_buf_ = emotion_eaf_ready_buf_;
    emotion_eaf_ready_buf_ = -1;
    emotion_eaf_display_dsc_.data = emotion_eaf_rgb565_buf_[emotion_eaf_display_buf_];
    emotion_eaf_display_dsc_.data_size = static_cast<size_t>(emotion_eaf_display_dsc_.header.w) *
                                         emotion_eaf_display_dsc_.header.h * sizeof(uint16_t);
    SyncEmotionRgb565Cache(emotion_eaf_display_dsc_.data, emotion_eaf_display_dsc_.data_size);
    lv_image_set_src(emotion_img_, &emotion_eaf_display_dsc_);
    lv_obj_invalidate(emotion_img_);
}

void BrookesiaDisplay::OnEmotionEafInvalidateAsync(void* user_data)
{
    auto* self = static_cast<BrookesiaDisplay*>(user_data);
    if (self == nullptr) {
        return;
    }
    self->emotion_eaf_invalidate_scheduled_ = false;
    DisplayLockGuard guard(self);
    self->PresentEmotionEafFrameLocked();
}

void BrookesiaDisplay::RequestEmotionEafInvalidate()
{
    if (emotion_eaf_invalidate_scheduled_) {
        return;
    }
    emotion_eaf_invalidate_scheduled_ = true;
    /* Prefer Schedule over unlocked lv_async_call from non-LVGL threads. */
    Application::GetInstance().Schedule([this]() {
        emotion_eaf_invalidate_scheduled_ = false;
        DisplayLockGuard guard(this);
        PresentEmotionEafFrameLocked();
    });
}

void BrookesiaDisplay::BuildRingCenterClock(lv_obj_t* parent)
{
    constexpr int kSilverBezelWidth = 8;
    constexpr uint32_t kSilverBezelColor = 0xD2D7DE;

    auto* bezel = lv_obj_create(parent);
    lv_obj_remove_style_all(bezel);
    lv_obj_set_size(bezel, kRingClockFaceSize, kRingClockFaceSize);
    lv_obj_set_style_radius(bezel, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(bezel, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(bezel, kSilverBezelWidth, 0);
    lv_obj_set_style_border_color(bezel, lv_color_hex(kSilverBezelColor), 0);
    lv_obj_set_style_border_opa(bezel, LV_OPA_COVER, 0);
    lv_obj_clear_flag(bezel, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_center(bezel);

    ring_clock_face_ = lv_obj_create(parent);
    lv_obj_remove_style_all(ring_clock_face_);
    lv_obj_set_size(ring_clock_face_, kRingClockFaceSize, kRingClockFaceSize);
    lv_obj_set_style_radius(ring_clock_face_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(ring_clock_face_, lv_color_hex(0x07090c), 0);
    lv_obj_set_style_bg_opa(ring_clock_face_, LV_OPA_COVER, 0);
    /* Keep the 4px rim, but cancel its layout inset so ticks share the visual center. */
    lv_obj_set_style_border_width(ring_clock_face_, kRingClockRimWidth, 0);
    lv_obj_set_style_border_color(ring_clock_face_, lv_color_hex(0xA8AEB8), 0);
    lv_obj_set_style_border_opa(ring_clock_face_, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(ring_clock_face_, -kRingClockRimWidth, 0);
    lv_obj_set_style_shadow_width(ring_clock_face_, 0, 0);
    lv_obj_set_style_clip_corner(ring_clock_face_, false, 0);
    /* Dial is decorative only — do not allow LVGL elastic scroll while dragging. */
    lv_obj_clear_flag(ring_clock_face_,
                      static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_center(ring_clock_face_);
    lv_obj_move_foreground(ring_clock_face_);

    for (size_t i = 0; i < ring_clock_ticks_.size(); ++i) {
        const bool major = (i % 5) == 0;
        const float angle = static_cast<float>(i) * 6.0F;
        ring_clock_tick_points_[i][0] = ClockPoint(angle, major ? kRingClockMajorTickInnerRadius : kRingClockMinorTickInnerRadius);
        ring_clock_tick_points_[i][1] = ClockPoint(angle, kRingClockTickOuterRadius);

        ring_clock_ticks_[i] = lv_line_create(ring_clock_face_);
        lv_obj_remove_style_all(ring_clock_ticks_[i]);
        lv_obj_set_size(ring_clock_ticks_[i], kRingClockFaceSize, kRingClockFaceSize);
        lv_obj_set_pos(ring_clock_ticks_[i], 0, 0);
        lv_obj_set_style_pad_all(ring_clock_ticks_[i], 0, 0);
        lv_line_set_points(ring_clock_ticks_[i], ring_clock_tick_points_[i].data(), 2);
        lv_obj_set_style_line_color(ring_clock_ticks_[i], lv_color_hex(major ? 0xf5f5f2 : 0x555a60), 0);
        lv_obj_set_style_line_width(ring_clock_ticks_[i], major ? 3 : 1, 0);
        lv_obj_set_style_line_rounded(ring_clock_ticks_[i], true, 0);
    }

    constexpr std::array<const char*, 4> kDigits = {"12", "3", "6", "9"};
    constexpr std::array<float, 4> kDigitAngles = {0.F, 90.F, 180.F, 270.F};
    for (size_t i = 0; i < ring_clock_digits_.size(); ++i) {
        ring_clock_digits_[i] = lv_label_create(ring_clock_face_);
        lv_label_set_text(ring_clock_digits_[i], kDigits[i]);
        lv_obj_set_style_text_color(ring_clock_digits_[i], lv_color_hex(0xf4f4ef), 0);
        lv_obj_set_style_text_align(ring_clock_digits_[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_pad_all(ring_clock_digits_[i], 0, 0);
        lv_obj_set_style_border_width(ring_clock_digits_[i], 0, 0);
        brookesia_ui::ApplyTextFont(ring_clock_digits_[i]);
    }
    lv_obj_update_layout(ring_clock_face_);
    for (size_t i = 0; i < ring_clock_digits_.size(); ++i) {
        const auto pt = ClockPoint(kDigitAngles[i], kRingClockDigitRadius);
        const lv_coord_t w = lv_obj_get_width(ring_clock_digits_[i]);
        const lv_coord_t h = lv_obj_get_height(ring_clock_digits_[i]);
        lv_obj_set_pos(ring_clock_digits_[i],
                       static_cast<lv_coord_t>(std::lround(static_cast<float>(pt.x) - static_cast<float>(w) / 2.0F)),
                       static_cast<lv_coord_t>(std::lround(static_cast<float>(pt.y) - static_cast<float>(h) / 2.0F)));
    }

    const std::array<lv_color_t, 3> kHandColors = {
        lv_color_hex(0xf4f4ef), lv_color_hex(0xf4f4ef), lv_color_hex(0xff8a00),
    };
    constexpr std::array<int, 3> kHandWidths = {6, 4, 2};
    constexpr std::array<size_t, 3> kHandDrawOrder = {2, 0, 1};
    for (size_t draw_index : kHandDrawOrder) {
        ring_clock_hands_[draw_index] = lv_line_create(ring_clock_face_);
        lv_obj_remove_style_all(ring_clock_hands_[draw_index]);
        lv_obj_set_size(ring_clock_hands_[draw_index], kRingClockFaceSize, kRingClockFaceSize);
        lv_obj_set_pos(ring_clock_hands_[draw_index], 0, 0);
        lv_obj_set_style_pad_all(ring_clock_hands_[draw_index], 0, 0);
        lv_obj_set_style_line_color(ring_clock_hands_[draw_index], kHandColors[draw_index], 0);
        lv_obj_set_style_line_width(ring_clock_hands_[draw_index], kHandWidths[draw_index], 0);
        lv_obj_set_style_line_rounded(ring_clock_hands_[draw_index], true, 0);
    }

    auto* center_shadow = lv_obj_create(ring_clock_face_);
    lv_obj_remove_style_all(center_shadow);
    lv_obj_set_size(center_shadow, kRingClockFaceSize * 19 / 170, kRingClockFaceSize * 19 / 170);
    lv_obj_set_style_radius(center_shadow, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(center_shadow, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(center_shadow, LV_OPA_70, 0);
    lv_obj_clear_flag(center_shadow,
                      static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_center(center_shadow);

    auto* center_dot = lv_obj_create(ring_clock_face_);
    lv_obj_remove_style_all(center_dot);
    lv_obj_set_size(center_dot, kRingClockFaceSize * 12 / 170, kRingClockFaceSize * 12 / 170);
    lv_obj_set_style_radius(center_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(center_dot, lv_color_hex(0xff8a00), 0);
    lv_obj_set_style_bg_opa(center_dot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(center_dot, 3, 0);
    lv_obj_set_style_border_color(center_dot, lv_color_hex(0x231200), 0);
    lv_obj_clear_flag(center_dot,
                      static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_center(center_dot);
}

void BrookesiaDisplay::UpdateRingCenterClock(const struct tm& timeinfo)
{
    if (ring_clock_face_ == nullptr) {
        return;
    }

    auto set_hand = [this](size_t index, float angle, int forward_length, int backward_length) {
        if (index >= ring_clock_hands_.size() || ring_clock_hands_[index] == nullptr) {
            return;
        }
        ring_clock_hand_points_[index][0] = ClockPoint(angle, -backward_length);
        ring_clock_hand_points_[index][1] = ClockPoint(angle, forward_length);
        lv_line_set_points(ring_clock_hands_[index], ring_clock_hand_points_[index].data(), 2);
    };

    const float second_angle = static_cast<float>(timeinfo.tm_sec) * 6.0F;
    const float minute_angle = (static_cast<float>(timeinfo.tm_min) + static_cast<float>(timeinfo.tm_sec) / 60.0F) * 6.0F;
    const float hour_angle =
        (static_cast<float>(timeinfo.tm_hour % 12) + static_cast<float>(timeinfo.tm_min) / 60.0F) * 30.0F;

    set_hand(0, hour_angle, kRingClockHourHandLength, 4);
    set_hand(1, minute_angle, kRingClockMinuteHandLength, 4);
    set_hand(2, second_angle, kRingClockSecondHandLength, 8);
    lv_obj_invalidate(ring_clock_face_);
}

void BrookesiaDisplay::BuildRingMenuUi()
{
    ring_screen_ = lv_obj_create(root_screen_);
    lv_obj_remove_style_all(ring_screen_);
    lv_obj_set_size(ring_screen_, width_, height_);
    /* Opaque black base so return-from-subpage does not flash through transparent holes. */
    lv_obj_set_style_bg_color(ring_screen_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(ring_screen_, LV_OPA_COVER, 0);
    lv_obj_add_flag(ring_screen_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(ring_screen_, LV_OBJ_FLAG_CLICKABLE);

    /*
     * Parent must NOT use radius/clip_corner: LVGL would redraw children into ARGB8888
     * layers (often PSRAM) and ring icons become snow. Donut bg is a sibling, icons sit
     * on a plain container.
     */
    ring_panel_ = lv_obj_create(ring_screen_);
    lv_obj_remove_style_all(ring_panel_);
    lv_obj_set_size(ring_panel_, kRingOuterDiameter, kRingOuterDiameter);
    lv_obj_set_style_bg_opa(ring_panel_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ring_panel_, 0, 0);
    lv_obj_set_style_clip_corner(ring_panel_, false, 0);
    lv_obj_clear_flag(ring_panel_,
                      static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_align(ring_panel_, LV_ALIGN_CENTER, 0, 360);

    ring_menu_img_ = lv_image_create(ring_panel_);
    lv_obj_remove_style_all(ring_menu_img_);
    lv_obj_set_size(ring_menu_img_, kRingOuterDiameter, kRingOuterDiameter);
    lv_obj_center(ring_menu_img_);
    lv_obj_clear_flag(ring_menu_img_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_move_background(ring_menu_img_);
    BuildRingMenuImage();
    if (!ring_menu_image_data_.empty()) {
        lv_image_set_src(ring_menu_img_, &ring_menu_image_dsc_);
    }

    lv_obj_t* inner = lv_obj_create(ring_panel_);
    lv_obj_remove_style_all(inner);
    lv_obj_set_size(inner, kRingInnerDiameter, kRingInnerDiameter);
    lv_obj_set_style_radius(inner, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_clip_corner(inner, false, 0);
    lv_obj_set_style_bg_color(inner, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(inner, LV_OPA_COVER, 0);
    lv_obj_clear_flag(inner,
                      static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_center(inner);

    BuildRingCenterClock(inner);

    for (size_t i = 0; i < kRingIconCount; ++i) {
        if (i >= static_cast<size_t>(kRingSegmentCount)) {
            ring_icon_objs_[i] = nullptr;
            continue;
        }
        ring_icon_objs_[i] = lv_image_create(ring_panel_);
        lv_obj_remove_style_all(ring_icon_objs_[i]);
        lv_obj_set_size(ring_icon_objs_[i], kRingIconDrawSize, kRingIconDrawSize);
        lv_obj_set_style_bg_opa(ring_icon_objs_[i], LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(ring_icon_objs_[i], 0, 0);
        lv_obj_set_style_outline_width(ring_icon_objs_[i], 0, 0);
        lv_obj_set_style_pad_all(ring_icon_objs_[i], 0, 0);
        lv_obj_set_style_opa(ring_icon_objs_[i], LV_OPA_COVER, 0);
        lv_image_set_inner_align(ring_icon_objs_[i], LV_IMAGE_ALIGN_CONTAIN);
        lv_image_set_antialias(ring_icon_objs_[i], true);
    }
    PlaceRingIcons();

    subpage_screen_ = lv_obj_create(root_screen_);
    lv_obj_remove_style_all(subpage_screen_);
    lv_obj_set_size(subpage_screen_, width_, height_);
    lv_obj_add_flag(subpage_screen_, LV_OBJ_FLAG_HIDDEN);
    brookesia_ui::ApplyTextFont(subpage_screen_);

    EnsureToastOverlay();
}

void BrookesiaDisplay::BuildRingMenuImage()
{
    constexpr int kPixelCount = kRingOuterDiameter * kRingOuterDiameter;
    constexpr int kRgbBytes = kPixelCount * 2;
    constexpr int kAlphaBytes = kPixelCount;
    const size_t total = static_cast<size_t>(kRgbBytes + kAlphaBytes);

    if (ring_menu_image_data_.size() != total) {
        ring_menu_image_data_.clear();
        ring_menu_image_data_.shrink_to_fit();
        ring_menu_image_data_.resize(total);
        if (ring_menu_image_data_.size() != total) {
            ESP_LOGE(TAG, "Ring menu image alloc failed (%u bytes)", static_cast<unsigned>(total));
            ring_menu_image_data_.clear();
            std::memset(&ring_menu_image_dsc_, 0, sizeof(ring_menu_image_dsc_));
            return;
        }
    } else {
        std::memset(ring_menu_image_data_.data(), 0, total);
    }

    uint8_t* rgb = ring_menu_image_data_.data();
    uint8_t* alpha = ring_menu_image_data_.data() + kRgbBytes;

    const float outer_r = kRingOuterDiameter * 0.5f;
    const float inner_r = kRingInnerDiameter * 0.5f;
    const float cx = outer_r - 0.5f;
    const float cy = outer_r - 0.5f;
    constexpr float kOuterEdgeAaWidth = 1.6f;
    constexpr float kInnerEdgeAaWidth = 2.0f;

    const uint16_t base_c565 = Rgb888To565(kRingBaseColor);
    /* Strong ice-blue tint over the dark base so the pressed sector is obvious. */
    const uint16_t pressed_c565 = BlendRgb565(Rgb888To565(kRingPressedColor), base_c565, 0.82f);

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
                uint16_t ring_c565 = base_c565;
                if (ring_pressed_segment_ >= 0) {
                    const int seg = MapAtan2ToRingSegment(dy, dx);
                    if (seg == ring_pressed_segment_) {
                        ring_c565 = pressed_c565;
                    }
                }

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

            /* Native-endian RGB565 for LVGL software images. Do NOT byte-swap here —
             * that is only needed for on-disk gfx assets; swapping self-made colors
             * turns dark navy into dusty rose / salmon. */
            rgb[idx * 2] = static_cast<uint8_t>(c565 & 0xFF);
            rgb[idx * 2 + 1] = static_cast<uint8_t>((c565 >> 8) & 0xFF);
            alpha[idx] = static_cast<uint8_t>(edge_alpha * 255.0f);
        }
    }

    std::memset(&ring_menu_image_dsc_, 0, sizeof(ring_menu_image_dsc_));
    ring_menu_image_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
    ring_menu_image_dsc_.header.cf = LV_COLOR_FORMAT_RGB565A8;
    ring_menu_image_dsc_.header.flags = 0;
    ring_menu_image_dsc_.header.w = kRingOuterDiameter;
    ring_menu_image_dsc_.header.h = kRingOuterDiameter;
    ring_menu_image_dsc_.header.stride = static_cast<uint32_t>(kRingOuterDiameter) * 2;
    ring_menu_image_dsc_.data_size = static_cast<uint32_t>(ring_menu_image_data_.size());
    ring_menu_image_dsc_.data = ring_menu_image_data_.data();
}

void BrookesiaDisplay::RefreshRingMenuImage()
{
    BuildRingMenuImage();
    if (ring_menu_img_ == nullptr || ring_menu_image_data_.empty()) {
        return;
    }
    lv_image_set_src(ring_menu_img_, &ring_menu_image_dsc_);
    lv_obj_invalidate(ring_menu_img_);
}

void BrookesiaDisplay::ReleaseRingMenuImage()
{
    if (ring_menu_img_ != nullptr) {
        lv_image_set_src(ring_menu_img_, nullptr);
    }
    std::memset(&ring_menu_image_dsc_, 0, sizeof(ring_menu_image_dsc_));
    ring_menu_image_data_.clear();
    ring_menu_image_data_.shrink_to_fit();
}

void BrookesiaDisplay::EnsureToastOverlay()
{
    if (toast_label_ != nullptr) {
        return;
    }
    /* Prefer layer_top so toasts stay above the fullscreen ring menu sibling. */
    lv_obj_t* parent = nullptr;
    if (lvgl_.display != nullptr) {
        parent = lv_display_get_layer_top(lvgl_.display);
    }
    if (parent == nullptr) {
        parent = root_screen_;
    }
    if (parent == nullptr) {
        return;
    }

    toast_label_ = lv_label_create(parent);
    lv_obj_set_width(toast_label_, width_ - 56);
    lv_label_set_long_mode(toast_label_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(toast_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(toast_label_, lv_color_white(), 0);
    brookesia_ui::ApplyTextFont(toast_label_);
    lv_obj_set_style_bg_color(toast_label_, lv_color_hex(0x1A2233), 0);
    lv_obj_set_style_bg_opa(toast_label_, LV_OPA_90, 0);
    lv_obj_set_style_pad_hor(toast_label_, 12, 0);
    lv_obj_set_style_pad_ver(toast_label_, 10, 0);
    lv_obj_set_style_radius(toast_label_, 14, 0);
    lv_obj_align(toast_label_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(toast_label_, LV_OBJ_FLAG_HIDDEN);
}

void BrookesiaDisplay::BuildOtaProgressUi()
{
    if (root_screen_ == nullptr || ota_progress_overlay_ != nullptr) {
        return;
    }

    ota_progress_overlay_ = lv_obj_create(root_screen_);
    lv_obj_remove_style_all(ota_progress_overlay_);
    lv_obj_set_size(ota_progress_overlay_, width_, height_);
    lv_obj_set_style_bg_color(ota_progress_overlay_, lv_color_hex(0x071225), 0);
    lv_obj_set_style_bg_opa(ota_progress_overlay_, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(ota_progress_overlay_, 0, 0);
    lv_obj_center(ota_progress_overlay_);
    lv_obj_add_flag(ota_progress_overlay_, LV_OBJ_FLAG_HIDDEN);

    ota_progress_title_ = lv_label_create(ota_progress_overlay_);
    lv_obj_set_width(ota_progress_title_, width_ - 48);
    lv_label_set_long_mode(ota_progress_title_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(ota_progress_title_, lv_color_white(), 0);
    lv_obj_set_style_text_align(ota_progress_title_, LV_TEXT_ALIGN_CENTER, 0);
    brookesia_ui::ApplyTextFont(ota_progress_title_);
    lv_label_set_text(ota_progress_title_, Lang::Strings::OTA_UPGRADE);
    lv_obj_align(ota_progress_title_, LV_ALIGN_TOP_MID, 0, 54);

    ota_progress_percent_ = lv_label_create(ota_progress_overlay_);
    lv_obj_set_width(ota_progress_percent_, width_ - 48);
    lv_obj_set_style_text_font(ota_progress_percent_, &font_vocat_big_30, 0);
    lv_obj_set_style_text_color(ota_progress_percent_, lv_color_white(), 0);
    lv_obj_set_style_text_align(ota_progress_percent_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(ota_progress_percent_, "0%");
    lv_obj_align(ota_progress_percent_, LV_ALIGN_CENTER, 0, -34);

    ota_progress_bar_ = lv_bar_create(ota_progress_overlay_);
    lv_obj_set_size(ota_progress_bar_, width_ - 88, 12);
    lv_bar_set_range(ota_progress_bar_, 0, 100);
    lv_bar_set_value(ota_progress_bar_, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(ota_progress_bar_, lv_color_hex(0x273246), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(ota_progress_bar_, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(ota_progress_bar_, 6, LV_PART_MAIN);
    lv_obj_set_style_bg_color(ota_progress_bar_, lv_color_hex(0x3DDB8A), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(ota_progress_bar_, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(ota_progress_bar_, 6, LV_PART_INDICATOR);
    lv_obj_align(ota_progress_bar_, LV_ALIGN_CENTER, 0, 24);

    ota_progress_detail_ = lv_label_create(ota_progress_overlay_);
    lv_obj_set_width(ota_progress_detail_, width_ - 56);
    lv_label_set_long_mode(ota_progress_detail_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(ota_progress_detail_, lv_color_hex(0xB8C7D9), 0);
    lv_obj_set_style_text_align(ota_progress_detail_, LV_TEXT_ALIGN_CENTER, 0);
    brookesia_ui::ApplyTextFont(ota_progress_detail_);
    lv_label_set_text(ota_progress_detail_, "");
    lv_obj_align(ota_progress_detail_, LV_ALIGN_CENTER, 0, 72);
}

void BrookesiaDisplay::SetOtaProgressUiVisible(bool visible)
{
    if (ota_progress_overlay_ == nullptr) {
        return;
    }
    if (visible) {
        lv_obj_clear_flag(ota_progress_overlay_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(ota_progress_overlay_);
    } else {
        lv_obj_add_flag(ota_progress_overlay_, LV_OBJ_FLAG_HIDDEN);
    }
}

void BrookesiaDisplay::PrepareExclusiveOtaProgressUnderLock()
{
    fullscreen_action_hint_active_ = false;
    wifi_config_hint_active_ = false;
    wifi_qr_page_visible_ = false;
    home_chat_visible_ = false;
    ring_menu_visible_ = false;
    pending_notification_.clear();
    status_toast_active_ = false;

    if (notification_timer_ != nullptr) {
        esp_timer_stop(notification_timer_);
    }
    if (ring_anim_timer_ != nullptr) {
        esp_timer_stop(ring_anim_timer_);
    }
    StopEmotionEaf();
    StopBootGifPlaybackLocked();

    if (toast_label_ != nullptr) {
        lv_label_set_text(toast_label_, "");
        lv_obj_add_flag(toast_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (fullscreen_action_overlay_ != nullptr) {
        lv_obj_add_flag(fullscreen_action_overlay_, LV_OBJ_FLAG_HIDDEN);
    }
    if (power_overlay_label_ != nullptr) {
        lv_label_set_text(power_overlay_label_, "");
        lv_obj_add_flag(power_overlay_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (chat_label_ != nullptr) {
        lv_label_set_text(chat_label_, "");
        lv_obj_add_flag(chat_label_, LV_OBJ_FLAG_HIDDEN);
    }

    SetStatusIconsVisible(false);
    SetWifiQrUiVisible(false);
    HideAllSubPages();
    if (home_screen_ != nullptr) {
        lv_obj_add_flag(home_screen_, LV_OBJ_FLAG_HIDDEN);
    }
    if (ring_screen_ != nullptr) {
        lv_obj_add_flag(ring_screen_, LV_OBJ_FLAG_HIDDEN);
    }
    if (subpage_screen_ != nullptr) {
        lv_obj_add_flag(subpage_screen_, LV_OBJ_FLAG_HIDDEN);
    }
}

void BrookesiaDisplay::ReleaseRingIconPixelCaches()
{
    for (size_t i = 0; i < kRingIconCount; ++i) {
        if (ring_icon_objs_[i] != nullptr) {
            lv_image_set_src(ring_icon_objs_[i], nullptr);
        }
        std::memset(&ring_icon_dscs_[i], 0, sizeof(ring_icon_dscs_[i]));
        ring_icon_bufs_[i].clear();
        ring_icon_bufs_[i].shrink_to_fit();
    }
    ring_icons_loaded_ = false;
}

float BrookesiaDisplay::RingIconCenterAngleRad(size_t index)
{
    const float seg = 2.0F * static_cast<float>(M_PI) / static_cast<float>(kRingSegmentCount);
    const float nudge = kRingCcWNudgeDeg * static_cast<float>(M_PI) / 180.0F;
    return -0.5F * static_cast<float>(M_PI) +
           (static_cast<float>(index) - static_cast<float>(kRingPetIconIndex)) * seg - nudge;
}

int BrookesiaDisplay::MapAtan2ToRingSegment(float dy, float dx)
{
    constexpr float kTwoPi = 2.0F * static_cast<float>(M_PI);
    const float seg = kTwoPi / static_cast<float>(kRingSegmentCount);
    const float seg0_start = RingIconCenterAngleRad(0) - 0.5F * seg;
    float angle = std::atan2(dy, dx) - seg0_start;
    while (angle < 0.0F) {
        angle += kTwoPi;
    }
    while (angle >= kTwoPi) {
        angle -= kTwoPi;
    }
    int segment = static_cast<int>(angle / seg);
    if (segment < 0) {
        segment = 0;
    }
    if (segment >= kRingSegmentCount) {
        segment = kRingSegmentCount - 1;
    }
    return segment;
}

void BrookesiaDisplay::PlaceRingIcons()
{
    constexpr int kRadius = (kRingOuterDiameter + kRingInnerDiameter) / 4;
    for (size_t i = 0; i < kRingIconCount; ++i) {
        if (ring_icon_objs_[i] == nullptr) {
            continue;
        }
        const float angle = RingIconCenterAngleRad(i);
        const lv_coord_t x =
            static_cast<lv_coord_t>(std::lround(std::cos(angle) * static_cast<float>(kRadius)));
        const lv_coord_t y =
            static_cast<lv_coord_t>(std::lround(std::sin(angle) * static_cast<float>(kRadius)));
        lv_obj_align(ring_icon_objs_[i], LV_ALIGN_CENTER, x, y);
    }
}

void BrookesiaDisplay::LoadRingIcons()
{
    if (assets_ == nullptr) {
        return;
    }

    int loaded = 0;
    int expected = 0;
    for (size_t i = 0; i < kRingIconCount; ++i) {
        if (ring_icon_objs_[i] == nullptr) {
            continue;
        }
        ++expected;
        if (LoadGfxIconFromMmap(assets_, kRingIconNames[i], &ring_icon_dscs_[i], &ring_icon_bufs_[i])) {
            lv_image_set_src(ring_icon_objs_[i], &ring_icon_dscs_[i]);
            lv_obj_set_size(ring_icon_objs_[i], kRingIconDrawSize, kRingIconDrawSize);
            lv_image_set_inner_align(ring_icon_objs_[i], LV_IMAGE_ALIGN_CONTAIN);
            ++loaded;
        }
    }
    PlaceRingIcons();
    ring_icons_loaded_ = (loaded > 0 && loaded == expected);
    ESP_LOGI(TAG, "Loaded %d/%d ring icons from mmap assets", loaded, expected);
}

void BrookesiaDisplay::EnsureRingIconsLoaded()
{
    if (ring_icons_loaded_ || assets_ == nullptr) {
        return;
    }
    LoadRingIcons();
}

void BrookesiaDisplay::EnsureSubPagesReady()
{
    if (subpage_screen_ == nullptr) {
        return;
    }
    EnsureToastOverlay();
    if (subpages_initialized_) {
        return;
    }
    pages_.Init(subpage_screen_, width_, height_);
    subpages_initialized_ = true;
    ESP_LOGI(TAG, "Subpages initialized");
}

void BrookesiaDisplay::BuildScreens()
{
    DisplayLockGuard guard(this);
    root_screen_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_screen_);
    lv_obj_set_size(root_screen_, width_, height_);
    lv_obj_set_style_bg_color(root_screen_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(root_screen_, LV_OPA_COVER, 0);
    brookesia_ui::ApplyTextFont(root_screen_);

    BuildHomeScreen();
    BuildRingMenuUi();
    lv_screen_load(root_screen_);
}

void BrookesiaDisplay::SetupUI()
{
    if (setup_ui_called_ && root_screen_ != nullptr) {
        ESP_LOGI(TAG, "SetupUI skipped: already initialized");
        return;
    }
    setup_ui_called_ = true;
    if (lvgl_.display == nullptr) {
        ESP_LOGE(TAG, "SetupUI skipped: LVGL not initialized");
        return;
    }
    MountEafAssets();
    BuildScreens();
    InstallPointerGestures();
    {
        DisplayLockGuard guard(this);
        LoadRingIcons();
    }
    {
        DisplayLockGuard guard(this);
        if (IsStartupPhase()) {
            if (status_label_ != nullptr) {
                lv_label_set_text(status_label_, "");
                lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
            }
            if (chat_label_ != nullptr) {
                lv_label_set_text(chat_label_, "");
                lv_obj_add_flag(chat_label_, LV_OBJ_FLAG_HIDDEN);
            }
            if (clock_label_ != nullptr) {
                lv_obj_add_flag(clock_label_, LV_OBJ_FLAG_HIDDEN);
            }
            if (emotion_img_ != nullptr) {
                lv_obj_add_flag(emotion_img_, LV_OBJ_FLAG_HIDDEN);
            }
            if (emotion_box_ != nullptr) {
                lv_obj_add_flag(emotion_box_, LV_OBJ_FLAG_HIDDEN);
            }
            SetStatusIconsVisible(false);
        } else {
            ShowEmotionFallbackIcon("neutral");
        }
    }
    RefreshStatusLabels();
    if (root_screen_ != nullptr) {
        lv_obj_invalidate(root_screen_);
    }

    /* During startup the first visible frame should be the boot animation, not default status chrome. */
    auto* backlight = Board::GetInstance().GetBacklight();
    if (!IsStartupPhase() && backlight != nullptr && backlight->brightness() == 0) {
        backlight->RestoreBrightness();
    }

    Application::GetInstance().Schedule([this]() {
        DisplayLockGuard guard(this);
        if (boot_animation_running_) {
            return;
        }
        if (ShouldAnimateEmotionEaf()) {
            ApplyEmotionIcon(current_emotion_file_.c_str());
        }
        SyncIdleEmotionRotation();
    });
}

void BrookesiaDisplay::ApplyEmotionIcon(const char* emotion)
{
    if (emotion_img_ == nullptr) {
        return;
    }
    if (boot_animation_running_) {
        return;
    }
    if (IsStartupPhase() || wifi_config_hint_active_) {
        // 启动和热点配网提示期间隐藏表情，避免覆盖中央文字；记录目标表情以便进入 Idle 后再显示。
        current_emotion_file_ = (emotion != nullptr && emotion[0] != '\0') ? emotion : "neutral";
        StopEmotionEaf();
        emotion_eaf_mirror_ = true;
        lv_obj_add_flag(emotion_img_, LV_OBJ_FLAG_HIDDEN);
        if (emotion_box_ != nullptr) {
            lv_obj_add_flag(emotion_box_, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }

    current_emotion_file_ = (emotion != nullptr && emotion[0] != '\0') ? emotion : "neutral";
    if (!ShouldAnimateEmotionEaf()) {
        StopEmotionEaf();
        if (home_chat_visible_) {
            ShowEmotionFallbackIcon(current_emotion_file_.c_str());
        }
        return;
    }

    StopEmotionEaf();
    emotion_eaf_mirror_ = true;

    const char* eaf_name = MapEmotionToEafFile(emotion);
    const void* mem = nullptr;
    size_t size = 0;
    if (assets_ != nullptr && LookupRawAsset(assets_, eaf_name, &mem, &size) && mem != nullptr && size > 0 &&
        emotion_eaf_player_.Open(static_cast<const uint8_t*>(mem), size)) {
        int frame_w = 0;
        int frame_h = 0;
        if (emotion_eaf_player_.GetFrameSize(frame_w, frame_h)) {
            const VocatEafPlayback playback = VocatEafPlaybackForFile(eaf_name);
            emotion_eaf_player_.ConfigurePlayback(playback.loop, playback.fps);

            const int gap = std::max(0, width_ - ((frame_w + kEmotionEyeLeftX) * 2));
            const int pair_w = frame_w * 2 + gap;
            ConfigureEmotionImageLayout(pair_w, frame_h);

            const uint32_t token = emotion_eaf_token_;
            emotion_eaf_player_.SetFrameCallback([this, token]() {
                if (token != emotion_eaf_token_) {
                    return;
                }
                emotion_eaf_player_.AdvanceFrame();
                if (!UpdateEmotionEafFramebuffer(token)) {
                    return;
                }
                /* Present in the LVGL timer context. Async queue backlog overwrote the
                 * ready double-buffer and dropped frames (felt as hitch / 断开). */
                PresentEmotionEafFrameLocked();
            });
            if (UpdateEmotionEafFramebuffer(token)) {
                PresentEmotionEafFrameLocked();
            }
            lv_obj_clear_flag(emotion_img_, LV_OBJ_FLAG_HIDDEN);
            if (emotion_box_ != nullptr) {
                lv_obj_clear_flag(emotion_box_, LV_OBJ_FLAG_HIDDEN);
            }
            RaiseHomeChrome();
            emotion_eaf_player_.Start();
            // ESP_LOGI(TAG, "Emotion EAF: %s -> %s (eye %dx%d, mirrored pair %dx%d)",
            //          emotion != nullptr ? emotion : "neutral", eaf_name, frame_w, frame_h, pair_w, frame_h);
            return;
        }
        ESP_LOGW(TAG, "Invalid EAF frame dimensions: %s", eaf_name);
        StopEmotionEaf();
    } else if (eaf_name != nullptr) {
        ESP_LOGW(TAG, "Emotion EAF not found or failed to open: %s", eaf_name);
    }

    ShowEmotionFallbackIcon(emotion);
    ESP_LOGW(TAG, "Emotion icon unavailable: %s", emotion != nullptr ? emotion : "neutral");
}

void BrookesiaDisplay::SetEmotion(const char* emotion)
{
    if (boot_animation_running_) {
        return;
    }
    current_emotion_file_ = (emotion != nullptr && emotion[0] != '\0') ? emotion : "neutral";
    if (!ShouldAnimateEmotionEaf()) {
        SyncIdleEmotionRotation();
        return;
    }
    DisplayLockGuard guard(this);
    ApplyEmotionIcon(emotion);
    if (!idle_emotion_advancing_) {
        SyncIdleEmotionIndexFromCurrent();
        SyncIdleEmotionRotation();
        RestartIdleEmotionTimer();
    }
}

void BrookesiaDisplay::PresentToast(const char* text)
{
    if (text == nullptr || text[0] == '\0') {
        return;
    }
    if (fullscreen_action_hint_active_ || wifi_qr_page_visible_ || wifi_config_hint_active_) {
        return;
    }
    if (lvgl_suspended_ || lvgl_.display == nullptr || root_screen_ == nullptr) {
        ESP_LOGW(TAG, "PresentToast skipped (LVGL suspended): %s", text);
        return;
    }
    EnsureToastOverlay();
    if (toast_label_ == nullptr) {
        return;
    }
    if (lvgl_.display != nullptr) {
        if (lv_obj_t* top = lv_display_get_layer_top(lvgl_.display); top != nullptr &&
            lv_obj_get_parent(toast_label_) != top) {
            lv_obj_set_parent(toast_label_, top);
            lv_obj_align(toast_label_, LV_ALIGN_CENTER, 0, 0);
        }
    }
    lv_label_set_text(toast_label_, text);
    lv_obj_clear_flag(toast_label_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(toast_label_);
    lv_obj_invalidate(toast_label_);
}

void BrookesiaDisplay::DismissStatusMirroredToast()
{
    if (!status_toast_active_) {
        return;
    }
    status_toast_active_ = false;
    if (toast_label_ != nullptr) {
        lv_label_set_text(toast_label_, "");
        lv_obj_add_flag(toast_label_, LV_OBJ_FLAG_HIDDEN);
    }
}

void BrookesiaDisplay::SetStatus(const char* status)
{
    if (fullscreen_action_hint_active_) {
        return;
    }
    /* Binding / provisioning QR owns the screen — do not overlay activation or
     * "checking new version" center toasts on top of it. */
    if (wifi_qr_page_visible_) {
        return;
    }
    DisplayLockGuard guard(this);
    if (wifi_config_hint_active_) {
        // SetWifiConfigHint owns both the persistent title and center text.
        return;
    }
    const bool startup = IsStartupPhase();
    if (status_label_ != nullptr && status != nullptr) {
        lv_label_set_text(status_label_, status);
        if (startup && !wifi_config_hint_active_) {
            // 启动阶段不显示顶部状态栏，状态只在屏幕居中显示。
            lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
        } else if ((home_chat_visible_ || wifi_config_hint_active_) && !boot_animation_running_) {
            lv_obj_clear_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(status_label_);
        }
        if (clock_label_ != nullptr) {
            lv_obj_add_flag(clock_label_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (startup && status != nullptr && status[0] != '\0') {
        // 记住启动阶段文案，开机动画结束后在中间连贯续显。
        last_startup_status_ = status;
    }
    if (boot_animation_running_) {
        return;
    }
    if (!startup && home_chat_visible_ && ShouldShowStatusBarOnly(status)) {
        DismissStatusMirroredToast();
        return;
    }
    if (ShouldMirrorStatusToToast(status)) {
        /* Status toast owns the center label during startup; cancel any pending
         * timed notification so it cannot wipe this text and leave a black screen. */
        if (notification_timer_ != nullptr) {
            esp_timer_stop(notification_timer_);
        }
        pending_notification_.clear();
        PresentToast(status);
        status_toast_active_ = true;
    } else if (!startup) {
        DismissStatusMirroredToast();
    }
}

void BrookesiaDisplay::SetChatMessage(const char* role, const char* content)
{
    DisplayLockGuard guard(this);
    if (!guard.locked() || wifi_config_hint_active_) {
        return;
    }

    /* 空内容 = 清字幕（待命/结束会话时会走这里）。 */
    if (content == nullptr || content[0] == '\0') {
        if (chat_label_ != nullptr) {
            lv_label_set_text(chat_label_, "");
            lv_obj_add_flag(chat_label_, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }

    const bool is_activation_message = role != nullptr && std::strcmp(role, "system") == 0 &&
        Application::GetInstance().GetDeviceState() == kDeviceStateActivating &&
        std::strncmp(content, Lang::Strings::ACTIVATION, std::strlen(Lang::Strings::ACTIVATION)) == 0;
    if (is_activation_message) {
        if (wifi_qr_page_visible_ || fullscreen_action_hint_active_) {
            return;
        }
        // Keep the complete activation instructions and digits in the center.
        // Boot completion and notification expiry must restore this full text.
        last_startup_status_ = content;
        if (notification_timer_ != nullptr) {
            esp_timer_stop(notification_timer_);
        }
        pending_notification_.clear();
        if (!boot_animation_running_) {
            PresentToast(content);
            status_toast_active_ = true;
        }
        return;
    }

    if (pages_.IsOpenClawVisible() && role != nullptr && std::strcmp(role, "assistant") == 0) {
        pages_.SetOpenClawAssistantHint(content);
        return;
    }
    if (chat_label_ == nullptr) {
        return;
    }

    /* 用户 / 设备字幕共用同一行：新文案直接覆盖上一条。 */
    const bool is_user = (role != nullptr && std::strcmp(role, "user") == 0);
    const bool is_assistant = (role != nullptr && std::strcmp(role, "assistant") == 0);
    if (!is_user && !is_assistant) {
        return;
    }

    // Some exclusive pages reset the provisioning flag directly. Restore the
    // regular subtitle layout before accepting the next chat message as well.
    lv_obj_set_width(chat_label_, width_ - 48);
    lv_label_set_long_mode(chat_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_align(chat_label_, LV_ALIGN_BOTTOM_MID, 0, -36);
    lv_label_set_text(chat_label_, content);
    lv_obj_clear_flag(chat_label_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(chat_label_);
}

void BrookesiaDisplay::ClearChatMessages()
{
    DisplayLockGuard guard(this);
    if (!guard.locked() || wifi_config_hint_active_) {
        return;
    }
    if (chat_label_ != nullptr) {
        lv_label_set_text(chat_label_, "");
        lv_obj_add_flag(chat_label_, LV_OBJ_FLAG_HIDDEN);
    }
}

void BrookesiaDisplay::ShowNotification(const char* notification, int duration_ms)
{
    if (notification == nullptr || notification[0] == '\0') {
        return;
    }
    if (fullscreen_action_hint_active_ || wifi_qr_page_visible_ || wifi_config_hint_active_) {
        return;
    }
    if (lvgl_suspended_ || lvgl_.display == nullptr) {
        ESP_LOGW(TAG, "ShowNotification skipped (LVGL suspended): %s", notification);
        return;
    }
    pending_notification_ = notification;
    DisplayLockGuard guard(this);
    if (!guard.locked()) {
        return;
    }
    status_toast_active_ = false;
    PresentToast(notification);
    if (notification_timer_) {
        esp_timer_stop(notification_timer_);
        if (duration_ms > 0) {
            esp_timer_start_once(notification_timer_, duration_ms * 1000LL);
        }
    }
}

void BrookesiaDisplay::ShowOtaProgress(int progress, size_t speed, const char* message)
{
    ESP_LOGI(TAG, "ShowOtaProgress: %d%% %uKB/s %s", progress, static_cast<unsigned>(speed / 1024),
             message ? message : "");
    if (lvgl_suspended_ || lvgl_.display == nullptr || root_screen_ == nullptr) {
        ESP_LOGW(TAG, "ShowOtaProgress skipped: LVGL/root not ready");
        return;
    }

    progress = std::max(0, std::min(100, progress));

    DisplayLockGuard guard(this);
    if (!guard.locked()) {
        return;
    }
    BuildOtaProgressUi();
    if (ota_progress_overlay_ == nullptr) {
        return;
    }

    PrepareExclusiveOtaProgressUnderLock();

    char percent_text[16];
    std::snprintf(percent_text, sizeof(percent_text), "%d%%", progress);
    if (ota_progress_percent_ != nullptr) {
        lv_label_set_text(ota_progress_percent_, percent_text);
    }
    if (ota_progress_bar_ != nullptr) {
        lv_bar_set_value(ota_progress_bar_, progress, LV_ANIM_OFF);
    }

    char speed_text[48];
    std::snprintf(speed_text, sizeof(speed_text), Lang::Strings::OTA_DOWNLOAD_SPEED_FMT,
                  static_cast<unsigned>(speed / 1024));
    char detail_text[128];
    const char* stage = (message != nullptr && message[0] != '\0') ? message : Lang::Strings::OTA_DOWNLOADING;
    std::snprintf(detail_text, sizeof(detail_text), "%s\n%s", stage, speed_text);
    if (ota_progress_detail_ != nullptr) {
        lv_label_set_text(ota_progress_detail_, detail_text);
    }

    SetOtaProgressUiVisible(true);
    lv_obj_invalidate(ota_progress_overlay_);
}

void BrookesiaDisplay::HideOtaProgress()
{
    ESP_LOGI(TAG, "HideOtaProgress");
    if (lvgl_suspended_ || lvgl_.display == nullptr || root_screen_ == nullptr) {
        return;
    }

    DisplayLockGuard guard(this);
    if (!guard.locked()) {
        return;
    }
    SetOtaProgressUiVisible(false);
    home_chat_visible_ = true;
    if (home_screen_ != nullptr) {
        lv_obj_clear_flag(home_screen_, LV_OBJ_FLAG_HIDDEN);
    }
    if (ring_screen_ != nullptr) {
        lv_obj_add_flag(ring_screen_, LV_OBJ_FLAG_HIDDEN);
    }
    if (subpage_screen_ != nullptr) {
        lv_obj_add_flag(subpage_screen_, LV_OBJ_FLAG_HIDDEN);
    }
    SetStatusIconsVisible(!IsStartupPhase());
    RefreshNetworkStatusIcon(true);
    RefreshBatteryStatusIcon();
    ApplyEmotionIcon(current_emotion_file_.c_str());
    RaiseHomeChrome();
    lv_obj_invalidate(root_screen_);
}

void BrookesiaDisplay::PaintSuccessUiWithLvgl(const char* message)
{
    status_toast_active_ = false;
    if (wifi_qr_screen_ != nullptr) {
        lv_obj_add_flag(wifi_qr_screen_, LV_OBJ_FLAG_HIDDEN);
    }
    wifi_qr_page_visible_ = false;

    lv_screen_load(root_screen_);
    lv_obj_set_style_bg_color(root_screen_, lv_color_hex(0x071225), 0);
    lv_obj_set_style_bg_opa(root_screen_, LV_OPA_COVER, 0);

    lv_obj_t* overlay = lv_obj_create(root_screen_);
    lv_obj_remove_style_all(overlay);
    lv_obj_set_size(overlay, width_, height_);
    lv_obj_set_style_bg_color(overlay, lv_color_hex(0x071225), 0);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_COVER, 0);
    lv_obj_center(overlay);
    lv_obj_clear_flag(overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(overlay);

    lv_obj_t* accent = lv_obj_create(overlay);
    lv_obj_remove_style_all(accent);
    lv_obj_set_size(accent, 72, 4);
    lv_obj_set_style_bg_color(accent, lv_color_hex(0x3DDB8A), 0);
    lv_obj_set_style_bg_opa(accent, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(accent, 2, 0);
    lv_obj_align(accent, LV_ALIGN_CENTER, 0, -48);

    lv_obj_t* title = lv_label_create(overlay);
    const char* title_text = PanelSafeProvisioningSuccessTitle();
    if (!IsRussianLocale() && message != nullptr && message[0] != '\0') {
        title_text = message;
    }
    lv_obj_set_width(title, width_ - 88);
    lv_label_set_long_mode(title, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    brookesia_ui::ApplyTextFont(title);
    lv_label_set_text(title, title_text);
    lv_obj_align(title, LV_ALIGN_CENTER, 0, 0);

    lv_obj_t* hint = lv_label_create(overlay);
    lv_obj_set_width(hint, width_ - 104);
    lv_obj_set_style_text_color(hint, lv_color_hex(0x9AB0C4), 0);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    brookesia_ui::ApplyTextFont(hint);
    lv_label_set_text(hint, PanelSafeRestartingSoonText());
    lv_obj_align(hint, LV_ALIGN_CENTER, 0, 52);

    lv_obj_invalidate(root_screen_);
    lv_obj_invalidate(overlay);
    if (lvgl_.display != nullptr) {
        lv_refr_now(lvgl_.display);
    }
}

void BrookesiaDisplay::ShowSuccessScreen(const char* message)
{
    if (message == nullptr || message[0] == '\0') {
        return;
    }
    ESP_LOGI(TAG, "ShowSuccessScreen: %s", message);

    auto* backlight = Board::GetInstance().GetBacklight();
    const uint8_t saved_brightness =
        (backlight != nullptr) ? backlight->brightness() : static_cast<uint8_t>(0);

    /* BLUFI 挂起后：绝不要 Resume LVGL（默认白底 + SPI callback overwrite → 纯白屏）。
     * 始终直写面板：先黑再深色成功页，盖住二维码白块。 */
    if (lvgl_suspended_ || lvgl_.display == nullptr || root_screen_ == nullptr) {
        PaintProvisioningSuccessPanel(message);
        if (backlight != nullptr) {
            const uint8_t on = saved_brightness > 0 ? saved_brightness : 70;
            backlight->SetBrightness(on);
        }
        ESP_LOGI(TAG, "ShowSuccessScreen: panel-only (no LVGL resume)");
        return;
    }

    {
        DisplayLockGuard guard(this);
        if (!guard.locked() || root_screen_ == nullptr || lvgl_.display == nullptr) {
            ESP_LOGW(TAG, "ShowSuccessScreen: display lock failed, use panel fallback");
            ShowProvisioningFallbackMessage(message);
            return;
        }
        PaintSuccessUiWithLvgl(message);
    }

    if (backlight != nullptr && backlight->brightness() == 0) {
        backlight->RestoreBrightness();
    }
}

void BrookesiaDisplay::UpdateStatusBar(bool update_all)
{
    if (lvgl_suspended_ || lvgl_.display == nullptr) {
        return;
    }
    RefreshStatusLabels();
    DisplayLockGuard guard(this);
    if (!guard.locked()) {
        return;
    }
    if (IsStartupPhase() || wifi_config_hint_active_) {
        SetStatusIconsVisible(false);
        if (status_label_ != nullptr) {
            if (wifi_config_hint_active_ && lv_label_get_text(status_label_)[0] != '\0') {
                lv_obj_clear_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
            }
        }
        if (clock_label_ != nullptr) {
            lv_obj_add_flag(clock_label_, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    RefreshNetworkStatusIcon(update_all);
    RefreshBatteryStatusIcon();
    RaiseHomeChrome();
}

void BrookesiaDisplay::RefreshStatusLabels()
{
    if (lvgl_suspended_ || lvgl_.display == nullptr) {
        return;
    }
    DisplayLockGuard guard(this);
    if (!guard.locked()) {
        return;
    }
    time_t now;
    struct tm timeinfo;
    time(&now);
    localtime_r(&now, &timeinfo);
    UpdateRingCenterClock(timeinfo);
}

void BrookesiaDisplay::SetHomeLayerVisible(bool visible)
{
    const bool was_visible = home_chat_visible_;
    home_chat_visible_ = visible;
    if (home_screen_ != nullptr) {
        if (visible) {
            lv_obj_clear_flag(home_screen_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(home_screen_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (was_visible == visible) {
        return;
    }
    DisplayLockGuard guard(this);
    if (visible) {
        // Idle/回家后：恢复顶部状态栏（如「待命」），并清掉启动阶段居中提示条。
        // 注意：进入 Idle 时常先 SetStatus 再 EnterHomeChat；此时 home 仍隐藏，
        // SetStatus 不会 clear HIDDEN，必须在这里补一次。
        if (!IsStartupPhase() && !boot_animation_running_) {
            DismissStatusMirroredToast();
            if (status_label_ != nullptr) {
                lv_obj_clear_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
                lv_obj_move_foreground(status_label_);
            }
            if (clock_label_ != nullptr) {
                lv_obj_add_flag(clock_label_, LV_OBJ_FLAG_HIDDEN);
            }
            RefreshNetworkStatusIcon(true);
            RefreshBatteryStatusIcon();
            RaiseHomeChrome();
        }
        ApplyEmotionIcon(current_emotion_file_.c_str());
    } else {
        StopEmotionEaf();
        SetStatusIconsVisible(false);
    }
    SyncIdleEmotionRotation();
}

void BrookesiaDisplay::HideAllSubPages()
{
    pages_.HideAll();
    if (subpage_screen_ != nullptr) {
        lv_obj_add_flag(subpage_screen_, LV_OBJ_FLAG_HIDDEN);
    }
}

void BrookesiaDisplay::PrepareSubPageForeground()
{
    if (fullscreen_action_hint_active_) {
        return;
    }
    EnsureSubPagesReady();
    /* Stop emotion EAF — timer decode/present holds the LVGL lock and starves picker scrolls. */
    StopEmotionEaf();
    if (ring_anim_timer_) {
        esp_timer_stop(ring_anim_timer_);
    }
    ring_menu_visible_ = false;
    if (ring_screen_ != nullptr) {
        lv_obj_add_flag(ring_screen_, LV_OBJ_FLAG_HIDDEN);
        UpdateRingMenuGeometry(360);
    }
    SetHomeLayerVisible(false);
    if (subpage_screen_ != nullptr) {
        lv_obj_clear_flag(subpage_screen_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(subpage_screen_);
    }
}

void BrookesiaDisplay::PrepareAlarmForeground()
{
    ESP_LOGI(TAG, "PrepareAlarmForeground: force alarm UI to foreground");
    fullscreen_action_hint_active_ = false;
    wifi_config_hint_active_ = false;
    wifi_qr_page_visible_ = false;
    home_chat_visible_ = false;
    ring_menu_visible_ = false;
    pending_notification_.clear();
    status_toast_active_ = false;

    EnsureSubPagesReady();
    StopEmotionEaf();
    StopBootGifPlaybackLocked();

    if (notification_timer_ != nullptr) {
        esp_timer_stop(notification_timer_);
    }
    if (ring_anim_timer_ != nullptr) {
        esp_timer_stop(ring_anim_timer_);
    }

    if (toast_label_ != nullptr) {
        lv_label_set_text(toast_label_, "");
        lv_obj_add_flag(toast_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (chat_label_ != nullptr) {
        lv_label_set_text(chat_label_, "");
        lv_obj_add_flag(chat_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (power_overlay_label_ != nullptr) {
        lv_label_set_text(power_overlay_label_, "");
        lv_obj_add_flag(power_overlay_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (fullscreen_action_overlay_ != nullptr) {
        lv_obj_add_flag(fullscreen_action_overlay_, LV_OBJ_FLAG_HIDDEN);
    }

    SetOtaProgressUiVisible(false);
    SetWifiQrUiVisible(false);
    SetStatusIconsVisible(false);
    HideAllSubPages();

    if (home_screen_ != nullptr) {
        lv_obj_add_flag(home_screen_, LV_OBJ_FLAG_HIDDEN);
    }
    if (ring_screen_ != nullptr) {
        lv_obj_add_flag(ring_screen_, LV_OBJ_FLAG_HIDDEN);
        UpdateRingMenuGeometry(360);
    }
    if (subpage_screen_ != nullptr) {
        lv_obj_clear_flag(subpage_screen_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(subpage_screen_);
    }
}

void BrookesiaDisplay::RestoreHomeAfterAlarmDismiss()
{
    ESP_LOGI(TAG, "RestoreHomeAfterAlarmDismiss: return to idle home UI");
    fullscreen_action_hint_active_ = false;
    wifi_config_hint_active_ = false;
    wifi_qr_page_visible_ = false;
    ring_menu_visible_ = false;
    status_toast_active_ = false;
    home_chat_visible_ = true;

    if (notification_timer_ != nullptr) {
        esp_timer_stop(notification_timer_);
    }
    if (toast_label_ != nullptr) {
        lv_label_set_text(toast_label_, "");
        lv_obj_add_flag(toast_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (chat_label_ != nullptr) {
        lv_label_set_text(chat_label_, "");
        lv_obj_add_flag(chat_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (power_overlay_label_ != nullptr) {
        lv_label_set_text(power_overlay_label_, "");
        lv_obj_add_flag(power_overlay_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (fullscreen_action_overlay_ != nullptr) {
        lv_obj_add_flag(fullscreen_action_overlay_, LV_OBJ_FLAG_HIDDEN);
    }

    SetOtaProgressUiVisible(false);
    SetWifiQrUiVisible(false);
    HideAllSubPages();
    SetRingMenuVisible(false);

    if (home_screen_ != nullptr) {
        lv_obj_clear_flag(home_screen_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(home_screen_);
    }
    if (!IsStartupPhase() && !boot_animation_running_) {
        DismissStatusMirroredToast();
        if (status_label_ != nullptr) {
            lv_obj_clear_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(status_label_);
        }
        if (clock_label_ != nullptr) {
            lv_obj_add_flag(clock_label_, LV_OBJ_FLAG_HIDDEN);
        }
        RefreshNetworkStatusIcon(true);
        RefreshBatteryStatusIcon();
        RaiseHomeChrome();
    }
    ApplyEmotionIcon(current_emotion_file_.c_str());
    if (root_screen_ != nullptr) {
        lv_obj_invalidate(root_screen_);
    }
    auto& app = Application::GetInstance();
    app.SetChatRouteMode("xiaozhi");
    app.ArmHomeChatIdle();
}

void BrookesiaDisplay::UpdateRingMenuGeometry(int offset_y)
{
    if (ring_panel_ != nullptr) {
        lv_obj_align(ring_panel_, LV_ALIGN_CENTER, 0, offset_y);
    }
}

void BrookesiaDisplay::SetRingMenuVisible(bool visible, int anim_from_y, int anim_to_y)
{
    (void)anim_from_y;
    if (fullscreen_action_hint_active_ && visible) {
        return;
    }
    ring_menu_visible_ = visible;
    if (ring_screen_ == nullptr) {
        SyncIdleEmotionRotation();
        return;
    }
    if (visible) {
        /* WiFi/BLUFI trim frees icon / ring pixel caches; reload before first paint. */
        EnsureRingIconsLoaded();
        if (ring_menu_image_data_.empty()) {
            RefreshRingMenuImage();
        }
        lv_obj_clear_flag(ring_screen_, LV_OBJ_FLAG_HIDDEN);
        UpdateRingMenuGeometry(anim_to_y);
        /* Toast / subpage were created after ring — bring ring above them. */
        lv_obj_move_foreground(ring_screen_);
        for (lv_obj_t* icon : ring_icon_objs_) {
            if (icon != nullptr) {
                lv_obj_clear_flag(icon, LV_OBJ_FLAG_HIDDEN);
            }
        }
        /* One invalidate — avoid per-icon dirty regions that prolong the strip wipe. */
        lv_obj_invalidate(ring_screen_);
        ESP_LOGI(TAG, "Ring menu shown at offset_y=%d", anim_to_y);
    } else {
        lv_obj_add_flag(ring_screen_, LV_OBJ_FLAG_HIDDEN);
        UpdateRingMenuGeometry(360);
    }
    SyncIdleEmotionRotation();
}

bool BrookesiaDisplay::ShouldIgnoreHeadTouchForMenuUi() const
{
    return wifi_qr_page_visible_ || wifi_config_hint_active_ || ring_menu_visible_ || pages_.IsMusicVisible() ||
           pages_.IsPictureVisible() || pages_.IsClockVisible() || pages_.IsSettingsVisible() || pages_.IsHourglassVisible() ||
           pages_.IsIntimacyVisible() || pages_.IsOpenClawVisible() || pages_.IsTelnetVisible();
}

void BrookesiaDisplay::TriggerRingMenuFromBottom(bool animate_from_bottom)
{
    (void)animate_from_bottom;
    DisplayLockGuard guard(this);
    ShowRingMenuOverSubpages();
}

void BrookesiaDisplay::HideRingMenuImmediate()
{
    DisplayLockGuard guard(this);
    if (ring_anim_timer_) {
        esp_timer_stop(ring_anim_timer_);
    }
    SetRingMenuVisible(false);
    SetHomeLayerVisible(home_chat_visible_);
}

void BrookesiaDisplay::ReturnToMainMenu()
{
    DisplayLockGuard guard(this);
    ShowRingMenuOverSubpages();
}

void BrookesiaDisplay::ForceShowRingMenuNow()
{
    ReturnToMainMenu();
}

void BrookesiaDisplay::ShowRingMenuOverSubpages()
{
    if (ring_menu_visible_ && !IsModuleSubPageVisible() && !home_chat_visible_) {
        if (ring_screen_ != nullptr) {
            lv_obj_invalidate(ring_screen_);
        }
        return;
    }
    SetHomeLayerVisible(false);
    if (ring_anim_timer_) {
        esp_timer_stop(ring_anim_timer_);
    }
    ring_anim_step_ = ring_anim_total_steps_;
    /*
     * Hide subpages first (must not block — e.g. music stop is async), then show ring.
     * Do not force-refresh here: synchronous LVGL flush in a touch/release route makes
     * back and page switching feel sticky on the small SPI panel.
     */
    HideAllSubPages();
    SetRingMenuVisible(true, 0, 0);
    // 全局唤醒：显示圆环菜单时重新开启唤醒词检测（宠物信息页会关闭它）
    Application::GetInstance().GetAudioService().EnableWakeWordDetection(true);
}

void BrookesiaDisplay::EnterHomeChatFromRing()
{
    DisplayLockGuard guard(this);
    HideAllSubPages();
    SetRingMenuVisible(false);
    SetHomeLayerVisible(true);
}

void BrookesiaDisplay::SetRingMenuPressedSegment(int segment)
{
    if (segment < -1 || segment >= kRingSegmentCount) {
        return;
    }
    if (ring_pressed_segment_ == segment) {
        return;
    }
    DisplayLockGuard guard(this);
    if (!guard.locked()) {
        return;
    }
    ring_pressed_segment_ = segment;
    RefreshRingMenuImage();
}

void BrookesiaDisplay::ClearRingMenuPressedSegment()
{
    SetRingMenuPressedSegment(-1);
}

void BrookesiaDisplay::RefreshAll()
{
    RefreshStatusLabels();
}

bool BrookesiaDisplay::ShowBootAnimation()
{
    if (boot_animation_running_) {
        return true;
    }
    if (boot_animation_finished_) {
        return false;
    }
    if (!IsSetupUICalled() || root_screen_ == nullptr || lvgl_.display == nullptr) {
        return false;
    }
    if (!MountEafAssets()) {
        return false;
    }

    DisplayLockGuard guard(this);
    if (boot_animation_running_ || boot_animation_finished_) {
        return boot_animation_running_;
    }

    if (ring_anim_timer_) {
        esp_timer_stop(ring_anim_timer_);
    }
    SetRingMenuVisible(false);
    SetHomeLayerVisible(true);
    if (status_label_ != nullptr) {
        lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (chat_label_ != nullptr) {
        lv_obj_add_flag(chat_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (clock_label_ != nullptr) {
        lv_obj_add_flag(clock_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (power_overlay_label_ != nullptr) {
        lv_obj_add_flag(power_overlay_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (toast_label_ != nullptr) {
        lv_obj_add_flag(toast_label_, LV_OBJ_FLAG_HIDDEN);
    }
    SetStatusIconsVisible(false);

    const bool boot_is_logo = StartBootLogoPlaybackLocked();
    bool boot_ready = boot_is_logo;
    bool boot_is_gif = false;
    if (!boot_ready) {
        boot_is_gif = StartBootGifPlaybackLocked();
        boot_ready = boot_is_gif;
    }
    if (!boot_ready) {
        boot_ready = StartBootEafPlaybackLocked();
    }
    if (!boot_ready) {
        ESP_LOGW(TAG, "boot_logo.bin/boot.gif/boot.eaf not available for Brookesia boot animation");
        if (status_label_ != nullptr) {
            lv_obj_clear_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
        }
        return false;
    }

    boot_animation_running_ = true;
    boot_animation_finished_ = false;
    if (CreatePsramStackTask(&BrookesiaDisplay::BootAnimationTask, "boot_anim", 4096, this, 4, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create boot animation task");
        StopEmotionEaf();
        emotion_eaf_mirror_ = true;
        boot_animation_running_ = false;
        boot_animation_finished_ = true;
        if (status_label_ != nullptr) {
            lv_obj_clear_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
        }
        return false;
    }

    if (lvgl_.display != nullptr) {
        lv_refr_now(lvgl_.display);
    }
    RestoreBacklightImmediateFromSettings(startup_backlight_);

    ESP_LOGI(TAG, "Show boot animation: %s via %s",
             boot_is_logo ? "boot_logo.bin" : (boot_is_gif ? "boot.gif" : "boot.eaf"),
             boot_is_logo ? "LvImage" : (boot_is_gif ? "LvglGif" : "VocatEafPlayer"));
    return true;
}

bool BrookesiaDisplay::StartBootLogoPlaybackLocked()
{
    const void* mem = nullptr;
    size_t size = 0;
    if (assets_ == nullptr || !LookupRawAsset(assets_, "boot_logo.bin", &mem, &size) ||
        mem == nullptr || size == 0) {
        return false;
    }
    if (!LoadGfxIconFromMmap(assets_, "boot_logo", &boot_logo_dsc_, &boot_logo_buf_)) {
        return false;
    }

    StopEmotionEaf();
    StopBootGifPlaybackLocked(false);
    if (!EnsureBootAnimationOverlayLocked()) {
        boot_logo_buf_.clear();
        std::memset(&boot_logo_dsc_, 0, sizeof(boot_logo_dsc_));
        return false;
    }

    if (emotion_img_ != nullptr) {
        lv_obj_add_flag(emotion_img_, LV_OBJ_FLAG_HIDDEN);
    }
    if (emotion_box_ != nullptr) {
        lv_obj_add_flag(emotion_box_, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_set_size(boot_img_, boot_logo_dsc_.header.w, boot_logo_dsc_.header.h);
    lv_image_set_pivot(boot_img_, 0, 0);
    lv_image_set_scale(boot_img_, 256);
    lv_obj_align(boot_img_, LV_ALIGN_CENTER, 0, 0);
    lv_image_set_src(boot_img_, &boot_logo_dsc_);
    lv_obj_clear_flag(boot_img_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(boot_overlay_);
    lv_obj_invalidate(boot_overlay_);
    boot_logo_showing_ = true;
    ESP_LOGI(TAG, "Boot logo opened %dx%d",
             static_cast<int>(boot_logo_dsc_.header.w),
             static_cast<int>(boot_logo_dsc_.header.h));
    return true;
}

bool BrookesiaDisplay::StartBootGifPlaybackLocked()
{
    const void* mem = nullptr;
    size_t size = 0;
    if (assets_ == nullptr || !LookupRawAsset(assets_, "boot.gif", &mem, &size) || mem == nullptr || size == 0) {
        return false;
    }

    StopEmotionEaf();
    if (!EnsureBootAnimationOverlayLocked()) {
        return false;
    }

    lv_img_dsc_t gif_src{};
    gif_src.data = static_cast<const uint8_t*>(mem);
    gif_src.data_size = size;

    auto gif_player = std::make_unique<LvglGif>(&gif_src);
    if (!gif_player || !gif_player->IsLoaded()) {
        HideBootAnimationOverlayLocked();
        return false;
    }

    const int frame_w = gif_player->width();
    const int frame_h = gif_player->height();
    if (frame_w <= 0 || frame_h <= 0) {
        HideBootAnimationOverlayLocked();
        return false;
    }

    if (emotion_img_ != nullptr) {
        lv_obj_add_flag(emotion_img_, LV_OBJ_FLAG_HIDDEN);
    }
    if (emotion_box_ != nullptr) {
        lv_obj_add_flag(emotion_box_, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_set_size(boot_img_, frame_w, frame_h);
    lv_image_set_pivot(boot_img_, 0, 0);
    lv_image_set_scale(boot_img_, 256);
    lv_obj_align(boot_img_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_move_foreground(boot_overlay_);
    gif_player->SetLoopCount(1);

    const uint32_t token = ++boot_animation_token_;
    gif_player->SetFrameCallback([this, token, player = gif_player.get()]() {
        if (token != boot_animation_token_ || player == nullptr || boot_img_ == nullptr) {
            return;
        }
        lv_image_set_src(boot_img_, player->image_dsc());
        lv_obj_clear_flag(boot_img_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(boot_overlay_);
        lv_obj_invalidate(boot_img_);
    });

    lv_image_set_src(boot_img_, gif_player->image_dsc());
    lv_obj_clear_flag(boot_img_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_invalidate(boot_overlay_);

    boot_gif_player_ = std::move(gif_player);
    boot_gif_player_->Start();
    if (!boot_gif_player_->IsPlaying()) {
        StopBootGifPlaybackLocked();
        return false;
    }
    ESP_LOGI(TAG, "Boot GIF opened %dx%d", frame_w, frame_h);
    return true;
}

bool BrookesiaDisplay::StartBootEafPlaybackLocked()
{
    const char* eaf_name = MapEmotionToEafFile("boot");
    const void* mem = nullptr;
    size_t size = 0;
    if (assets_ == nullptr || !LookupRawAsset(assets_, eaf_name, &mem, &size) || mem == nullptr || size == 0) {
        return false;
    }

    StopEmotionEaf();
    emotion_eaf_mirror_ = false;
    if (!emotion_eaf_player_.Open(static_cast<const uint8_t*>(mem), size)) {
        emotion_eaf_mirror_ = true;
        return false;
    }

    int frame_w = 0;
    int frame_h = 0;
    if (!emotion_eaf_player_.GetFrameSize(frame_w, frame_h) || frame_w <= 0 || frame_h <= 0) {
        StopEmotionEaf();
        emotion_eaf_mirror_ = true;
        return false;
    }

    /* 完整播放一遍开机动画（不循环截断），播完停在最后一帧，fps 取自资源元数据。 */
    const VocatEafPlayback playback = VocatEafPlaybackForFile(eaf_name);
    emotion_eaf_player_.ConfigurePlayback(false, playback.fps > 0 ? playback.fps : 10);
    ConfigureEmotionImageLayoutCentered(frame_w, frame_h);

    const uint32_t token = emotion_eaf_token_;
    emotion_eaf_player_.SetFrameCallback([this, token]() {
        if (token != emotion_eaf_token_) {
            return;
        }
        emotion_eaf_player_.AdvanceFrame();
        if (!UpdateEmotionEafFramebuffer(token)) {
            return;
        }
        PresentEmotionEafFrameLocked();
    });
    if (UpdateEmotionEafFramebuffer(token)) {
        PresentEmotionEafFrameLocked();
    }
    lv_obj_clear_flag(emotion_img_, LV_OBJ_FLAG_HIDDEN);
    if (emotion_box_ != nullptr) {
        lv_obj_clear_flag(emotion_box_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(emotion_box_);
    }
    emotion_eaf_player_.Start();
    ESP_LOGI(TAG, "Boot EAF opened %dx%d", frame_w, frame_h);
    return true;
}

void BrookesiaDisplay::FinishBootAnimation()
{
    DisplayLockGuard guard(this);
    if (!boot_animation_running_) {
        return;
    }
    StopEmotionEaf();
    emotion_eaf_mirror_ = true;
    HideBootAnimationOverlayLocked();
    boot_animation_running_ = false;
    boot_animation_finished_ = true;

    if (IsStartupPhase() || wifi_config_hint_active_) {
        // 普通启动状态在中间续显；热点配网保留顶部标题和居中的操作提示，
        // 避免动画结束时又叠加一个“配网模式”提示框。
        SetStatusIconsVisible(false);
        if (status_label_ != nullptr) {
            if (wifi_config_hint_active_ && lv_label_get_text(status_label_)[0] != '\0') {
                lv_obj_clear_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
            }
        }
        if (clock_label_ != nullptr) {
            lv_obj_add_flag(clock_label_, LV_OBJ_FLAG_HIDDEN);
        }
        ApplyEmotionIcon(current_emotion_file_.c_str());  // 启动阶段内部会隐藏表情
        if (last_startup_status_.empty()) {
            last_startup_status_ = Lang::Strings::LOADING_ASSETS;
        }
        if (notification_timer_ != nullptr) {
            esp_timer_stop(notification_timer_);
        }
        pending_notification_.clear();
        if (!wifi_qr_page_visible_ && !wifi_config_hint_active_) {
            PresentToast(last_startup_status_.c_str());
            status_toast_active_ = true;
        }
        ESP_LOGI(TAG, "Boot animation finished (startup phase, centered status only)");
        return;
    }

    // 已进入待命/正常阶段：清掉启动阶段遗留的居中提示条，恢复顶部状态栏（如“待命”）显示。
    DismissStatusMirroredToast();
    if (status_label_ != nullptr) {
        lv_obj_clear_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
    }
    RaiseHomeChrome();
    ApplyEmotionIcon("neutral");
    SyncIdleEmotionRotation();
    ESP_LOGI(TAG, "Boot animation finished");
}

void BrookesiaDisplay::BootAnimationTask(void* arg)
{
    auto* self = static_cast<BrookesiaDisplay*>(arg);
    if (self == nullptr) {
        vTaskDelete(nullptr);
        return;
    }

    // 等待开机动画完整播放一遍：播放器在最后一帧会自动停止（gif loop=1 / eaf loop=false）。
    // 用轮询等待而不是固定时长，避免动画帧数较多时被提前截断（“没有完全加载”）。
    const TickType_t start_tick = xTaskGetTickCount();
    const TickType_t min_ticks = pdMS_TO_TICKS(kBootAnimationMinMs);
    const TickType_t max_ticks = pdMS_TO_TICKS(kBootAnimationMaxMs);
    while (self->boot_animation_running_) {
        const TickType_t elapsed = xTaskGetTickCount() - start_tick;
        // 播放结束（且已达到最短展示时间）或达到最长等待时间则退出。
        if (elapsed >= max_ticks) {
            break;
        }
        const bool boot_playing = self->boot_logo_showing_ ? false :
                                  (self->boot_gif_player_ != nullptr ? self->boot_gif_player_->IsPlaying()
                                                                     : self->emotion_eaf_player_.IsPlaying());
        if (!boot_playing && elapsed >= min_ticks) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    {
        DisplayLockGuard guard(self);
        if (self->boot_animation_running_) {
            self->StopBootGifPlaybackLocked(false);
            self->emotion_eaf_player_.Stop();
        }
    }
    vTaskDelay(pdMS_TO_TICKS(kBootLastFrameHoldMs));
    const uint32_t shown_ms = static_cast<uint32_t>(
        (xTaskGetTickCount() - start_tick) * portTICK_PERIOD_MS);
    ESP_LOGI(TAG, "Boot animation display time: %lums", static_cast<unsigned long>(shown_ms));
    self->FinishBootAnimation();
    vTaskDelete(nullptr);
}

void BrookesiaDisplay::ShowPowerOverlay(const char* message, int hold_ms)
{
    const char* text = FontSafePowerOverlayTitle(
        (message != nullptr && message[0] != '\0') ? message : Lang::Strings::DEVICE_SHUTDOWN);
    const char* subtitle = FontSafePowerOverlaySubtitle();
    const int hold = hold_ms > 0 ? hold_ms : 2000;

    if (lvgl_suspended_ || lvgl_.display == nullptr || root_screen_ == nullptr) {
        ESP_LOGW(TAG,
                 "ShowPowerOverlay early direct paint: suspended=%d display=%p root=%p panel=%p hold=%d",
                 lvgl_suspended_, lvgl_.display, root_screen_, panel_, hold);

        last_action_hint_title_ = text;
        last_action_hint_subtitle_ = subtitle;
        fullscreen_action_hint_active_ = true;
        boot_animation_running_ = false;

        /*
         * Startup low-battery can happen after LVGL init but before SetupUI. Keep this path tiny:
         * do not touch audio/LVGL lifecycle here, because those subsystems may still be settling.
         * First make the backlight visible, then paint on LVGL's default screen if it is alive.
         */
        ESP_LOGI(TAG, "ShowPowerOverlay early direct paint: backlight already forced by board");

        if (PaintEarlyLvglActionHint(text, subtitle)) {
            ESP_LOGI(TAG, "ShowPowerOverlay early LVGL paint: done, hold %d ms", hold);
            vTaskDelay(pdMS_TO_TICKS(hold));
            fullscreen_action_hint_active_ = true;
            return;
        }

        ESP_LOGW(TAG, "ShowPowerOverlay early LVGL paint: lock unavailable, fallback to panel paint");
        ESP_LOGI(TAG, "ShowPowerOverlay early direct paint: painting shutdown panel");
        PaintFullscreenActionHintPanel(text, subtitle);
        ESP_LOGI(TAG, "ShowPowerOverlay early direct paint: done, hold %d ms", hold);

        vTaskDelay(pdMS_TO_TICKS(hold));
        fullscreen_action_hint_active_ = true;
        return;
    }

    /* keep_barrier：画完后停 LVGL，避免条带刷新把关机屏撕成「切一半」。 */
    ShowFullscreenActionHint(text, subtitle, hold, true);
}

void BrookesiaDisplay::SealPowerOffUi()
{
    fullscreen_action_hint_active_ = true;
    boot_animation_running_ = false;
    if (root_screen_ == nullptr) {
        ESP_LOGI(TAG, "SealPowerOffUi skipped: early power overlay already painted");
        return;
    }
    /*
     * ShowPowerOverlay 已画过稳定全屏；这里若再刷会闪一下。
     * 仅在 LVGL 尚未停掉时补一次（异常兜底）。
     */
    if (!lvgl_suspended_) {
        StopLvglForExclusivePanelPaint();
        const char* title = !last_action_hint_title_.empty()
                                ? last_action_hint_title_.c_str()
                                : FontSafePowerOverlayTitle(Lang::Strings::DEVICE_SHUTDOWN);
        const char* subtitle =
            !last_action_hint_subtitle_.empty() ? last_action_hint_subtitle_.c_str() : FontSafePowerOverlaySubtitle();
        PaintFullscreenActionHintPanel(title, subtitle);
        EnsureActionHintBacklightOn();
    }
}

void BrookesiaDisplay::HidePowerOverlay()
{
    DisplayLockGuard guard(this);
    if (power_overlay_label_ != nullptr) {
        lv_obj_add_flag(power_overlay_label_, LV_OBJ_FLAG_HIDDEN);
    }
}

void BrookesiaDisplay::ShowMusicPage(bool show)
{
    DisplayLockGuard guard(this);
    if (show) {
        PrepareSubPageForeground();
    }
    pages_.ShowMusic(show);
}

void BrookesiaDisplay::ShowPicturePage(bool show)
{
    if (show) {
        const uint32_t open_seq = ++picture_page_open_seq_;
        Application::GetInstance().Schedule([this, open_seq]() {
            if (open_seq != picture_page_open_seq_) {
                return;
            }
            if (!pages_.RefreshPictureList()) {
                const bool has_tf = TF_IsSdCardMounted();
                const char* msg =
                    has_tf ? Lang::Strings::PICTURE_NO_SD : Lang::Strings::PICTURE_NO_TF;
                ESP_LOGW("BrookesiaDisplay", "Album open blocked: tf=%d images=0", has_tf ? 1 : 0);
                /* Ring first (covers siblings under root), then toast on layer_top. */
                ForceShowRingMenuNow();
                ShowNotification(msg, 2000);
                return;
            }
            if (open_seq != picture_page_open_seq_) {
                return;
            }
            DisplayLockGuard guard(this);
            PrepareSubPageForeground();
            pages_.ShowPicture(true);
        });
        return;
    }
    ++picture_page_open_seq_;
    DisplayLockGuard guard(this);
    pages_.ShowPicture(false);
}

void BrookesiaDisplay::ShowClockPage(bool show)
{
    DisplayLockGuard guard(this);
    if (show) {
        PrepareSubPageForeground();
    }
    pages_.ShowClock(show);
}

void BrookesiaDisplay::ShowSettingsPage(bool show)
{
    DisplayLockGuard guard(this);
    if (show) {
        PrepareSubPageForeground();
    }
    pages_.ShowSettings(show);
}

void BrookesiaDisplay::RefreshSettingsPageUi()
{
    DisplayLockGuard guard(this);
    if (!pages_.IsSettingsVisible()) {
        return;
    }
    pages_.RefreshSettingsUi();
}

void BrookesiaDisplay::ShowHourglassPage(bool show)
{
    DisplayLockGuard guard(this);
    if (show) {
        PrepareSubPageForeground();
    }
    pages_.ShowHourglass(show);
}

void BrookesiaDisplay::ShowIntimacyPage(bool show)
{
    {
        DisplayLockGuard guard(this);
        if (show) {
            PrepareSubPageForeground();
        }
        pages_.ShowIntimacy(show);
    }
    // 全局唤醒：宠物信息页也保持唤醒词检测开启，不再关闭 AFE
    // 原来的逻辑：if (show) EnableWakeWordDetection(false);
}

void BrookesiaDisplay::ShowOpenClawPage(bool show, bool return_to_home)
{
    DisplayLockGuard guard(this);
    if (show) {
        PrepareSubPageForeground();
    }
    pages_.ShowOpenClaw(show, return_to_home);
}

void BrookesiaDisplay::ShowTelnetDictationPage(bool show, bool return_to_home)
{
    DisplayLockGuard guard(this);
    if (show) {
        PrepareSubPageForeground();
    }
    pages_.ShowTelnet(show, return_to_home);
}

void BrookesiaDisplay::SetMusicTracks(const std::vector<std::string>& tracks)
{
    DisplayLockGuard guard(this);
    pages_.SetMusicTracks(tracks);
}

void BrookesiaDisplay::RefreshMusicTracksFromSd()
{
    DisplayLockGuard guard(this);
    pages_.RefreshMusicTracksFromSd();
}

bool BrookesiaDisplay::TryStartLocalMusicPlayback()
{
    DisplayLockGuard guard(this);
    return pages_.TryStartLocalMusicPlayback();
}

std::string BrookesiaDisplay::GetCurrentMusicTrackName() const
{
    return pages_.GetCurrentMusicTrackName();
}

void BrookesiaDisplay::SyncMusicPlayback(const std::string& song_name, int duration_seconds, bool is_playing)
{
    DisplayLockGuard guard(this);
    pages_.SyncMusicPlayback(song_name, duration_seconds, is_playing);
}

bool BrookesiaDisplay::IsMusicPageVisible() const
{
    return pages_.IsMusicVisible();
}

bool BrookesiaDisplay::IsMusicPlaylistVisible() const
{
    return pages_.IsMusicPlaylistVisible();
}

bool BrookesiaDisplay::IsMusicMoreMenuVisible() const
{
    return pages_.IsMusicMoreMenuVisible();
}

bool BrookesiaDisplay::IsMusicDownloadProgressVisible() const
{
    return pages_.IsMusicDownloadProgressVisible();
}

bool BrookesiaDisplay::IsMusicVolumePopupVisible() const
{
    return pages_.IsMusicVolumePopupVisible();
}

void BrookesiaDisplay::ToggleMusicPlaylist()
{
    DisplayLockGuard guard(this);
    pages_.ToggleMusicPlaylist();
}

void BrookesiaDisplay::ToggleMusicMoreMenu()
{
    DisplayLockGuard guard(this);
    pages_.ToggleMusicMoreMenu();
}

void BrookesiaDisplay::ShowMusicVolumePopup(bool show)
{
    DisplayLockGuard guard(this);
    pages_.ShowMusicVolumePopup(show);
}

bool BrookesiaDisplay::HandleMusicVolumeTouchPress(int x, int y)
{
    DisplayLockGuard guard(this);
    return pages_.HandleMusicVolumeTouchPress(x, y);
}

bool BrookesiaDisplay::HandleMusicVolumeTouchMove(int x, int y)
{
    DisplayLockGuard guard(this);
    return pages_.HandleMusicVolumeTouchMove(x, y);
}

bool BrookesiaDisplay::HandleMusicVolumeTouchRelease(int sx, int sy, int ex, int ey, int sdx, int sdy)
{
    DisplayLockGuard guard(this);
    return pages_.HandleMusicVolumeTouchRelease(sx, sy, ex, ey, sdx, sdy);
}

bool BrookesiaDisplay::HandleMusicPlaylistTouchRelease(int sdy, int sx, int sy, int ex, int ey)
{
    DisplayLockGuard guard(this);
    return pages_.HandleMusicPlaylistTouch(sdy, sx, sy, ex, ey);
}

bool BrookesiaDisplay::HandleMusicMoreMenuTouchRelease(int sx, int sy, int ex, int ey)
{
    DisplayLockGuard guard(this);
    return pages_.HandleMusicMoreMenuTouch(sx, sy, ex, ey);
}

bool BrookesiaDisplay::HandleMusicDownloadProgressTouchRelease(int sx, int sy, int ex, int ey)
{
    DisplayLockGuard guard(this);
    return pages_.HandleMusicDownloadTouch(sx, sy, ex, ey);
}

bool BrookesiaDisplay::LoadMusicLyricsFromFile(const std::string& lrc_path)
{
    DisplayLockGuard guard(this);
    return pages_.LoadMusicLyricsFromFile(lrc_path);
}

void BrookesiaDisplay::SetMusicLyricsFromTimestampedLines(const std::vector<std::pair<int, std::string>>& lines)
{
    DisplayLockGuard guard(this);
    pages_.SetMusicLyricsFromTimestampedLines(lines);
}

void BrookesiaDisplay::ClearMusicLyrics()
{
    DisplayLockGuard guard(this);
    pages_.ClearMusicLyrics();
}

bool BrookesiaDisplay::HandleMusicCoverLyricsSwipe(int sdx)
{
    DisplayLockGuard guard(this);
    return pages_.HandleMusicCoverLyricsSwipe(sdx);
}

void BrookesiaDisplay::MusicPrevious()
{
    DisplayLockGuard guard(this);
    pages_.MusicPrevious();
}

void BrookesiaDisplay::MusicNext()
{
    DisplayLockGuard guard(this);
    pages_.MusicNext();
}

void BrookesiaDisplay::MusicTogglePause()
{
    DisplayLockGuard guard(this);
    pages_.MusicTogglePause();
}

int BrookesiaDisplay::MusicCycleVolumeLevel()
{
    DisplayLockGuard guard(this);
    return pages_.MusicCycleVolumeLevel();
}

void BrookesiaDisplay::UpdateMusicPlaylistUi()
{
    DisplayLockGuard guard(this);
    pages_.UpdateMusicUi();
}

void BrookesiaDisplay::SetIntimacy(int value)
{
    DisplayLockGuard guard(this);
    pages_.SetIntimacy(value);
}

void BrookesiaDisplay::SetIntimacyTier(const char* tier)
{
    DisplayLockGuard guard(this);
    pages_.SetIntimacyTier(tier);
}

void BrookesiaDisplay::SetIntimacyUpdatedAt(const char* iso_time)
{
    DisplayLockGuard guard(this);
    pages_.SetIntimacyUpdatedAt(iso_time);
}

void BrookesiaDisplay::SetPetEmotion(int show, const char* tier)
{
    DisplayLockGuard guard(this);
    pages_.SetPetEmotion(show, tier);
}

void BrookesiaDisplay::SetPetVitality(int value)
{
    DisplayLockGuard guard(this);
    pages_.SetPetVitality(value);
}

void BrookesiaDisplay::SetPetDeviceId(const char* device_id)
{
    DisplayLockGuard guard(this);
    pages_.SetPetDeviceId(device_id);
}

int BrookesiaDisplay::GetIntimacy() const
{
    return pages_.GetIntimacy();
}

bool BrookesiaDisplay::IsIntimacyPageVisible() const
{
    return pages_.IsIntimacyVisible();
}

bool BrookesiaDisplay::HandleIntimacyTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey)
{
    DisplayLockGuard guard(this);
    return pages_.HandleIntimacyTouch(sdx, sdy, sx, sy, ex, ey);
}

bool BrookesiaDisplay::IsPicturePageVisible() const
{
    return pages_.IsPictureVisible();
}

bool BrookesiaDisplay::HandlePictureTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey)
{
    DisplayLockGuard guard(this);
    return pages_.HandlePictureTouch(sdx, sdy, sx, sy, ex, ey);
}

bool BrookesiaDisplay::IsModuleSubPageVisible() const
{
    return pages_.IsSettingsVisible() || pages_.IsPictureVisible() ||
           pages_.IsMusicVisible() || pages_.IsClockVisible() || pages_.IsHourglassVisible() ||
           pages_.IsIntimacyVisible() || pages_.IsTelnetVisible() || pages_.IsOpenClawVisible();
}

size_t BrookesiaDisplay::AlarmCount() const
{
    return pages_.AlarmCount();
}

size_t BrookesiaDisplay::AlarmCapacity() const
{
    return pages_.AlarmCapacity();
}

bool BrookesiaDisplay::AddAlarm(uint8_t hour, uint8_t minute, uint8_t weekday_mask)
{
    DisplayLockGuard guard(this);
    EnsureSubPagesReady();
    return pages_.AddAlarm(hour, minute, weekday_mask);
}

bool BrookesiaDisplay::AddAlarmAndShow(uint8_t hour, uint8_t minute, uint8_t weekday_mask)
{
    DisplayLockGuard guard(this);
    PrepareSubPageForeground();
    return pages_.AddAlarmAndShow(hour, minute, weekday_mask);
}

void BrookesiaDisplay::ShowAlarmRingingFromScheduler(const VocatUiDisplay::AlarmItem& alarm)
{
    DisplayLockGuard guard(this);
    if (!guard.locked()) {
        ESP_LOGW(TAG, "ShowAlarmRingingFromScheduler: failed to lock display");
        return;
    }
    PrepareAlarmForeground();
    pages_.ShowAlarmRingingFromScheduler(alarm);
}

void BrookesiaDisplay::OpenAlarmApp()
{
    DisplayLockGuard guard(this);
    PrepareSubPageForeground();
    pages_.OpenAlarmApp();
}

bool BrookesiaDisplay::IsClockPageVisible() const
{
    return pages_.IsClockVisible();
}

bool BrookesiaDisplay::IsAlarmRinging() const
{
    return pages_.IsAlarmRinging();
}

void BrookesiaDisplay::DismissAlarmRinging()
{
    DisplayLockGuard guard(this);
    if (!guard.locked()) {
        return;
    }
    DismissAlarmRingingLocked();
}

bool BrookesiaDisplay::DismissAlarmRingingLocked()
{
    if (!pages_.IsAlarmRinging()) {
        return false;
    }
    pages_.DismissAlarmRinging();
    RestoreHomeAfterAlarmDismiss();
    return true;
}

bool BrookesiaDisplay::HandleClockTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey)
{
    DisplayLockGuard guard(this);
    return pages_.HandleClockTouch(sdx, sdy, sx, sy, ex, ey);
}

void BrookesiaDisplay::HandleClockPickerFingerDown(int x, int y)
{
    /* Prefer try-lock: recursive OK from LVGL; board task must not wait 30s. */
    if (!Lock(50)) {
        return;
    }
    pages_.HandleClockPickerDown(x, y);
    Unlock();
}

bool BrookesiaDisplay::HandleClockPickerFingerMove(int x, int y)
{
    if (!Lock(50)) {
        return false;
    }
    const bool moved = pages_.HandleClockPickerMove(x, y);
    Unlock();
    return moved;
}

bool BrookesiaDisplay::IsSettingsPageVisible() const
{
    return pages_.IsSettingsVisible();
}

void BrookesiaDisplay::HandleSettingsTouchPress(int x, int y)
{
    DisplayLockGuard guard(this);
    pages_.HandleSettingsPress(x, y);
}

bool BrookesiaDisplay::HandleSettingsTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey)
{
    DisplayLockGuard guard(this);
    return pages_.HandleSettingsRelease(sdx, sdy, sx, sy, ex, ey);
}

bool BrookesiaDisplay::HandleSettingsTouchHold(int x, int y)
{
    DisplayLockGuard guard(this);
    return pages_.HandleSettingsHold(x, y);
}

bool BrookesiaDisplay::IsTelnetDictationPageVisible() const
{
    return pages_.IsTelnetVisible();
}

void BrookesiaDisplay::RefreshTelnetDictationTransmissionUi(DeviceState state)
{
    DisplayLockGuard guard(this);
    pages_.RefreshTelnetUi(state);
}

bool BrookesiaDisplay::HandleTelnetDictationTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey)
{
    DisplayLockGuard guard(this);
    return pages_.HandleTelnetTouch(sdx, sdy, sx, sy, ex, ey);
}

bool BrookesiaDisplay::IsOpenClawPageVisible() const
{
    return pages_.IsOpenClawVisible();
}

void BrookesiaDisplay::RefreshOpenClawConversationUi(DeviceState state)
{
    DisplayLockGuard guard(this);
    pages_.RefreshOpenClawUi(state);
}

void BrookesiaDisplay::SetOpenClawBridgeStatus(bool connector_online, const char* pair_code)
{
    DisplayLockGuard guard(this);
    pages_.SetOpenClawBridgeStatus(connector_online, pair_code);
}

bool BrookesiaDisplay::HandleOpenClawTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey)
{
    DisplayLockGuard guard(this);
    return pages_.HandleOpenClawTouch(sdx, sdy, sx, sy, ex, ey);
}

bool BrookesiaDisplay::StartCountdownAndShow(int duration_seconds)
{
    DisplayLockGuard guard(this);
    PrepareSubPageForeground();
    return pages_.StartCountdownAndShow(duration_seconds);
}

void BrookesiaDisplay::OpenCountdownApp()
{
    DisplayLockGuard guard(this);
    PrepareSubPageForeground();
    pages_.OpenCountdownApp();
}

bool BrookesiaDisplay::IsHourglassPageVisible() const
{
    return pages_.IsHourglassVisible();
}

bool BrookesiaDisplay::IsHourglassSuspendedForRingMenu() const
{
    return pages_.IsHourglassSuspendedForRing();
}

void BrookesiaDisplay::LeaveHourglassForOtherRingModule()
{
    DisplayLockGuard guard(this);
    pages_.LeaveHourglassForOtherModule();
}

bool BrookesiaDisplay::HandleHourglassTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey)
{
    DisplayLockGuard guard(this);
    return pages_.HandleHourglassTouch(sdx, sdy, sx, sy, ex, ey);
}

void BrookesiaDisplay::HandleHourglassPickerFingerDown(int x, int y)
{
    if (!Lock(50)) {
        return;
    }
    pages_.HandleHourglassPickerDown(x, y);
    Unlock();
}

bool BrookesiaDisplay::HandleHourglassPickerFingerMove(int x, int y)
{
    if (!Lock(50)) {
        return false;
    }
    const bool moved = pages_.HandleHourglassPickerMove(x, y);
    Unlock();
    return moved;
}

void BrookesiaDisplay::OnRingAnimTick(void* arg)
{
    auto* self = static_cast<BrookesiaDisplay*>(arg);
    if (self == nullptr) {
        return;
    }
    Application::GetInstance().Schedule([self]() {
        if (!self->Lock(100)) {
            return;
        }
        ++self->ring_anim_step_;
        const int y = self->ring_anim_from_y_ +
                      (self->ring_anim_to_y_ - self->ring_anim_from_y_) *
                          self->ring_anim_step_ / self->ring_anim_total_steps_;
        self->UpdateRingMenuGeometry(y);
        if (self->ring_anim_step_ >= self->ring_anim_total_steps_) {
            esp_timer_stop(self->ring_anim_timer_);
        }
        self->Unlock();
    });
}

void BrookesiaDisplay::OnNotificationTimer(void* arg)
{
    auto* self = static_cast<BrookesiaDisplay*>(arg);
    if (self == nullptr) {
        return;
    }
    Application::GetInstance().Schedule([self]() {
        if (!self->Lock(100)) {
            return;
        }
        self->pending_notification_.clear();
        // A timer callback may already have been queued before the hotspot
        // hint stopped the timer. It must not restore a toast over that hint.
        if (self->wifi_config_hint_active_) {
            self->Unlock();
            return;
        }

        /* Startup UI is toast-only (no top bar / emotion). Restoring the last status
         * avoids a black gap after timed toasts (e.g. "已连接") expire. */
        if (IsStartupPhase() && !self->last_startup_status_.empty() && !self->wifi_qr_page_visible_) {
            self->PresentToast(self->last_startup_status_.c_str());
            self->status_toast_active_ = true;
            self->Unlock();
            return;
        }

        if (self->toast_label_ != nullptr) {
            lv_label_set_text(self->toast_label_, "");
            lv_obj_add_flag(self->toast_label_, LV_OBJ_FLAG_HIDDEN);
        }
        self->Unlock();
    });
}

}  // namespace vocat
