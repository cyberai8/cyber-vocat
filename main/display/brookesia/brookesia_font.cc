#include "brookesia_font.h"

#include <cstring>
#include <cstdio>

#include <cJSON.h>
#include <cbin_font.h>
#include <esp_log.h>

#define TAG "BrookesiaFont"

LV_FONT_DECLARE(font_puhui_basic_20_4);
LV_FONT_DECLARE(font_puhui_basic_30_4);
LV_FONT_DECLARE(font_vocat_big_30);

namespace vocat::brookesia_ui {

namespace {

lv_font_t* g_cjk_font = nullptr;

static size_t MmapPayloadSize(size_t stored_size)
{
    /* get_mem() already skips 0x5A5A; asset_size is the file payload length. */
    return stored_size;
}

static void FormatAssetFileName(const char* name, char* out, size_t out_size)
{
    if (name == nullptr || out == nullptr || out_size == 0) {
        return;
    }
    const size_t len = std::strlen(name);
    if (len >= 4 && std::strcmp(name + len - 4, ".bin") == 0) {
        std::snprintf(out, out_size, "%s", name);
    } else {
        std::snprintf(out, out_size, "%s.bin", name);
    }
}

static bool LookupAsset(mmap_assets_handle_t assets, const char* file_name, const void** mem, size_t* size)
{
    const int count = mmap_assets_get_stored_files(assets);
    for (int i = 0; i < count; ++i) {
        const char* name = mmap_assets_get_name(assets, i);
        if (name != nullptr && std::strcmp(name, file_name) == 0) {
            *mem = mmap_assets_get_mem(assets, i);
            *size = MmapPayloadSize(static_cast<size_t>(mmap_assets_get_size(assets, i)));
            return *mem != nullptr && *size > 0;
        }
    }
    return false;
}

static bool LoadFontByName(mmap_assets_handle_t assets, const char* font_file)
{
    const void* mem = nullptr;
    size_t size = 0;
    if (!LookupAsset(assets, font_file, &mem, &size)) {
        ESP_LOGW(TAG, "Font asset not found: %s", font_file);
        return false;
    }

    g_cjk_font = cbin_font_create(const_cast<uint8_t*>(static_cast<const uint8_t*>(mem)));
    if (g_cjk_font == nullptr) {
        ESP_LOGE(TAG, "cbin_font_create failed: %s", font_file);
        return false;
    }

    ESP_LOGI(TAG, "Loaded CJK font: %s (%u bytes)", font_file, static_cast<unsigned>(size));
    return true;
}

}  // namespace

bool InitTextFontFromMmap(mmap_assets_handle_t assets)
{
    if (g_cjk_font != nullptr) {
        return true;
    }
    if (assets == nullptr) {
        return false;
    }

    const void* index_mem = nullptr;
    size_t index_size = 0;
    if (!LookupAsset(assets, "index.json", &index_mem, &index_size)) {
        ESP_LOGW(TAG, "index.json not found in assets, using basic font");
        return LoadFontByName(assets, "font_puhui_common_20_4.bin");
    }

    cJSON* root = cJSON_ParseWithLength(static_cast<const char*>(index_mem), index_size);
    if (root == nullptr) {
        ESP_LOGW(TAG, "Failed to parse index.json, trying default CJK font");
        return LoadFontByName(assets, "font_puhui_common_20_4.bin");
    }

    bool loaded = false;
    const cJSON* font_item = cJSON_GetObjectItem(root, "text_font");
    if (cJSON_IsString(font_item) && font_item->valuestring != nullptr) {
        char font_file[64];
        FormatAssetFileName(font_item->valuestring, font_file, sizeof(font_file));
        loaded = LoadFontByName(assets, font_file);
    }

    cJSON_Delete(root);

    if (!loaded) {
        loaded = LoadFontByName(assets, "font_puhui_common_20_4.bin");
    }
    if (!loaded) {
        ESP_LOGW(TAG, "CJK font unavailable, falling back to font_puhui_basic_20_4");
    }
    return loaded;
}

const lv_font_t* TextFont()
{
    if (g_cjk_font != nullptr) {
        return g_cjk_font;
    }
    return &font_puhui_basic_20_4;
}

const lv_font_t* LargeFont()
{
    if (g_cjk_font != nullptr) {
        return g_cjk_font;
    }
    return &font_puhui_basic_30_4;
}

const lv_font_t* DigitFont()
{
    return &font_puhui_basic_30_4;
}

const lv_font_t* BigFont()
{
    // Wrap the generated subset font with a runtime fallback to the full CJK
    // asset font, so any glyph missing from the subset still renders (just at
    // the smaller 20px size) instead of showing nothing.
    static lv_font_t big;
    static bool inited = false;
    if (!inited) {
        big = font_vocat_big_30;
        big.fallback = TextFont();
        inited = true;
    }
    return &big;
}

void ApplyTextFont(lv_obj_t* obj)
{
    if (obj == nullptr) {
        return;
    }
    lv_obj_set_style_text_font(obj, TextFont(), 0);
}

}  // namespace vocat::brookesia_ui
