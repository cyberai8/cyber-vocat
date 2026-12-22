#include "emote_display.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <string>
#include <sys/stat.h>
#include <vector>

#include <esp_err.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>

#include "jpg/jpeg_to_image.h"
#include "bmp_to_frame.h"
#include "draw/lv_draw_buf.h"
#include "assets/lang_config.h"
#define LODEPNG_NO_COMPILE_CPP
#define LODEPNG_NO_COMPILE_DISK
#define LODEPNG_NO_COMPILE_ALLOCATORS
#include "libs/lodepng/lodepng.h"

#include "application.h"
#include "boards/common/TF_menthod.h"

extern "C" void* lodepng_malloc(size_t size)
{
    void* ptr = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ptr == nullptr) {
        ptr = heap_caps_malloc(size, MALLOC_CAP_8BIT);
    }
    return ptr;
}

extern "C" void* lodepng_realloc(void* ptr, size_t new_size)
{
    void* next = heap_caps_realloc(ptr, new_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (next == nullptr) {
        next = heap_caps_realloc(ptr, new_size, MALLOC_CAP_8BIT);
    }
    return next;
}

extern "C" void lodepng_free(void* ptr)
{
    heap_caps_free(ptr);
}

namespace emote {

namespace {
static const char* TAG = "EmotePicturePage";
constexpr const char* kMountPoint = "/sdcard";
constexpr int kPictureSwipePx = 55;
constexpr int kPictureTapMovePx = 18;
constexpr uint32_t kPictureInfoTextColor = 0xFFFFFF;
/** 与 emote 资源中 SPIFFS 字体行高一致，避免 CJK 被整行跳过不画 */
constexpr int kPictureLabelH = 40;
constexpr int kPictureBackY = 10;
constexpr int kPictureNameY = kPictureBackY + kPictureLabelH;
constexpr int kPictureSettingsY = kPictureNameY + kPictureLabelH;
/** RGB565 深灰，模拟黑底半透明条在照片上的效果 */
constexpr uint32_t kPictureInfoBgColor = 0x2104;

std::string ToLowerCopy(const std::string& s)
{
    std::string lower = s;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return lower;
}

bool EndsWithSupportedImage(const std::string& name)
{
    const std::string lower = ToLowerCopy(name);
    const bool is_jpeg = lower.size() >= 4 &&
                         (lower.rfind(".jpg") == lower.size() - 4 ||
                          (lower.size() >= 5 && lower.rfind(".jpeg") == lower.size() - 5));
    const bool is_png = lower.size() >= 4 && lower.rfind(".png") == lower.size() - 4;
    const bool is_bmp = lower.size() >= 4 && lower.rfind(".bmp") == lower.size() - 4;
    return is_jpeg || is_png || is_bmp;
}

bool IsPngPath(const std::string& path)
{
    const std::string lower = ToLowerCopy(path);
    return lower.size() >= 4 && lower.rfind(".png") == lower.size() - 4;
}

bool IsBmpPath(const std::string& path)
{
    const std::string lower = ToLowerCopy(path);
    return lower.size() >= 4 && lower.rfind(".bmp") == lower.size() - 4;
}

enum class ImageKind {
    kUnknown,
    kJpeg,
    kPng,
    kBmp,
};

ImageKind DetectImageKind(const uint8_t* data, size_t len)
{
    static constexpr uint8_t kPngSignature[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    if (len >= sizeof(kPngSignature) && std::memcmp(data, kPngSignature, sizeof(kPngSignature)) == 0) {
        return ImageKind::kPng;
    }
    if (len >= 3 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF) {
        return ImageKind::kJpeg;
    }
    if (len >= 2 && data[0] == 'B' && data[1] == 'M') {
        return ImageKind::kBmp;
    }
    return ImageKind::kUnknown;
}

void LogUnsupportedImageSignature(const std::string& path, const uint8_t* data, size_t len)
{
    char header[3 * 8 + 1] = {};
    const size_t show_len = std::min<size_t>(len, 8);
    for (size_t i = 0; i < show_len; ++i) {
        std::snprintf(header + i * 3, sizeof(header) - i * 3, "%02X ", data[i]);
    }
    ESP_LOGW(TAG, "Unsupported image signature for %s: len=%u head=%s",
             path.c_str(), static_cast<unsigned>(len), header);
}

bool ReadWholeFile(const std::string& path, std::vector<uint8_t>& out)
{
    struct stat st = {};
    if (stat(path.c_str(), &st) != 0 || st.st_size <= 0) {
        ESP_LOGW(TAG, "stat failed for %s", path.c_str());
        return false;
    }

    FILE* fp = fopen(path.c_str(), "rb");
    if (fp == nullptr) {
        ESP_LOGW(TAG, "open failed for %s", path.c_str());
        return false;
    }

    out.resize(static_cast<size_t>(st.st_size));
    const size_t read_len = fread(out.data(), 1, out.size(), fp);
    fclose(fp);

    if (read_len != out.size()) {
        ESP_LOGW(TAG, "read failed for %s: %u/%u", path.c_str(),
                 static_cast<unsigned>(read_len), static_cast<unsigned>(out.size()));
        out.clear();
        return false;
    }
    return true;
}

bool ReadWholeFilePsram(const std::string& path, uint8_t** out_buf, size_t* out_len)
{
    if (out_buf == nullptr || out_len == nullptr) {
        return false;
    }
    *out_buf = nullptr;
    *out_len = 0;

    struct stat st = {};
    if (stat(path.c_str(), &st) != 0 || st.st_size <= 0) {
        ESP_LOGW(TAG, "stat failed for %s", path.c_str());
        return false;
    }

    FILE* fp = fopen(path.c_str(), "rb");
    if (fp == nullptr) {
        ESP_LOGW(TAG, "open failed for %s", path.c_str());
        return false;
    }

    const size_t len = static_cast<size_t>(st.st_size);
    uint8_t* buf = static_cast<uint8_t*>(heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (buf == nullptr) {
        fclose(fp);
        ESP_LOGW(TAG, "PSRAM alloc failed for %s: %u bytes", path.c_str(), static_cast<unsigned>(len));
        return false;
    }

    const size_t read_len = fread(buf, 1, len, fp);
    fclose(fp);
    if (read_len != len) {
        ESP_LOGW(TAG, "read failed for %s: %u/%u", path.c_str(),
                 static_cast<unsigned>(read_len), static_cast<unsigned>(len));
        heap_caps_free(buf);
        return false;
    }

    *out_buf = buf;
    *out_len = len;
    return true;
}

void AddPicturePath(std::vector<std::string>& image_paths, const std::string& path)
{
    if (std::find(image_paths.begin(), image_paths.end(), path) == image_paths.end()) {
        image_paths.push_back(path);
    }
}

void CollectImagesInDir(const char* dir_path, int depth, std::vector<std::string>& image_paths)
{
    DIR* dir = opendir(dir_path);
    if (dir == nullptr) {
        return;
    }

    struct dirent* entry = nullptr;
    while ((entry = readdir(dir)) != nullptr) {
        if (entry->d_name[0] == '\0' || entry->d_name[0] == '.') {
            continue;
        }
        std::string name(entry->d_name);
        const std::string full_path = std::string(dir_path) + "/" + name;
        if (EndsWithSupportedImage(name)) {
            AddPicturePath(image_paths, full_path);
            continue;
        }

        if (depth > 0) {
            struct stat st = {};
            if (stat(full_path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                CollectImagesInDir(full_path.c_str(), depth - 1, image_paths);
            }
        }
    }

    closedir(dir);
}

std::vector<std::string> CollectSdImages()
{
    constexpr const char* kDirs[] = {
        "/sdcard/picture",
        "/sdcard/pictures",
        "/sdcard/images",
        "/sdcard/DCIM",
        "/sdcard/pic",
        kMountPoint,
    };

    std::vector<std::string> image_paths;
    for (const char* dir : kDirs) {
        CollectImagesInDir(dir, 1, image_paths);
    }
    std::sort(image_paths.begin(), image_paths.end());
    return image_paths;
}

uint16_t PrepareRgb565ForGfx(uint16_t rgb565)
{
    return static_cast<uint16_t>((rgb565 >> 8) | (rgb565 << 8));
}

const char* BaseName(const std::string& path)
{
    const size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) {
        return path.c_str();
    }
    return path.c_str() + slash + 1;
}

void StyleInfoLabel(gfx_obj_t* label, uint16_t w, uint16_t h, gfx_font_t font,
                    gfx_label_long_mode_t long_mode, gfx_text_align_t text_align)
{
    if (label == nullptr) {
        return;
    }
    gfx_obj_set_size(label, w, h);
    gfx_label_set_long_mode(label, long_mode);
    gfx_label_set_text_align(label, text_align);
    gfx_label_set_vertical_align(label, 1);
    gfx_label_set_color(label, GFX_COLOR_HEX(kPictureInfoTextColor));
    gfx_label_set_opa(label, 205);
    gfx_label_set_font(label, font);
    gfx_label_set_bg_color(label, GFX_COLOR_HEX(kPictureInfoBgColor));
    gfx_label_set_bg_opa(label, 150);
    gfx_label_set_bg_enable(label, true);
    gfx_label_set_bg_radius(label, static_cast<uint16_t>(h / 2));
    gfx_obj_set_visible(label, false);
}

bool HitRect(int x, int y, int cx, int cy, int w, int h)
{
    return x >= cx - w / 2 && x <= cx + w / 2 && y >= cy - h / 2 && y <= cy + h / 2;
}

void ScaleContainRgb565(const uint8_t* src, size_t src_w, size_t src_h, size_t src_stride,
                        uint8_t* dst, size_t dst_w, size_t dst_h)
{
    std::memset(dst, 0, dst_w * dst_h * 2);
    const size_t src_stride_px = src_stride / 2;
    const uint16_t* src_px = reinterpret_cast<const uint16_t*>(src);
    uint16_t* dst_px = reinterpret_cast<uint16_t*>(dst);

    size_t fit_w = dst_w;
    size_t fit_h = (src_h * dst_w) / std::max<size_t>(1, src_w);
    if (fit_h > dst_h) {
        fit_h = dst_h;
        fit_w = (src_w * dst_h) / std::max<size_t>(1, src_h);
    }
    fit_w = std::max<size_t>(1, std::min(fit_w, dst_w));
    fit_h = std::max<size_t>(1, std::min(fit_h, dst_h));
    const size_t x0 = (dst_w - fit_w) / 2;
    const size_t y0 = (dst_h - fit_h) / 2;

    for (size_t y = 0; y < fit_h; ++y) {
        const size_t sy = std::min(src_h - 1, (y * src_h) / fit_h);
        for (size_t x = 0; x < fit_w; ++x) {
            const size_t sx = std::min(src_w - 1, (x * src_w) / fit_w);
            dst_px[(y0 + y) * dst_w + (x0 + x)] =
                PrepareRgb565ForGfx(src_px[sy * src_stride_px + sx]);
        }
    }
}

void ScaleContainRgb888ToRgb565(const uint8_t* src, size_t src_w, size_t src_h, size_t src_stride,
                                uint8_t* dst, size_t dst_w, size_t dst_h)
{
    std::memset(dst, 0, dst_w * dst_h * 2);
    size_t fit_w = dst_w;
    size_t fit_h = (src_h * dst_w) / std::max<size_t>(1, src_w);
    if (fit_h > dst_h) {
        fit_h = dst_h;
        fit_w = (src_w * dst_h) / std::max<size_t>(1, src_h);
    }
    fit_w = std::max<size_t>(1, std::min(fit_w, dst_w));
    fit_h = std::max<size_t>(1, std::min(fit_h, dst_h));
    const size_t x0 = (dst_w - fit_w) / 2;
    const size_t y0 = (dst_h - fit_h) / 2;

    uint16_t* dst_px = reinterpret_cast<uint16_t*>(dst);
    for (size_t y = 0; y < fit_h; ++y) {
        const size_t sy = std::min(src_h - 1, (y * src_h) / fit_h);
        const uint8_t* src_row = src + sy * src_stride;
        for (size_t x = 0; x < fit_w; ++x) {
            const size_t sx = std::min(src_w - 1, (x * src_w) / fit_w);
            const uint8_t* px = src_row + sx * 3;
            const uint16_t rgb565 = static_cast<uint16_t>(((px[0] & 0xF8) << 8) |
                                                          ((px[1] & 0xFC) << 3) |
                                                          (px[2] >> 3));
            dst_px[(y0 + y) * dst_w + (x0 + x)] = PrepareRgb565ForGfx(rgb565);
        }
    }
}

void ScaleContainGray8ToRgb565(const uint8_t* src, size_t src_w, size_t src_h, size_t src_stride,
                               uint8_t* dst, size_t dst_w, size_t dst_h)
{
    std::memset(dst, 0, dst_w * dst_h * 2);
    size_t fit_w = dst_w;
    size_t fit_h = (src_h * dst_w) / std::max<size_t>(1, src_w);
    if (fit_h > dst_h) {
        fit_h = dst_h;
        fit_w = (src_w * dst_h) / std::max<size_t>(1, src_h);
    }
    fit_w = std::max<size_t>(1, std::min(fit_w, dst_w));
    fit_h = std::max<size_t>(1, std::min(fit_h, dst_h));
    const size_t x0 = (dst_w - fit_w) / 2;
    const size_t y0 = (dst_h - fit_h) / 2;

    uint16_t* dst_px = reinterpret_cast<uint16_t*>(dst);
    for (size_t y = 0; y < fit_h; ++y) {
        const size_t sy = std::min(src_h - 1, (y * src_h) / fit_h);
        const uint8_t* src_row = src + sy * src_stride;
        for (size_t x = 0; x < fit_w; ++x) {
            const size_t sx = std::min(src_w - 1, (x * src_w) / fit_w);
            const uint8_t g = src_row[sx];
            const uint16_t rgb565 = static_cast<uint16_t>(((g & 0xF8) << 8) |
                                                          ((g & 0xFC) << 3) |
                                                          (g >> 3));
            dst_px[(y0 + y) * dst_w + (x0 + x)] = PrepareRgb565ForGfx(rgb565);
        }
    }
}

void ScaleContainArgb8888ToRgb565(const uint8_t* src, size_t src_w, size_t src_h, size_t src_stride,
                                  uint8_t* dst, size_t dst_w, size_t dst_h)
{
    std::memset(dst, 0, dst_w * dst_h * 2);
    size_t fit_w = dst_w;
    size_t fit_h = (src_h * dst_w) / std::max<size_t>(1, src_w);
    if (fit_h > dst_h) {
        fit_h = dst_h;
        fit_w = (src_w * dst_h) / std::max<size_t>(1, src_h);
    }
    fit_w = std::max<size_t>(1, std::min(fit_w, dst_w));
    fit_h = std::max<size_t>(1, std::min(fit_h, dst_h));
    const size_t x0 = (dst_w - fit_w) / 2;
    const size_t y0 = (dst_h - fit_h) / 2;

    uint16_t* dst_px = reinterpret_cast<uint16_t*>(dst);
    for (size_t y = 0; y < fit_h; ++y) {
        const size_t sy = std::min(src_h - 1, (y * src_h) / fit_h);
        const uint8_t* src_row = src + sy * src_stride;
        for (size_t x = 0; x < fit_w; ++x) {
            const size_t sx = std::min(src_w - 1, (x * src_w) / fit_w);
            const uint8_t* px = src_row + sx * 4;
            const uint8_t r = px[0];
            const uint8_t g = px[1];
            const uint8_t b = px[2];
            const uint16_t rgb565 = static_cast<uint16_t>(((r & 0xF8) << 8) |
                                                          ((g & 0xFC) << 3) |
                                                          (b >> 3));
            dst_px[(y0 + y) * dst_w + (x0 + x)] = PrepareRgb565ForGfx(rgb565);
        }
    }
}
} // namespace

void EmoteDisplay::BuildPictureUi()
{
    if (picture_imgs_[0] != nullptr || !emote_handle_) {
        return;
    }

    for (size_t i = 0; i < picture_imgs_.size(); ++i) {
        char obj_name[40];
        std::snprintf(obj_name, sizeof(obj_name), "xiaozhi_picture_fullscreen_%u", static_cast<unsigned>(i));
        picture_imgs_[i] = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_IMAGE, obj_name);
        if (picture_imgs_[i] == nullptr) {
            ESP_LOGE(TAG, "BuildPictureUi: failed to create image object %u", static_cast<unsigned>(i));
            return;
        }
        gfx_obj_set_pos(picture_imgs_[i], 0, 0);
        gfx_obj_set_visible(picture_imgs_[i], false);
    }

    picture_back_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_picture_back");
    picture_name_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_picture_name");
    picture_settings_label_ = emote_create_obj_by_type(emote_handle_, EMOTE_OBJ_TYPE_LABEL, "xiaozhi_picture_settings");
    if (picture_back_label_ == nullptr || picture_name_label_ == nullptr || picture_settings_label_ == nullptr) {
        ESP_LOGE(TAG, "BuildPictureUi: failed to create picture info labels");
        return;
    }

    const uint16_t w = static_cast<uint16_t>(width_ > 20 ? width_ - 20 : width_);
    gfx_font_t cjk_font = const_cast<void*>(GetClockCjkFont());
    StyleInfoLabel(picture_back_label_, w, kPictureLabelH, cjk_font, GFX_LABEL_LONG_CLIP, GFX_TEXT_ALIGN_CENTER);
    StyleInfoLabel(picture_name_label_, w, kPictureLabelH, cjk_font, GFX_LABEL_LONG_SCROLL, GFX_TEXT_ALIGN_CENTER);
    StyleInfoLabel(picture_settings_label_, w, kPictureLabelH, cjk_font, GFX_LABEL_LONG_CLIP, GFX_TEXT_ALIGN_CENTER);
    gfx_obj_align(picture_back_label_, GFX_ALIGN_TOP_MID, 0, kPictureBackY);
    gfx_obj_align(picture_name_label_, GFX_ALIGN_TOP_MID, 0, kPictureNameY);
    gfx_obj_align(picture_settings_label_, GFX_ALIGN_TOP_MID, 0, kPictureSettingsY);
}

bool EmoteDisplay::RefreshSdPictureList()
{
    picture_files_ = CollectSdImages();
    if (picture_files_.empty()) {
        ESP_LOGW(TAG, "No JPG/JPEG/PNG image found on SD card");
        picture_index_ = 0;
        return false;
    }
    if (picture_index_ >= picture_files_.size()) {
        picture_index_ = 0;
    }
    ESP_LOGI(TAG, "Found %u SD picture(s)", static_cast<unsigned>(picture_files_.size()));
    return true;
}

bool EmoteDisplay::LoadSdPictureAt(size_t index, size_t slot)
{
    if (slot >= picture_image_data_.size()) {
        return false;
    }
    if (picture_files_.empty() && !RefreshSdPictureList()) {
        return false;
    }
    if (picture_files_.empty()) {
        return false;
    }
    index %= picture_files_.size();
    const std::string& image_path = picture_files_[index];
    const bool is_png = IsPngPath(image_path);
    const bool is_bmp = IsBmpPath(image_path);
    size_t src_w = 0;
    size_t src_h = 0;
    size_t src_stride = 0;
    const size_t dst_w = static_cast<size_t>(std::max(1, width_));
    const size_t dst_h = static_cast<size_t>(std::max(1, height_));
    const size_t dst_size = dst_w * dst_h * 2;
    if (picture_image_data_size_[slot] != dst_size) {
        if (picture_image_data_[slot] != nullptr) {
            heap_caps_free(picture_image_data_[slot]);
            picture_image_data_[slot] = nullptr;
            picture_image_data_size_[slot] = 0;
        }
        picture_image_data_[slot] = static_cast<uint8_t*>(
            heap_caps_malloc(dst_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (picture_image_data_[slot] == nullptr) {
            picture_image_data_[slot] = static_cast<uint8_t*>(heap_caps_malloc(dst_size, MALLOC_CAP_8BIT));
        }
        if (picture_image_data_[slot] == nullptr) {
            ESP_LOGW(TAG, "Picture frame alloc failed: %u bytes, free=%u internal=%u psram=%u",
                     static_cast<unsigned>(dst_size),
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)),
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
            return false;
        }
        picture_image_data_size_[slot] = dst_size;
    }
    std::memset(picture_image_data_[slot], 0, dst_size);
    if (is_bmp) {
        uint8_t* bmp_data = nullptr;
        size_t bmp_len = 0;
        if (!ReadWholeFilePsram(image_path, &bmp_data, &bmp_len)) {
            return false;
        }
        const bool ok = bmp_to_rgb565_frame(bmp_data, bmp_len, picture_image_data_[slot], dst_w, dst_h, dst_w * 2,
                                            true, &src_w, &src_h);
        heap_caps_free(bmp_data);
        if (!ok) {
            ESP_LOGW(TAG, "BMP decode failed for %s", image_path.c_str());
            return false;
        }
    } else if (is_png) {
#if LV_USE_LODEPNG
        uint8_t* png_data = nullptr;
        size_t png_len = 0;
        if (!ReadWholeFilePsram(image_path, &png_data, &png_len)) {
            return false;
        }
        const ImageKind image_kind = DetectImageKind(png_data, png_len);
        if (image_kind == ImageKind::kJpeg) {
            ESP_LOGW(TAG, "Image extension mismatch, decoding JPEG data from PNG path: %s", image_path.c_str());
            const esp_err_t ret = jpeg_to_rgb565_frame(png_data, png_len, picture_image_data_[slot],
                                                       dst_w, dst_h, dst_w * 2, false, &src_w, &src_h);
            heap_caps_free(png_data);
            if (ret != ESP_OK) {
                ESP_LOGW(TAG, "Decode failed for %s: %s", image_path.c_str(), esp_err_to_name(ret));
                return false;
            }
        } else if (image_kind == ImageKind::kPng) {
            unsigned char* decoded_raw = nullptr;
            unsigned w = 0;
            unsigned h = 0;
            const unsigned err = lodepng_decode32(&decoded_raw, &w, &h, png_data, png_len);
            heap_caps_free(png_data);
            lv_draw_buf_t* decoded = reinterpret_cast<lv_draw_buf_t*>(decoded_raw);
            if (err != 0 || decoded == nullptr || decoded->data == nullptr || w == 0 || h == 0) {
                ESP_LOGW(TAG, "PNG decode failed for %s: err=%u (%s), decoded=%p data=%p wh=%ux%u free=%u psram=%u",
                         image_path.c_str(), err, lodepng_error_text(err), decoded,
                         decoded ? decoded->data : nullptr, static_cast<unsigned>(w), static_cast<unsigned>(h),
                         static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                         static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
                if (decoded != nullptr) {
                    lv_draw_buf_destroy(decoded);
                }
                return false;
            }
            src_w = static_cast<size_t>(w);
            src_h = static_cast<size_t>(h);
            src_stride = decoded->header.stride ? decoded->header.stride : src_w * 4;
            ScaleContainArgb8888ToRgb565(decoded->data, src_w, src_h, src_stride,
                                         picture_image_data_[slot], dst_w, dst_h);
            lv_draw_buf_destroy(decoded);
        } else {
            LogUnsupportedImageSignature(image_path, png_data, png_len);
            heap_caps_free(png_data);
            return false;
        }
#else
        ESP_LOGW(TAG, "PNG decode unavailable (LV_USE_LODEPNG=0): %s", image_path.c_str());
        return false;
#endif
    } else {
        uint8_t* image_data = nullptr;
        size_t image_len = 0;
        if (!ReadWholeFilePsram(image_path, &image_data, &image_len)) {
            return false;
        }
        const esp_err_t ret = jpeg_to_rgb565_frame(image_data, image_len, picture_image_data_[slot],
                                                   dst_w, dst_h, dst_w * 2, false, &src_w, &src_h);
        heap_caps_free(image_data);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Decode failed for %s: %s", image_path.c_str(), esp_err_to_name(ret));
            return false;
        }
    }

    picture_image_dscs_[slot].header.magic = C_ARRAY_HEADER_MAGIC;
    picture_image_dscs_[slot].header.cf = GFX_COLOR_FORMAT_RGB565;
    picture_image_dscs_[slot].header.flags = 0;
    picture_image_dscs_[slot].header.w = static_cast<uint16_t>(dst_w);
    picture_image_dscs_[slot].header.h = static_cast<uint16_t>(dst_h);
    picture_image_dscs_[slot].header.stride = static_cast<uint16_t>(dst_w * 2);
    picture_image_dscs_[slot].header.reserved = 0;
    picture_image_dscs_[slot].data_size = static_cast<uint32_t>(picture_image_data_size_[slot]);
    picture_image_dscs_[slot].data = picture_image_data_[slot];
    picture_image_dscs_[slot].reserved = nullptr;
    picture_image_dscs_[slot].reserved_2 = nullptr;

    ESP_LOGI(TAG, "Loaded SD picture: %s (%ux%u -> %ux%u)", image_path.c_str(),
             static_cast<unsigned>(src_w), static_cast<unsigned>(src_h),
             static_cast<unsigned>(dst_w), static_cast<unsigned>(dst_h));
    return true;
}

bool EmoteDisplay::ShowPictureAt(size_t index)
{
    if (picture_files_.empty() && !RefreshSdPictureList()) {
        return false;
    }

    const size_t total = picture_files_.size();
    if (total == 0) {
        return false;
    }
    size_t loaded_index = index % total;
    bool loaded = false;
    for (size_t attempt = 0; attempt < total; ++attempt) {
        const size_t try_index = (index + attempt) % total;
        if (LoadSdPictureAt(try_index, picture_active_slot_)) {
            loaded_index = try_index;
            loaded = true;
            break;
        }
        ESP_LOGW(TAG, "Skip failed picture on open, try next: %u/%u",
                 static_cast<unsigned>(attempt + 1), static_cast<unsigned>(total));
    }
    if (!loaded) {
        return false;
    }
    picture_index_ = loaded_index;

    if (emote_lock(emote_handle_) != ESP_OK) {
        return false;
    }
    BuildPictureUi();
    if (picture_imgs_[picture_active_slot_] == nullptr) {
        emote_unlock(emote_handle_);
        return false;
    }
    picture_load_failed_ = false;
    gfx_img_set_src(picture_imgs_[picture_active_slot_], &picture_image_dscs_[picture_active_slot_]);
    gfx_obj_set_pos(picture_imgs_[picture_active_slot_], 0, 0);
    gfx_obj_set_visible(picture_imgs_[picture_active_slot_], true);
    gfx_obj_set_visible(picture_imgs_[1 - picture_active_slot_], false);
    RefreshPictureInfoUi();
    emote_notify_all_refresh(emote_handle_);
    emote_unlock(emote_handle_);
    return true;
}

void EmoteDisplay::ShowPictureLoadFailedUi()
{
    if (emote_handle_ == nullptr || emote_lock(emote_handle_) != ESP_OK) {
        return;
    }

    BuildPictureUi();
    picture_load_failed_ = true;
    picture_info_visible_ = true;
    for (auto* image : picture_imgs_) {
        if (image != nullptr) {
            gfx_obj_set_visible(image, false);
        }
    }
    if (picture_back_label_) {
        gfx_label_set_text(picture_back_label_, Lang::Strings::UI_BACK);
        gfx_obj_set_visible(picture_back_label_, true);
    }
    if (picture_name_label_) {
        gfx_label_set_long_mode(picture_name_label_, GFX_LABEL_LONG_CLIP);
        gfx_label_set_text(picture_name_label_, Lang::Strings::PICTURE_LOAD_FAIL);
        gfx_obj_align(picture_name_label_, GFX_ALIGN_CENTER, 0, 0);
        gfx_obj_set_visible(picture_name_label_, true);
    }
    if (picture_settings_label_) {
        gfx_label_set_text(picture_settings_label_, "");
        gfx_obj_set_visible(picture_settings_label_, false);
    }
    emote_notify_all_refresh(emote_handle_);
    emote_unlock(emote_handle_);
}

void EmoteDisplay::SetPictureLayerVisible(bool visible)
{
    for (size_t i = 0; i < picture_imgs_.size(); ++i) {
        if (picture_imgs_[i] != nullptr) {
            gfx_obj_set_visible(picture_imgs_[i], visible && i == picture_active_slot_);
            gfx_obj_set_pos(picture_imgs_[i], 0, 0);
        }
    }
    SetPictureInfoVisible(visible && picture_info_visible_);
}

void EmoteDisplay::SetPictureInfoVisible(bool visible)
{
    if (picture_back_label_) gfx_obj_set_visible(picture_back_label_, visible);
    if (picture_name_label_) gfx_obj_set_visible(picture_name_label_, visible);
    if (picture_settings_label_) gfx_obj_set_visible(picture_settings_label_, visible);
}

void EmoteDisplay::RefreshPictureInfoUi()
{
    if (picture_files_.empty()) {
        return;
    }
    if (picture_load_failed_) {
        if (picture_back_label_) {
            gfx_label_set_text(picture_back_label_, Lang::Strings::UI_BACK);
        }
        if (picture_name_label_) {
            gfx_label_set_long_mode(picture_name_label_, GFX_LABEL_LONG_CLIP);
            gfx_label_set_text(picture_name_label_, Lang::Strings::PICTURE_LOAD_FAIL);
            gfx_obj_align(picture_name_label_, GFX_ALIGN_CENTER, 0, 0);
        }
        if (picture_settings_label_) {
            gfx_label_set_text(picture_settings_label_, "");
        }
        return;
    }
    if (picture_name_label_) {
        gfx_label_set_long_mode(picture_name_label_, GFX_LABEL_LONG_SCROLL);
        gfx_obj_align(picture_name_label_, GFX_ALIGN_TOP_MID, 0, kPictureNameY);
    }
    if (picture_back_label_) {
        gfx_label_set_text(picture_back_label_, Lang::Strings::UI_BACK);
    }
    if (picture_name_label_) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "%u/%u  %s",
                      static_cast<unsigned>(picture_index_ + 1),
                      static_cast<unsigned>(picture_files_.size()),
                      BaseName(picture_files_[picture_index_]));
        gfx_label_set_text(picture_name_label_, buf);
    }
    if (picture_settings_label_) {
        char buf[192];
        std::snprintf(buf, sizeof(buf), Lang::Strings::MUSIC_LOOP_FMT,
                      picture_loop_play_ ? Lang::Strings::UI_ON : Lang::Strings::UI_OFF,
                      picture_loop_interval_sec_,
                      picture_random_play_ ? Lang::Strings::UI_RANDOM : Lang::Strings::UI_ORDER);
        gfx_label_set_text(picture_settings_label_, buf);
    }
}

bool EmoteDisplay::StartPictureSwitch(bool next)
{
    if (!picture_page_visible_) {
        return false;
    }
    if (picture_files_.empty() && !RefreshSdPictureList()) {
        return false;
    }
    if (picture_files_.size() <= 1) {
        return true;
    }

    const size_t next_slot = 1 - picture_active_slot_;

    const size_t total = picture_files_.size();
    size_t next_index = picture_index_;
    bool loaded = false;
    for (size_t attempt = 0; attempt < total - 1; ++attempt) {
        next_index = next
            ? (picture_index_ + 1 + attempt) % total
            : (picture_index_ + total - 1 - attempt) % total;
        if (LoadSdPictureAt(next_index, next_slot)) {
            loaded = true;
            break;
        }
        ESP_LOGW(TAG, "Skip failed picture on switch, try next: %u/%u",
                 static_cast<unsigned>(attempt + 1), static_cast<unsigned>(total));
    }
    if (!loaded) {
        return false;
    }

    if (picture_anim_timer_ == nullptr) {
        const esp_timer_create_args_t args = {
            .callback = &EmoteDisplay::OnPictureAnimTick,
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "picture_anim",
            .skip_unhandled_events = true,
        };
        if (esp_timer_create(&args, &picture_anim_timer_) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to create picture animation timer");
            return false;
        }
    } else {
        esp_timer_stop(picture_anim_timer_);
    }

    if (emote_lock(emote_handle_) != ESP_OK) {
        return false;
    }
    BuildPictureUi();
    if (picture_imgs_[picture_active_slot_] == nullptr || picture_imgs_[next_slot] == nullptr) {
        emote_unlock(emote_handle_);
        return false;
    }

    picture_index_ = next_index;
    picture_anim_step_ = 0;
    picture_anim_direction_ = next ? 1 : -1;

    gfx_img_set_src(picture_imgs_[next_slot], &picture_image_dscs_[next_slot]);
    gfx_obj_set_pos(picture_imgs_[picture_active_slot_], 0, 0);
    gfx_obj_set_pos(picture_imgs_[next_slot], picture_anim_direction_ * width_, 0);
    gfx_obj_set_visible(picture_imgs_[picture_active_slot_], true);
    gfx_obj_set_visible(picture_imgs_[next_slot], true);
    emote_notify_all_refresh(emote_handle_);
    emote_unlock(emote_handle_);

    esp_timer_start_periodic(picture_anim_timer_, 16000);
    return true;
}

void EmoteDisplay::OnPictureAnimTick(void* arg)
{
    auto* self = static_cast<EmoteDisplay*>(arg);
    if (self == nullptr || !self->picture_page_visible_ || self->emote_handle_ == nullptr) {
        return;
    }
    if (emote_lock(self->emote_handle_) != ESP_OK) {
        return;
    }

    const size_t old_slot = self->picture_active_slot_;
    const size_t new_slot = 1 - old_slot;
    self->picture_anim_step_++;
    const int step = std::min(self->picture_anim_step_, self->picture_anim_total_steps_);
    const int offset = (self->width_ * step) / self->picture_anim_total_steps_;
    const int dir = self->picture_anim_direction_;

    if (self->picture_imgs_[old_slot] != nullptr) {
        gfx_obj_set_pos(self->picture_imgs_[old_slot], -dir * offset, 0);
    }
    if (self->picture_imgs_[new_slot] != nullptr) {
        gfx_obj_set_pos(self->picture_imgs_[new_slot], dir * (self->width_ - offset), 0);
    }

    if (step >= self->picture_anim_total_steps_) {
        if (self->picture_anim_timer_ != nullptr) {
            esp_timer_stop(self->picture_anim_timer_);
        }
        if (self->picture_imgs_[old_slot] != nullptr) {
            gfx_obj_set_visible(self->picture_imgs_[old_slot], false);
        }
        if (self->picture_imgs_[new_slot] != nullptr) {
            gfx_obj_set_pos(self->picture_imgs_[new_slot], 0, 0);
            gfx_obj_set_visible(self->picture_imgs_[new_slot], true);
        }
        self->picture_active_slot_ = new_slot;
        self->RefreshPictureInfoUi();
    }

    emote_notify_all_refresh(self->emote_handle_);
    emote_unlock(self->emote_handle_);
}

void EmoteDisplay::OnPictureLoopTick(void* arg)
{
    auto* self = static_cast<EmoteDisplay*>(arg);
    if (self == nullptr || !self->picture_page_visible_ || !self->picture_loop_play_ ||
        self->ring_menu_visible_) {
        return;
    }
    if (self->picture_files_.size() <= 1) {
        return;
    }
    if (self->picture_random_play_) {
        size_t next_index = static_cast<size_t>(esp_random() % self->picture_files_.size());
        if (next_index == self->picture_index_) {
            next_index = (next_index + 1) % self->picture_files_.size();
        }
        const size_t next_slot = 1 - self->picture_active_slot_;
        if (!self->LoadSdPictureAt(next_index, next_slot)) {
            return;
        }
        if (self->picture_anim_timer_ == nullptr) {
            const esp_timer_create_args_t args = {
                .callback = &EmoteDisplay::OnPictureAnimTick,
                .arg = self,
                .dispatch_method = ESP_TIMER_TASK,
                .name = "picture_anim",
                .skip_unhandled_events = true,
            };
            if (esp_timer_create(&args, &self->picture_anim_timer_) != ESP_OK) {
                ESP_LOGE(TAG, "Failed to create picture animation timer");
                return;
            }
        } else {
            esp_timer_stop(self->picture_anim_timer_);
        }
        if (emote_lock(self->emote_handle_) != ESP_OK) {
            return;
        }
        self->picture_index_ = next_index;
        self->picture_anim_step_ = 0;
        self->picture_anim_direction_ = 1;
        gfx_img_set_src(self->picture_imgs_[next_slot], &self->picture_image_dscs_[next_slot]);
        gfx_obj_set_pos(self->picture_imgs_[self->picture_active_slot_], 0, 0);
        gfx_obj_set_pos(self->picture_imgs_[next_slot], self->width_, 0);
        gfx_obj_set_visible(self->picture_imgs_[self->picture_active_slot_], true);
        gfx_obj_set_visible(self->picture_imgs_[next_slot], true);
        emote_notify_all_refresh(self->emote_handle_);
        emote_unlock(self->emote_handle_);
        if (self->picture_anim_timer_ != nullptr) {
            esp_timer_start_periodic(self->picture_anim_timer_, 16000);
        }
        return;
    }
    self->StartPictureSwitch(true);
}

void EmoteDisplay::ShowPicturePage(bool show)
{
    if (show) {
        if (music_page_visible_) {
            ShowMusicPage(false);
        }
        if (clock_page_visible_) {
            ShowClockPage(false);
        }
        if (settings_page_visible_) {
            ShowSettingsPage(false);
        }

        if (!RefreshSdPictureList()) {
            ESP_LOGW(TAG, "No supported image on SD: schedule return to ring menu");
            // Do NOT attempt to take emote_lock here; this function may be called from within
            // other UI paths that already hold the gfx/emote mutex. Always schedule.
            Application::GetInstance().Schedule([this]() {
                ESP_LOGW(TAG, "No supported image on SD: show ring menu now");
                ForceShowRingMenuNow();
                const char* msg = TF_IsSdCardMounted() ? Lang::Strings::PICTURE_NO_SD
                                                       : Lang::Strings::PICTURE_NO_TF;
                ShowNotification(msg, 2000);
            });
            return;
        }
    }

    if (!emote_handle_) {
        return;
    }
    if (emote_lock(emote_handle_) != ESP_OK) {
        return;
    }

    BuildPictureUi();
    if (picture_imgs_[picture_active_slot_] == nullptr) {
        emote_unlock(emote_handle_);
        return;
    }

    picture_page_visible_ = show;
    if (show) {
        home_chat_visible_ = false;
        ClearDefaultEmoteUiTransientText();
        SetDefaultEmoteUiVisible(false);
        if (ring_menu_visible_) {
            HideRingMenuImmediateUnderLock();
        }
        if (picture_loop_timer_ == nullptr) {
            const esp_timer_create_args_t args = {
                .callback = &EmoteDisplay::OnPictureLoopTick,
                .arg = this,
                .dispatch_method = ESP_TIMER_TASK,
                .name = "picture_loop",
                .skip_unhandled_events = true,
            };
            if (esp_timer_create(&args, &picture_loop_timer_) != ESP_OK) {
                ESP_LOGE(TAG, "Failed to create picture loop timer");
            }
        }
        emote_unlock(emote_handle_);
        if (!ShowPictureAt(picture_index_)) {
            ShowPictureLoadFailedUi();
            return;
        }
        if (picture_loop_timer_ != nullptr && picture_loop_play_) {
            esp_timer_stop(picture_loop_timer_);
            esp_timer_start_periodic(picture_loop_timer_,
                                     static_cast<uint64_t>(picture_loop_interval_sec_) * 1000000ULL);
        }
        if (emote_lock(emote_handle_) != ESP_OK) {
            return;
        }
    } else {
        if (picture_anim_timer_ != nullptr) {
            esp_timer_stop(picture_anim_timer_);
        }
        if (picture_loop_timer_ != nullptr) {
            esp_timer_stop(picture_loop_timer_);
        }
        picture_info_visible_ = false;
        picture_load_failed_ = false;
        for (size_t i = 0; i < picture_image_data_.size(); ++i) {
            if (picture_image_data_[i] != nullptr) {
                heap_caps_free(picture_image_data_[i]);
                picture_image_data_[i] = nullptr;
            }
            picture_image_data_size_[i] = 0;
            picture_image_dscs_[i].data = nullptr;
            picture_image_dscs_[i].data_size = 0;
        }
        SetDefaultEmoteUiVisible(true);
        ClearDefaultEmoteUiTransientText();
        if (picture_back_label_) gfx_label_set_text(picture_back_label_, "");
        if (picture_name_label_) {
            gfx_label_set_long_mode(picture_name_label_, GFX_LABEL_LONG_SCROLL);
            gfx_obj_align(picture_name_label_, GFX_ALIGN_TOP_MID, 0, kPictureNameY);
            gfx_label_set_text(picture_name_label_, "");
        }
        if (picture_settings_label_) gfx_label_set_text(picture_settings_label_, "");
    }
    SetPictureLayerVisible(show);
    emote_notify_all_refresh(emote_handle_);
    emote_unlock(emote_handle_);
}

bool EmoteDisplay::HandlePictureTouchRelease(int sdx, int sdy, int sx, int sy, int ex, int ey)
{
    if (!picture_page_visible_) {
        return false;
    }

    const int adx = sdx >= 0 ? sdx : -sdx;
    const int ady = sdy >= 0 ? sdy : -sdy;
    if (adx >= kPictureSwipePx && adx > ady) {
        if (picture_load_failed_) {
            return true;
        }
        return StartPictureSwitch(sdx < 0);
    }

    if (adx <= kPictureTapMovePx && ady <= kPictureTapMovePx) {
        const int tx = (ex >= 0) ? ex : sx;
        const int ty = (ey >= 0) ? ey : sy;
        if (tx < 0 || ty < 0) {
            return true;
        }

        if (picture_load_failed_) {
            const int back_cy = kPictureBackY + kPictureLabelH / 2;
            if (HitRect(tx, ty, width_ / 2, back_cy, width_ - 20, kPictureLabelH)) {
                ReturnToMainMenu();
            }
            return true;
        }

        if (picture_info_visible_) {
            const int back_cy = kPictureBackY + kPictureLabelH / 2;
            const int settings_cy = kPictureSettingsY + kPictureLabelH / 2;
            constexpr int kSidePad = 8;
            const int seg_w = std::max(1, (width_ - 2 * kSidePad) / 3);

            if (HitRect(tx, ty, width_ / 2, back_cy, width_ - 20, kPictureLabelH)) {
                ReturnToMainMenu();
                return true;
            }
            if (HitRect(tx, ty, kSidePad + seg_w / 2, settings_cy, seg_w - 4, kPictureLabelH)) {
                picture_loop_play_ = !picture_loop_play_;
                if (picture_loop_timer_ != nullptr) {
                    esp_timer_stop(picture_loop_timer_);
                    if (picture_loop_play_) {
                        esp_timer_start_periodic(picture_loop_timer_,
                                                 static_cast<uint64_t>(picture_loop_interval_sec_) * 1000000ULL);
                    }
                }
            } else if (HitRect(tx, ty, kSidePad + seg_w + seg_w / 2, settings_cy, seg_w - 4, kPictureLabelH)) {
                if (picture_loop_interval_sec_ == 3) {
                    picture_loop_interval_sec_ = 5;
                } else if (picture_loop_interval_sec_ == 5) {
                    picture_loop_interval_sec_ = 10;
                } else if (picture_loop_interval_sec_ == 10) {
                    picture_loop_interval_sec_ = 30;
                } else {
                    picture_loop_interval_sec_ = 3;
                }
                if (picture_loop_timer_ != nullptr && picture_loop_play_) {
                    esp_timer_stop(picture_loop_timer_);
                    esp_timer_start_periodic(picture_loop_timer_,
                                             static_cast<uint64_t>(picture_loop_interval_sec_) * 1000000ULL);
                }
            } else if (HitRect(tx, ty, kSidePad + 2 * seg_w + seg_w / 2, settings_cy, seg_w - 4,
                               kPictureLabelH)) {
                picture_random_play_ = !picture_random_play_;
            } else {
                picture_info_visible_ = false;
            }
        } else {
            picture_info_visible_ = true;
        }

        if (emote_lock(emote_handle_) == ESP_OK) {
            RefreshPictureInfoUi();
            SetPictureInfoVisible(picture_info_visible_);
            emote_notify_all_refresh(emote_handle_);
            emote_unlock(emote_handle_);
        }
        return true;
    }
    return true;
}

} // namespace emote
