#include "brookesia_mmap_icon.h"

#include <cstdio>
#include <cstring>

#include <cJSON.h>
#include <esp_cache.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_memory_utils.h>

#define TAG "BrookesiaIcon"

namespace vocat {

namespace {

constexpr uint8_t kGfxCfRgb565 = 0x04;
constexpr uint8_t kGfxCfRgb565A8 = 0x0A;
/** On-disk gfx / LVGL image header is exactly 3 x uint32 bitfields = 12 bytes. */
constexpr size_t kGfxHeaderBytes = 12;
constexpr size_t kCacheLine = 64;

struct GfxHeader {
    uint8_t magic = 0;
    uint8_t cf = 0;
    uint16_t flags = 0;
    uint16_t w = 0;
    uint16_t h = 0;
    uint16_t stride = 0;
};

static bool ParseGfxHeader(const uint8_t* raw, size_t size, GfxHeader* out)
{
    if (raw == nullptr || out == nullptr || size < kGfxHeaderBytes) {
        return false;
    }
    uint32_t w0 = 0;
    uint32_t w1 = 0;
    uint32_t w2 = 0;
    std::memcpy(&w0, raw + 0, 4);
    std::memcpy(&w1, raw + 4, 4);
    std::memcpy(&w2, raw + 8, 4);
    out->magic = static_cast<uint8_t>(w0 & 0xFF);
    out->cf = static_cast<uint8_t>((w0 >> 8) & 0xFF);
    out->flags = static_cast<uint16_t>((w0 >> 16) & 0xFFFF);
    out->w = static_cast<uint16_t>(w1 & 0xFFFF);
    out->h = static_cast<uint16_t>((w1 >> 16) & 0xFFFF);
    out->stride = static_cast<uint16_t>(w2 & 0xFFFF);
    return out->magic == LV_IMAGE_HEADER_MAGIC && out->w > 0 && out->h > 0 && out->stride >= out->w * 2;
}

static void SwapRgb565Bytes(uint8_t* rgb, size_t rgb_bytes)
{
    for (size_t i = 0; i + 1 < rgb_bytes; i += 2) {
        const uint8_t tmp = rgb[i];
        rgb[i] = rgb[i + 1];
        rgb[i + 1] = tmp;
    }
}

static void SyncPsramCache(void* data, size_t bytes)
{
    if (data == nullptr || bytes == 0 || !esp_ptr_external_ram(data)) {
        return;
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(data);
    const uintptr_t aligned = addr & ~(kCacheLine - 1);
    const size_t prefix = static_cast<size_t>(addr - aligned);
    const size_t sync_size = ((bytes + prefix + kCacheLine - 1) / kCacheLine) * kCacheLine;
    esp_cache_msync(reinterpret_cast<void*>(aligned), sync_size, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
}

/**
 * Convert gfx icon to LVGL-native pixels.
 * RGB565A8 keeps the alpha plane so transparent corners do not draw as black squares.
 */
static bool ConvertGfxIconPixels(const uint8_t* file, size_t file_size, std::vector<uint8_t>* out_pixels,
                                 uint16_t* out_w, uint16_t* out_h, lv_color_format_t* out_cf)
{
    GfxHeader hdr{};
    if (!ParseGfxHeader(file, file_size, &hdr)) {
        return false;
    }

    const uint8_t* payload = file + kGfxHeaderBytes;
    const size_t payload_size = file_size - kGfxHeaderBytes;
    const size_t src_rgb_bytes = static_cast<size_t>(hdr.stride) * hdr.h;
    const size_t dst_stride = static_cast<size_t>(hdr.w) * 2;
    const size_t dst_rgb_bytes = dst_stride * hdr.h;

    if (hdr.cf == kGfxCfRgb565) {
        if (payload_size < src_rgb_bytes) {
            return false;
        }
        out_pixels->resize(dst_rgb_bytes);
        for (uint16_t y = 0; y < hdr.h; ++y) {
            const uint8_t* src = payload + static_cast<size_t>(y) * hdr.stride;
            uint8_t* dst = out_pixels->data() + static_cast<size_t>(y) * dst_stride;
            std::memcpy(dst, src, dst_stride);
        }
        SwapRgb565Bytes(out_pixels->data(), out_pixels->size());
        *out_w = hdr.w;
        *out_h = hdr.h;
        *out_cf = LV_COLOR_FORMAT_RGB565;
        return true;
    }

    if (hdr.cf != kGfxCfRgb565A8) {
        ESP_LOGW(TAG, "Unsupported gfx cf=0x%02x", hdr.cf);
        return false;
    }

    const size_t alpha_bytes = static_cast<size_t>(hdr.w) * hdr.h;
    if (payload_size < src_rgb_bytes + alpha_bytes) {
        ESP_LOGW(TAG, "RGB565A8 truncated: need %u got %u",
                 static_cast<unsigned>(src_rgb_bytes + alpha_bytes), static_cast<unsigned>(payload_size));
        return false;
    }

    /* LVGL RGB565A8: tightly packed RGB565 plane, then A8 plane (w*h). */
    out_pixels->resize(dst_rgb_bytes + alpha_bytes);
    for (uint16_t y = 0; y < hdr.h; ++y) {
        const uint8_t* src = payload + static_cast<size_t>(y) * hdr.stride;
        uint8_t* dst = out_pixels->data() + static_cast<size_t>(y) * dst_stride;
        std::memcpy(dst, src, dst_stride);
    }
    SwapRgb565Bytes(out_pixels->data(), dst_rgb_bytes);
    std::memcpy(out_pixels->data() + dst_rgb_bytes, payload + src_rgb_bytes, alpha_bytes);

    *out_w = hdr.w;
    *out_h = hdr.h;
    *out_cf = LV_COLOR_FORMAT_RGB565A8;
    return true;
}

static void FillLvImageDsc(lv_image_dsc_t* out_dsc, const std::vector<uint8_t>& pixels, uint16_t w, uint16_t h,
                           lv_color_format_t cf)
{
    std::memset(out_dsc, 0, sizeof(*out_dsc));
    out_dsc->header.magic = LV_IMAGE_HEADER_MAGIC;
    out_dsc->header.cf = cf;
    out_dsc->header.flags = 0;
    out_dsc->header.w = w;
    out_dsc->header.h = h;
    out_dsc->header.stride = static_cast<uint32_t>(w) * 2;
    out_dsc->header.reserved_2 = 0;
    out_dsc->data_size = static_cast<uint32_t>(pixels.size());
    out_dsc->data = pixels.data();
}

static bool LookupAsset(mmap_assets_handle_t assets, const char* file_name, const void** mem, size_t* size)
{
    const int count = mmap_assets_get_stored_files(assets);
    for (int i = 0; i < count; ++i) {
        const char* name = mmap_assets_get_name(assets, i);
        if (name != nullptr && std::strcmp(name, file_name) == 0) {
            *mem = mmap_assets_get_mem(assets, i);
            /* Table asset_size is the original file length (without the 0x5A5A
             * prefix). get_mem() already points past that prefix. */
            const int raw_size = mmap_assets_get_size(assets, i);
            *size = raw_size > 0 ? static_cast<size_t>(raw_size) : 0;
            return *mem != nullptr && *size > 0;
        }
    }
    return false;
}

static bool ResolveIconAssetFile(mmap_assets_handle_t assets, const char* icon_name, char* out_file, size_t out_size)
{
    if (assets == nullptr || icon_name == nullptr || out_file == nullptr || out_size == 0) {
        return false;
    }

    std::snprintf(out_file, out_size, "%s.bin", icon_name);
    const void* mem = nullptr;
    size_t size = 0;
    if (LookupAsset(assets, out_file, &mem, &size) || LookupAsset(assets, icon_name, &mem, &size)) {
        return true;
    }

    const void* index_mem = nullptr;
    size_t index_size = 0;
    if (!LookupAsset(assets, "index.json", &index_mem, &index_size) || index_mem == nullptr || index_size == 0) {
        return false;
    }

    cJSON* root = cJSON_ParseWithLength(static_cast<const char*>(index_mem), index_size);
    if (root == nullptr) {
        return false;
    }

    bool resolved = false;
    const cJSON* icon_collection = cJSON_GetObjectItem(root, "icon_collection");
    if (cJSON_IsArray(icon_collection)) {
        const int count = cJSON_GetArraySize(icon_collection);
        for (int i = 0; i < count; ++i) {
            const cJSON* item = cJSON_GetArrayItem(icon_collection, i);
            const cJSON* name = cJSON_GetObjectItem(item, "name");
            const cJSON* file = cJSON_GetObjectItem(item, "file");
            if (!cJSON_IsString(name) || !cJSON_IsString(file) || name->valuestring == nullptr ||
                file->valuestring == nullptr) {
                continue;
            }
            if (std::strcmp(name->valuestring, icon_name) != 0) {
                continue;
            }
            std::snprintf(out_file, out_size, "%s", file->valuestring);
            resolved = LookupAsset(assets, out_file, &mem, &size);
            break;
        }
    }

    cJSON_Delete(root);
    return resolved;
}

}  // namespace

bool LoadGfxIconFromMmap(mmap_assets_handle_t assets, const char* icon_name, lv_image_dsc_t* out_dsc,
                         std::vector<uint8_t>* cache)
{
    if (assets == nullptr || icon_name == nullptr || out_dsc == nullptr || cache == nullptr) {
        return false;
    }

    char bin_name[48];
    const void* mem = nullptr;
    size_t size = 0;
    if (!ResolveIconAssetFile(assets, icon_name, bin_name, sizeof(bin_name)) ||
        !LookupAsset(assets, bin_name, &mem, &size)) {
        ESP_LOGW(TAG, "Icon asset not found: %s", icon_name);
        return false;
    }

    if (mem == nullptr || size <= kGfxHeaderBytes) {
        ESP_LOGW(TAG, "Icon asset invalid: %s", icon_name);
        return false;
    }

    uint16_t w = 0;
    uint16_t h = 0;
    lv_color_format_t cf = LV_COLOR_FORMAT_RGB565;
    if (!ConvertGfxIconPixels(static_cast<const uint8_t*>(mem), size, cache, &w, &h, &cf)) {
        ESP_LOGW(TAG, "Icon convert failed: %s", icon_name);
        cache->clear();
        return false;
    }

    FillLvImageDsc(out_dsc, *cache, w, h, cf);
    SyncPsramCache(cache->data(), cache->size());

    ESP_LOGI(TAG, "Loaded icon %s (%ux%u cf=%s bytes=%u)", icon_name, w, h,
             cf == LV_COLOR_FORMAT_RGB565A8 ? "RGB565A8" : "RGB565",
             static_cast<unsigned>(out_dsc->data_size));
    return true;
}

}  // namespace vocat
