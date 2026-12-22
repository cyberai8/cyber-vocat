#include "brookesia_subpages.h"

#include "brookesia_display.h"
#include "brookesia_page_common.h"

#include "application.h"
#include "assets/lang_config.h"
#include "bmp_to_frame.h"
#include "jpg/jpeg_to_image.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <limits>
#include <strings.h>
#include <sys/stat.h>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_random.h>

#include "draw/lv_draw_buf.h"
#include "draw/sw/lv_draw_sw_utils.h"

#define LODEPNG_NO_COMPILE_CPP
#define LODEPNG_NO_COMPILE_DISK
#define LODEPNG_NO_COMPILE_ALLOCATORS
#include "libs/lodepng/lodepng.h"

namespace vocat {

using namespace brookesia_ui;

namespace {
constexpr const char* TAG = "BrookesiaPicture";
constexpr unsigned kLodepngErrAlloc = 83;
constexpr const char* kDirs[] = {"/sdcard/picture", "/sdcard/pictures", "/sdcard/images", "/sdcard/DCIM",
                                 "/sdcard/pic", "/sdcard"};
constexpr int kDirScanDepth[] = {2, 2, 2, 2, 2, 1};
constexpr size_t kMaxPictureFiles = 64;
constexpr size_t kPictureDecodeReserveBytes = 128 * 1024;
constexpr size_t kPictureHeaderReadBytes = 64 * 1024;
constexpr size_t kPicturePngHardMaxPixels = 1920 * 1080;
constexpr size_t kPictureJpegHardMaxPixels = 24 * 1000 * 1000;
constexpr size_t kPictureMinAutoInternalLargestBytes = 64 * 1024;
constexpr size_t kPictureMinAutoPsramLargestBytes = 2 * 1024 * 1024;
constexpr bool kPictureForceRgb565Swap = false;
constexpr int kPictureLabelH = 40;
constexpr int kPictureBackY = 10;
constexpr int kPictureNameY = kPictureBackY + kPictureLabelH;
constexpr int kPictureSettingsY = kPictureNameY + kPictureLabelH;

enum class ImageKind {
    kUnknown,
    kJpeg,
    kPng,
    kBmp,
};

ImageKind DetectImageKind(const uint8_t* data, size_t len);

enum class PictureUiOp : uint8_t {
    kApplyFrame,
    kShowBack,
    kReleaseFrameBuf,
};

struct PictureUiAsyncCtx {
    BrookesiaSubPages* self = nullptr;
    PictureUiOp op = PictureUiOp::kApplyFrame;
    bool show_back = false;
    uint8_t ready_slot = 0;
    uint32_t generation = 0;
};

struct PictureDecodeAsyncCtx {
    BrookesiaSubPages* self = nullptr;
    size_t index = 0;
    uint32_t generation = 0;
    uint8_t* file_data = nullptr;
    size_t file_len = 0;
};

struct PictureHeaderInfo {
    ImageKind kind = ImageKind::kUnknown;
    size_t width = 0;
    size_t height = 0;
    size_t file_len = 0;
    bool size_known = false;
};

uint16_t ReadBe16(const uint8_t* p)
{
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t ReadBe32(const uint8_t* p)
{
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

uint32_t ReadLe32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

bool MulOverflow(size_t a, size_t b, size_t* out)
{
    if (out == nullptr) {
        return true;
    }
    if (a != 0 && b > std::numeric_limits<size_t>::max() / a) {
        return true;
    }
    *out = a * b;
    return false;
}

bool AddOverflow(size_t a, size_t b, size_t* out)
{
    if (out == nullptr) {
        return true;
    }
    if (b > std::numeric_limits<size_t>::max() - a) {
        return true;
    }
    *out = a + b;
    return false;
}

void CalcContainSize(size_t src_w, size_t src_h, size_t dst_w, size_t dst_h, size_t* fit_w, size_t* fit_h)
{
    *fit_w = dst_w;
    uint64_t h = (static_cast<uint64_t>(src_h) * dst_w) / std::max<size_t>(1, src_w);
    if (h > dst_h) {
        *fit_h = dst_h;
        uint64_t w = (static_cast<uint64_t>(src_w) * dst_h) / std::max<size_t>(1, src_h);
        *fit_w = static_cast<size_t>(std::min<uint64_t>(dst_w, std::max<uint64_t>(1, w)));
    } else {
        *fit_h = static_cast<size_t>(std::min<uint64_t>(dst_h, std::max<uint64_t>(1, h)));
    }
}

int ChooseJpegScaleDenom(size_t src_w, size_t src_h, size_t fit_w, size_t fit_h)
{
    if (src_w / 8 >= fit_w && src_h / 8 >= fit_h) {
        return 8;
    }
    if (src_w / 4 >= fit_w && src_h / 4 >= fit_h) {
        return 4;
    }
    if (src_w / 2 >= fit_w && src_h / 2 >= fit_h) {
        return 2;
    }
    return 1;
}

size_t DivCeil(size_t value, size_t denom)
{
    return (value + denom - 1) / denom;
}

bool ParsePngHeader(const uint8_t* data, size_t len, PictureHeaderInfo* info)
{
    if (data == nullptr || len < 24 || info == nullptr || DetectImageKind(data, len) != ImageKind::kPng ||
        std::memcmp(data + 12, "IHDR", 4) != 0) {
        return false;
    }
    info->kind = ImageKind::kPng;
    info->width = ReadBe32(data + 16);
    info->height = ReadBe32(data + 20);
    info->size_known = info->width != 0 && info->height != 0;
    return info->size_known;
}

bool ParseBmpHeader(const uint8_t* data, size_t len, PictureHeaderInfo* info)
{
    if (data == nullptr || len < 26 || info == nullptr || DetectImageKind(data, len) != ImageKind::kBmp) {
        return false;
    }
    info->kind = ImageKind::kBmp;
    info->width = ReadLe32(data + 18);
    const uint32_t raw_h = ReadLe32(data + 22);
    info->height = (raw_h & 0x80000000U) ? static_cast<size_t>(~raw_h + 1U) : raw_h;
    info->size_known = info->width != 0 && info->height != 0;
    return info->size_known;
}

bool ParseJpegHeader(const uint8_t* data, size_t len, PictureHeaderInfo* info)
{
    if (data == nullptr || len < 4 || info == nullptr || DetectImageKind(data, len) != ImageKind::kJpeg) {
        return false;
    }
    info->kind = ImageKind::kJpeg;
    size_t p = 2;
    while (p + 4 <= len) {
        if (data[p] != 0xFF) {
            ++p;
            continue;
        }
        uint8_t marker = data[p + 1];
        while (marker == 0xFF && p + 2 < len) {
            ++p;
            marker = data[p + 1];
        }
        if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
            p += 2;
            continue;
        }
        if (marker == 0xD9 || marker == 0xDA) {
            break;
        }
        const size_t seg_len = ReadBe16(data + p + 2);
        if (seg_len < 2 || p + 2 + seg_len > len) {
            break;
        }
        const bool is_sof = (marker >= 0xC0 && marker <= 0xCF) && marker != 0xC4 &&
                            marker != 0xC8 && marker != 0xCC;
        if (is_sof && seg_len >= 7) {
            info->height = ReadBe16(data + p + 5);
            info->width = ReadBe16(data + p + 7);
            info->size_known = info->width != 0 && info->height != 0;
            return info->size_known;
        }
        p += 2 + seg_len;
    }
    return false;
}

bool ReadPictureHeaderInfo(const std::string& path, PictureHeaderInfo* info)
{
    if (info == nullptr) {
        return false;
    }
    *info = PictureHeaderInfo{};
    struct stat st = {};
    if (stat(path.c_str(), &st) != 0 || st.st_size <= 0) {
        return false;
    }
    info->file_len = static_cast<size_t>(st.st_size);

    FILE* fp = fopen(path.c_str(), "rb");
    if (fp == nullptr) {
        return false;
    }
    const size_t read_cap = std::min(info->file_len, kPictureHeaderReadBytes);
    uint8_t* header = static_cast<uint8_t*>(heap_caps_malloc(read_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (header == nullptr) {
        header = static_cast<uint8_t*>(heap_caps_malloc(read_cap, MALLOC_CAP_8BIT));
    }
    if (header == nullptr) {
        fclose(fp);
        return false;
    }
    const size_t got = fread(header, 1, read_cap, fp);
    fclose(fp);
    if (got < 8) {
        heap_caps_free(header);
        return false;
    }

    info->kind = DetectImageKind(header, got);
    if (info->kind == ImageKind::kPng) {
        ParsePngHeader(header, got, info);
    } else if (info->kind == ImageKind::kJpeg) {
        ParseJpegHeader(header, got, info);
    } else if (info->kind == ImageKind::kBmp) {
        ParseBmpHeader(header, got, info);
    }
    heap_caps_free(header);
    return info->kind != ImageKind::kUnknown;
}

bool EstimatePictureDecodePeakBytes(const PictureHeaderInfo& info, size_t frame_bytes,
                                    size_t dst_w, size_t dst_h, size_t* out_peak)
{
    if (out_peak == nullptr) {
        return false;
    }
    size_t peak = 0;
    if (AddOverflow(info.file_len, frame_bytes, &peak)) {
        return false;
    }
    if (info.kind == ImageKind::kPng && info.size_known) {
        size_t pixels = 0;
        size_t rgba = 0;
        if (MulOverflow(info.width, info.height, &pixels) || MulOverflow(pixels, 4, &rgba) ||
            AddOverflow(peak, rgba, &peak) || AddOverflow(peak, info.file_len, &peak)) {
            return false;
        }
    } else if (info.kind == ImageKind::kJpeg && info.size_known) {
        size_t fit_w = 1;
        size_t fit_h = 1;
        CalcContainSize(info.width, info.height, dst_w, dst_h, &fit_w, &fit_h);
        const size_t denom = static_cast<size_t>(ChooseJpegScaleDenom(info.width, info.height, fit_w, fit_h));
        size_t tmp_pixels = 0;
        size_t tmp_bytes = 0;
        if (MulOverflow(DivCeil(info.width, denom), DivCeil(info.height, denom), &tmp_pixels) ||
            MulOverflow(tmp_pixels, 3, &tmp_bytes) || AddOverflow(peak, tmp_bytes, &peak)) {
            return false;
        }
    }
    *out_peak = peak;
    return true;
}

bool ShouldSkipPictureByHeader(const std::string& path, const PictureHeaderInfo& info,
                               size_t frame_bytes, size_t dst_w, size_t dst_h, bool* out_memory_error)
{
    if (out_memory_error != nullptr) {
        *out_memory_error = false;
    }
    if (!info.size_known) {
        return false;
    }

    size_t pixels = 0;
    if (MulOverflow(info.width, info.height, &pixels)) {
        if (out_memory_error != nullptr) {
            *out_memory_error = true;
        }
        ESP_LOGW(TAG, "Skip oversized picture %s: invalid geometry %ux%u", path.c_str(),
                 static_cast<unsigned>(info.width), static_cast<unsigned>(info.height));
        return true;
    }

    if (info.kind == ImageKind::kPng && pixels > kPicturePngHardMaxPixels) {
        if (out_memory_error != nullptr) {
            *out_memory_error = true;
        }
        ESP_LOGW(TAG, "Skip oversized PNG %s: %ux%u > 1920x1080 pixels", path.c_str(),
                 static_cast<unsigned>(info.width), static_cast<unsigned>(info.height));
        return true;
    }
    if (info.kind == ImageKind::kJpeg && pixels > kPictureJpegHardMaxPixels) {
        if (out_memory_error != nullptr) {
            *out_memory_error = true;
        }
        ESP_LOGW(TAG, "Skip oversized JPEG %s: %ux%u", path.c_str(),
                 static_cast<unsigned>(info.width), static_cast<unsigned>(info.height));
        return true;
    }

    size_t peak_bytes = 0;
    if (!EstimatePictureDecodePeakBytes(info, frame_bytes, dst_w, dst_h, &peak_bytes)) {
        if (out_memory_error != nullptr) {
            *out_memory_error = true;
        }
        ESP_LOGW(TAG, "Skip picture %s: decode peak overflow", path.c_str());
        return true;
    }

    const size_t psram_largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (psram_largest < peak_bytes + kPictureDecodeReserveBytes) {
        if (out_memory_error != nullptr) {
            *out_memory_error = true;
        }
        ESP_LOGW(TAG, "Skip picture before full read %s: %ux%u peak~%u largest=%u",
                 path.c_str(), static_cast<unsigned>(info.width), static_cast<unsigned>(info.height),
                 static_cast<unsigned>(peak_bytes + kPictureDecodeReserveBytes),
                 static_cast<unsigned>(psram_largest));
        return true;
    }
    return false;
}

bool ShouldDeferPictureAutoLoad()
{
    const DeviceState state = Application::GetInstance().GetDeviceState();
    if (state == kDeviceStateConnecting || state == kDeviceStateListening || state == kDeviceStateSpeaking) {
        return true;
    }
    const size_t internal_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t psram_largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return internal_largest < kPictureMinAutoInternalLargestBytes ||
           psram_largest < kPictureMinAutoPsramLargestBytes;
}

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

extern "C" void* lodepng_malloc(size_t size)
{
    /* PNG decode buffers are large — never fragment internal SRAM. */
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

extern "C" void* lodepng_realloc(void* ptr, size_t new_size)
{
    return heap_caps_realloc(ptr, new_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

extern "C" void lodepng_free(void* ptr)
{
    heap_caps_free(ptr);
}

bool IsImageExt(const char* name)
{
    const char* dot = strrchr(name, '.');
    if (dot == nullptr) {
        return false;
    }
    return strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0 ||
           strcasecmp(dot, ".png") == 0 || strcasecmp(dot, ".bmp") == 0;
}

void CollectImagesInDir(const char* dir, int depth, std::vector<std::string>& out)
{
    if (depth <= 0 || out.size() >= kMaxPictureFiles) {
        return;
    }
    DIR* d = opendir(dir);
    if (d == nullptr) {
        ESP_LOGD(TAG, "Skip scan %s: opendir failed", dir);
        return;
    }
    struct dirent* ent;
    while ((ent = readdir(d)) != nullptr) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        char path[320];
        std::snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
        struct stat st;
        if (stat(path, &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            CollectImagesInDir(path, depth - 1, out);
        } else if (IsImageExt(ent->d_name)) {
            out.push_back(path);
            if (out.size() >= kMaxPictureFiles) {
                break;
            }
        }
    }
    closedir(d);
}

const char* BaseName(const std::string& path)
{
    const size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? path.c_str() : path.c_str() + slash + 1;
}

bool IsPngPath(const std::string& path)
{
    const size_t dot = path.find_last_of('.');
    if (dot == std::string::npos) {
        return false;
    }
    std::string ext = path.substr(dot);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return ext == ".png";
}

bool IsBmpPath(const std::string& path)
{
    const size_t dot = path.find_last_of('.');
    if (dot == std::string::npos) {
        return false;
    }
    std::string ext = path.substr(dot);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return ext == ".bmp";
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
        return false;
    }

    FILE* fp = fopen(path.c_str(), "rb");
    if (fp == nullptr) {
        return false;
    }

    const size_t len = static_cast<size_t>(st.st_size);
    uint8_t* buf = static_cast<uint8_t*>(heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (buf == nullptr) {
        fclose(fp);
        ESP_LOGW(TAG, "File buffer alloc failed for %s (%u bytes)", path.c_str(), static_cast<unsigned>(len));
        return false;
    }

    const size_t read_len = fread(buf, 1, len, fp);
    fclose(fp);
    if (read_len != len) {
        heap_caps_free(buf);
        return false;
    }

    *out_buf = buf;
    *out_len = len;
    return true;
}

void ScaleContainArgb8888ToRgb565(const uint8_t* src, size_t src_w, size_t src_h, size_t src_stride, uint8_t* dst,
                                  size_t dst_w, size_t dst_h, size_t dst_stride)
{
    std::memset(dst, 0, dst_stride * dst_h);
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

    const size_t dst_stride_px = dst_stride / 2;
    uint16_t* dst_px = reinterpret_cast<uint16_t*>(dst);
    for (size_t y = 0; y < fit_h; ++y) {
        const size_t sy = std::min(src_h - 1, (y * src_h) / fit_h);
        const uint8_t* src_row = src + sy * src_stride;
        uint16_t* dst_row = dst_px + (y0 + y) * dst_stride_px + x0;
        for (size_t x = 0; x < fit_w; ++x) {
            const size_t sx = std::min(src_w - 1, (x * src_w) / fit_w);
            const uint8_t* px = src_row + sx * 4;
            /* lodepng LCT_RGBA byte order: R,G,B,A. Native LVGL RGB565 (no swap;
             * the esp_lvgl_adapter flush performs the panel byte swap). */
            const uint16_t rgb565 =
                static_cast<uint16_t>(((px[0] & 0xF8) << 8) | ((px[1] & 0xFC) << 3) | (px[2] >> 3));
            dst_row[x] = rgb565;
        }
    }
}

bool DecodeJpegToFrame(const uint8_t* file_data, size_t file_len, uint8_t* dst, size_t dst_w, size_t dst_h,
                       size_t dst_stride, const std::string& path)
{
    size_t src_w = 0;
    size_t src_h = 0;
    const esp_err_t ret = jpeg_to_rgb565_frame(file_data, file_len, dst, dst_w, dst_h, dst_stride,
                                               false, &src_w, &src_h);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "JPEG decode failed for %s: %s", path.c_str(), esp_err_to_name(ret));
        return false;
    }
    ESP_LOGI(TAG, "JPEG decoded for frame: %s (%ux%u -> %ux%u)", path.c_str(),
             static_cast<unsigned>(src_w), static_cast<unsigned>(src_h),
             static_cast<unsigned>(dst_w), static_cast<unsigned>(dst_h));
    return true;
}

bool DecodePngToFrame(const uint8_t* file_data, size_t file_len, uint8_t* dst, size_t dst_w, size_t dst_h,
                      size_t dst_stride, const std::string& path, bool* out_memory_error)
{
#if LV_USE_LODEPNG
    if (out_memory_error != nullptr) {
        *out_memory_error = false;
    }
    const ImageKind image_kind = DetectImageKind(file_data, file_len);
    if (image_kind == ImageKind::kJpeg) {
        ESP_LOGW(TAG, "Image extension mismatch, decoding JPEG data from PNG path: %s", path.c_str());
        return DecodeJpegToFrame(file_data, file_len, dst, dst_w, dst_h, dst_stride, path);
    }
    if (image_kind != ImageKind::kPng) {
        ESP_LOGW(TAG, "Unsupported image signature for %s", path.c_str());
        return false;
    }

    /* NOTE: This LVGL-integrated lodepng returns an lv_draw_buf_t* (ARGB8888),
     * NOT a raw pixel buffer. Pixels live in decoded->data; free via
     * lv_draw_buf_destroy. (Same convention as emote_picture_page.cc.) */
    unsigned char* decoded_raw = nullptr;
    unsigned src_w = 0;
    unsigned src_h = 0;
    const unsigned err = lodepng_decode32(&decoded_raw, &src_w, &src_h, file_data, file_len);
    lv_draw_buf_t* decoded = reinterpret_cast<lv_draw_buf_t*>(decoded_raw);
    if (err != 0 || decoded == nullptr || decoded->data == nullptr || src_w == 0 || src_h == 0) {
        if (err == kLodepngErrAlloc && out_memory_error != nullptr) {
            *out_memory_error = true;
        }
        ESP_LOGW(TAG, "PNG decode failed for %s: %u (%s), free=%u psram=%u largest=%u",
                 path.c_str(), err, lodepng_error_text(err),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)),
                 static_cast<unsigned>(
                     heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
        if (decoded != nullptr) {
            lv_draw_buf_destroy(decoded);
        }
        return false;
    }
    const size_t src_stride = decoded->header.stride != 0 ? decoded->header.stride
                                                          : static_cast<size_t>(src_w) * 4;
    ScaleContainArgb8888ToRgb565(decoded->data, src_w, src_h, src_stride, dst, dst_w, dst_h, dst_stride);
    lv_draw_buf_destroy(decoded);
    return true;
#else
    ESP_LOGW(TAG, "PNG decode unavailable for %s", path.c_str());
    return false;
#endif
}
}  // namespace

void BrookesiaSubPages::EnsurePictureFrameSlot(uint8_t slot)
{
    if (slot >= kPictureFrameSlots) {
        return;
    }
    const size_t dst_w = static_cast<size_t>(std::max(1, width_));
    const size_t dst_h = static_cast<size_t>(std::max(1, height_));
    const uint32_t stride = static_cast<uint32_t>(dst_w * 2);
    const size_t need = static_cast<size_t>(stride) * dst_h;
    if (picture_frame_bufs_[slot] != nullptr && picture_frame_size_ == need && picture_frame_stride_ == stride) {
        return;
    }
    if (picture_frame_size_ != need && picture_frame_size_ != 0) {
        FreePictureFrameMemory();
    }
    picture_frame_bufs_[slot] = static_cast<uint8_t*>(
        heap_caps_aligned_alloc(64, need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (picture_frame_bufs_[slot] == nullptr) {
        ESP_LOGW(TAG, "Picture frame alloc failed slot %u: %ux%u (%u bytes)", static_cast<unsigned>(slot),
                 static_cast<unsigned>(dst_w), static_cast<unsigned>(dst_h), static_cast<unsigned>(need));
        return;
    }
    picture_frame_size_ = need;
    picture_frame_stride_ = stride;
    std::memset(picture_frame_bufs_[slot], 0, need);
    std::memset(&picture_dscs_[slot], 0, sizeof(picture_dscs_[slot]));
    std::memset(&picture_sync_bufs_[slot], 0, sizeof(picture_sync_bufs_[slot]));
    if (lv_draw_buf_init(&picture_sync_bufs_[slot], static_cast<uint32_t>(dst_w), static_cast<uint32_t>(dst_h),
                         LV_COLOR_FORMAT_RGB565, stride, picture_frame_bufs_[slot],
                         static_cast<uint32_t>(need)) != LV_RESULT_OK) {
        ESP_LOGW(TAG, "Picture sync draw_buf init failed slot %u", static_cast<unsigned>(slot));
    }
}

void BrookesiaSubPages::DetachPictureImageFromUiUnlocked()
{
    if (picture_img_ == nullptr) {
        return;
    }
    lv_image_set_src(picture_img_, nullptr);
    lv_obj_invalidate(picture_img_);
}

void BrookesiaSubPages::FreePictureFrameMemory()
{
    for (uint8_t slot = 0; slot < kPictureFrameSlots; ++slot) {
        if (picture_frame_bufs_[slot] != nullptr) {
            heap_caps_free(picture_frame_bufs_[slot]);
            picture_frame_bufs_[slot] = nullptr;
        }
        std::memset(&picture_dscs_[slot], 0, sizeof(picture_dscs_[slot]));
        std::memset(&picture_sync_bufs_[slot], 0, sizeof(picture_sync_bufs_[slot]));
    }
    picture_frame_size_ = 0;
    picture_frame_stride_ = 0;
    picture_active_slot_ = 0;
}

void BrookesiaSubPages::FreePictureFrameBuf()
{
    DetachPictureImageFromUiUnlocked();
    FreePictureFrameMemory();
}

void BrookesiaSubPages::BuildPictureUi()
{
    if (picture_page_ != nullptr) {
        return;
    }
    picture_page_ = CreatePageRoot(parent_, width_, height_);
    picture_img_ = lv_image_create(picture_page_);
    lv_obj_set_pos(picture_img_, 0, 0);
    lv_obj_set_size(picture_img_, width_, height_);
    lv_image_set_inner_align(picture_img_, LV_IMAGE_ALIGN_COVER);

    picture_back_btn_ = CreateBackButton(picture_page_, Lang::Strings::UI_BACK_MENU, kPictureBackY);
    lv_obj_add_flag(picture_back_btn_, LV_OBJ_FLAG_HIDDEN);
    picture_name_label_ = lv_label_create(picture_page_);
    StyleBodyLabel(picture_name_label_, width_ - 40);
    lv_obj_align(picture_name_label_, LV_ALIGN_TOP_MID, 0, kPictureNameY);
    lv_obj_set_style_bg_color(picture_name_label_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(picture_name_label_, LV_OPA_60, 0);
    lv_obj_set_style_pad_all(picture_name_label_, 6, 0);
    lv_obj_set_style_radius(picture_name_label_, 8, 0);
    lv_obj_add_flag(picture_name_label_, LV_OBJ_FLAG_HIDDEN);

    picture_settings_label_ = lv_label_create(picture_page_);
    StyleBodyLabel(picture_settings_label_, width_ - 20, kColAccent);
    lv_obj_align(picture_settings_label_, LV_ALIGN_TOP_MID, 0, kPictureSettingsY);
    lv_obj_set_style_bg_color(picture_settings_label_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(picture_settings_label_, LV_OPA_60, 0);
    lv_obj_set_style_pad_all(picture_settings_label_, 6, 0);
    lv_obj_set_style_radius(picture_settings_label_, 8, 0);
    lv_obj_add_flag(picture_settings_label_, LV_OBJ_FLAG_HIDDEN);

    picture_info_label_ = lv_label_create(picture_page_);
    StyleBodyLabel(picture_info_label_, width_ - 40, kColTextDim);
    lv_obj_align(picture_info_label_, LV_ALIGN_BOTTOM_MID, 0, -48);
    lv_obj_add_flag(picture_info_label_, LV_OBJ_FLAG_HIDDEN);

    const esp_timer_create_args_t args = {
        .callback = &BrookesiaSubPages::OnPictureLoopTick,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "pic_loop",
        .skip_unhandled_events = true,
    };
    esp_timer_create(&args, &picture_loop_timer_);
}

void BrookesiaSubPages::RunPictureLoadOnMainTask(size_t index, uint32_t generation, bool auto_load)
{
    if (!picture_visible_ || generation != picture_ui_generation_) {
        picture_decode_busy_ = false;
        picture_current_load_auto_ = false;
        return;
    }
    if (picture_files_.empty() || picture_img_ == nullptr) {
        picture_decode_busy_ = false;
        picture_current_load_auto_ = false;
        return;
    }
    if (auto_load && ShouldDeferPictureAutoLoad()) {
        ESP_LOGD(TAG, "Defer picture auto load: voice busy or memory tight");
        picture_decode_busy_ = false;
        picture_current_load_auto_ = false;
        return;
    }

    index %= picture_files_.size();
    size_t candidate = index;
    if (!FindNextPictureCandidate(index, &candidate)) {
        ESP_LOGW(TAG, "No picture candidate left in this round");
        StopPictureLoopOnFailure(false);
        picture_decode_busy_ = false;
        picture_current_load_auto_ = false;
        return;
    }
    index = candidate;
    picture_attempt_index_ = index;
    picture_index_ = index;
    picture_files_count_ = picture_files_.size();
    const std::string& path = picture_files_[index];

    const size_t dst_w = static_cast<size_t>(std::max(1, width_));
    const size_t dst_h = static_cast<size_t>(std::max(1, height_));
    const size_t frame_bytes = dst_w * dst_h * 2;
    PictureHeaderInfo header;
    bool memory_error = false;
    if (ReadPictureHeaderInfo(path, &header) &&
        ShouldSkipPictureByHeader(path, header, frame_bytes, dst_w, dst_h, &memory_error)) {
        RequestPictureUiShowBack(true);
        picture_decode_busy_ = false;
        OnPictureDecodeDone(false, memory_error);
        return;
    }

    uint8_t* file_data = nullptr;
    size_t file_len = 0;
    if (!ReadWholeFilePsram(path, &file_data, &file_len)) {
        ESP_LOGW(TAG, "Failed to read %s", path.c_str());
        RequestPictureUiShowBack(true);
        picture_decode_busy_ = false;
        OnPictureDecodeDone(false, false);
        return;
    }

    auto* ctx = new (std::nothrow) PictureDecodeAsyncCtx{this, index, generation, file_data, file_len};
    if (ctx == nullptr) {
        heap_caps_free(file_data);
        RequestPictureUiShowBack(true);
        picture_decode_busy_ = false;
        picture_current_load_auto_ = false;
        return;
    }
    picture_decode_ui_async_pending_ = true;
    if (lv_async_call(&BrookesiaSubPages::PictureDecodeAsyncCb, ctx) != LV_RESULT_OK) {
        picture_decode_ui_async_pending_ = false;
        heap_caps_free(file_data);
        delete ctx;
        RequestPictureUiShowBack(true);
        picture_decode_busy_ = false;
        OnPictureDecodeDone(false, false);
    }
}

void BrookesiaSubPages::PictureDecodeAsyncCb(void* user_data)
{
    auto* ctx = static_cast<PictureDecodeAsyncCtx*>(user_data);
    if (ctx == nullptr) {
        return;
    }
    BrookesiaSubPages* self = ctx->self;
    const size_t index = ctx->index;
    const uint32_t generation = ctx->generation;
    uint8_t* file_data = ctx->file_data;
    const size_t file_len = ctx->file_len;
    delete ctx;

    if (self == nullptr) {
        heap_caps_free(file_data);
        return;
    }

    bool memory_error = false;
    const bool ok = self->DecodeAndApplyPictureFile(index, generation, file_data, file_len, &memory_error);
    heap_caps_free(file_data);
    self->picture_decode_ui_async_pending_ = false;
    self->picture_decode_busy_ = false;
    self->OnPictureDecodeDone(ok, memory_error);
}

void BrookesiaSubPages::PictureUiAsyncCb(void* user_data)
{
    auto* ctx = static_cast<PictureUiAsyncCtx*>(user_data);
    if (ctx == nullptr) {
        return;
    }
    BrookesiaSubPages* self = ctx->self;
    const PictureUiOp op = ctx->op;
    const bool show_back = ctx->show_back;
    const uint8_t ready_slot = ctx->ready_slot;
    const uint32_t generation = ctx->generation;
    delete ctx;

    if (self == nullptr) {
        return;
    }
    if (generation != self->picture_ui_generation_) {
        if (op == PictureUiOp::kReleaseFrameBuf) {
            self->FreePictureFrameMemory();
            self->picture_free_buf_pending_ = false;
        }
        self->picture_decode_ui_async_pending_ = false;
        self->picture_decode_busy_ = false;
        self->picture_current_load_auto_ = false;
        return;
    }
    if (!self->picture_visible_ && op != PictureUiOp::kReleaseFrameBuf) {
        self->picture_decode_ui_async_pending_ = false;
        self->picture_decode_busy_ = false;
        self->picture_current_load_auto_ = false;
        return;
    }
    switch (op) {
    case PictureUiOp::kApplyFrame:
        self->ApplyPictureFrameToUiUnlocked(ready_slot);
        self->MaybeStartPictureLoop();
        break;
    case PictureUiOp::kShowBack:
        self->ShowPictureBackButtonUnlocked(show_back);
        break;
    case PictureUiOp::kReleaseFrameBuf:
        self->FreePictureFrameMemory();
        self->picture_free_buf_pending_ = false;
        break;
    }
    self->picture_decode_ui_async_pending_ = false;
    self->picture_decode_busy_ = false;
}

void BrookesiaSubPages::RequestPictureUiApplyFrame(uint8_t slot)
{
    auto* ctx = new (std::nothrow)
        PictureUiAsyncCtx{this, PictureUiOp::kApplyFrame, false, slot, picture_ui_generation_};
    if (ctx == nullptr) {
        return;
    }
    picture_decode_ui_async_pending_ = true;
    if (lv_async_call(&BrookesiaSubPages::PictureUiAsyncCb, ctx) != LV_RESULT_OK) {
        picture_decode_ui_async_pending_ = false;
        delete ctx;
    }
}

void BrookesiaSubPages::RequestPictureUiShowBack(bool show)
{
    auto* ctx = new (std::nothrow)
        PictureUiAsyncCtx{this, PictureUiOp::kShowBack, show, picture_active_slot_, picture_ui_generation_};
    if (ctx == nullptr) {
        return;
    }
    picture_decode_ui_async_pending_ = true;
    if (lv_async_call(&BrookesiaSubPages::PictureUiAsyncCb, ctx) != LV_RESULT_OK) {
        picture_decode_ui_async_pending_ = false;
        delete ctx;
    }
}

void BrookesiaSubPages::RequestPictureUiReleaseFrameBuf()
{
    auto* ctx = new (std::nothrow)
        PictureUiAsyncCtx{this, PictureUiOp::kReleaseFrameBuf, false, 0, picture_ui_generation_};
    if (ctx == nullptr) {
        return;
    }
    picture_decode_ui_async_pending_ = true;
    if (lv_async_call(&BrookesiaSubPages::PictureUiAsyncCb, ctx) != LV_RESULT_OK) {
        picture_decode_ui_async_pending_ = false;
        picture_free_buf_pending_ = false;
        FreePictureFrameMemory();
        delete ctx;
    }
}

void BrookesiaSubPages::MaybeStartPictureLoop()
{
    if (!picture_visible_ || !picture_loop_ || picture_loop_started_ || picture_files_.size() <= 1 ||
        picture_loop_timer_ == nullptr) {
        return;
    }
    esp_timer_start_periodic(picture_loop_timer_, static_cast<uint64_t>(picture_interval_sec_) * 1000000ULL);
    picture_loop_started_ = true;
}

void BrookesiaSubPages::ResetPictureFailureBlacklist()
{
    picture_failed_this_round_.assign(picture_files_.size(), 0);
}

bool BrookesiaSubPages::IsPictureBlacklisted(size_t index) const
{
    return index < picture_failed_this_round_.size() && picture_failed_this_round_[index] != 0;
}

void BrookesiaSubPages::MarkPictureBlacklisted(size_t index)
{
    if (picture_failed_this_round_.size() != picture_files_.size()) {
        ResetPictureFailureBlacklist();
    }
    if (index < picture_failed_this_round_.size()) {
        picture_failed_this_round_[index] = 1;
    }
}

bool BrookesiaSubPages::FindNextPictureCandidate(size_t start, size_t* out_index) const
{
    if (out_index == nullptr || picture_files_.empty()) {
        return false;
    }
    const size_t total = picture_files_.size();
    for (size_t attempt = 0; attempt < total; ++attempt) {
        const size_t index = (start + attempt) % total;
        if (!IsPictureBlacklisted(index)) {
            *out_index = index;
            return true;
        }
    }
    return false;
}

void BrookesiaSubPages::OnPictureDecodeDone(bool ok, bool memory_error)
{
    if (!picture_visible_) {
        if (picture_free_buf_pending_) {
            RequestPictureUiReleaseFrameBuf();
        }
        picture_current_load_auto_ = false;
        return;
    }
    if (!ok) {
        const bool was_auto = picture_current_load_auto_;
        picture_current_load_auto_ = false;
        MarkPictureBlacklisted(picture_attempt_index_);
        ++picture_decode_fail_streak_;
        if (picture_decode_fail_streak_ == 1) {
            Application::GetInstance().Schedule([this]() {
                owner_->ShowNotification(Lang::Strings::PICTURE_LOAD_FAIL, 2000);
            });
        }
        if (picture_files_.empty()) {
            picture_decode_fail_streak_ = 0;
            return;
        }
        size_t next = 0;
        if (FindNextPictureCandidate((picture_attempt_index_ + 1) % picture_files_.size(), &next)) {
            ESP_LOGW(TAG, "Skip failed picture, try next: %u/%u",
                     static_cast<unsigned>(picture_decode_fail_streak_),
                     static_cast<unsigned>(picture_files_.size()));
            if (!was_auto || !memory_error) {
                SchedulePictureLoadAt(next, was_auto);
            }
            return;
        }
        ESP_LOGW(TAG, "Stop picture loop after all %d picture decode attempts failed", picture_decode_fail_streak_);
        StopPictureLoopOnFailure(memory_error);
        picture_decode_fail_streak_ = 0;
        return;
    }
    picture_current_load_auto_ = false;
    picture_decode_fail_streak_ = 0;
}

void BrookesiaSubPages::SetPictureInfoVisible(bool visible)
{
    if (picture_back_btn_ != nullptr) {
        if (visible) {
            lv_obj_clear_flag(picture_back_btn_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(picture_back_btn_);
        } else {
            lv_obj_add_flag(picture_back_btn_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (picture_name_label_ != nullptr) {
        if (visible) {
            lv_obj_clear_flag(picture_name_label_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(picture_name_label_);
        } else {
            lv_obj_add_flag(picture_name_label_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (picture_settings_label_ != nullptr) {
        if (visible) {
            lv_obj_clear_flag(picture_settings_label_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(picture_settings_label_);
        } else {
            lv_obj_add_flag(picture_settings_label_, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void BrookesiaSubPages::RefreshPictureInfoUi()
{
    if (picture_name_label_ != nullptr && !picture_current_name_.empty()) {
        char buf[96];
        const size_t total = std::max<size_t>(1, picture_files_count_);
        const size_t shown = std::min(picture_index_ + 1, total);
        std::snprintf(buf, sizeof(buf), "%u/%u  %s", static_cast<unsigned>(shown),
                      static_cast<unsigned>(total), picture_current_name_.c_str());
        lv_label_set_text(picture_name_label_, buf);
    }
    if (picture_settings_label_ != nullptr) {
        char buf[192];
        std::snprintf(buf, sizeof(buf), Lang::Strings::MUSIC_LOOP_FMT,
                      picture_loop_ ? Lang::Strings::UI_ON : Lang::Strings::UI_OFF, picture_interval_sec_,
                      picture_random_ ? Lang::Strings::UI_RANDOM : Lang::Strings::UI_ORDER);
        lv_label_set_text(picture_settings_label_, buf);
    }
}

bool BrookesiaSubPages::RefreshPictureList()
{
    picture_files_.clear();
    for (size_t i = 0; i < sizeof(kDirs) / sizeof(kDirs[0]); ++i) {
        const size_t before = picture_files_.size();
        CollectImagesInDir(kDirs[i], kDirScanDepth[i], picture_files_);
        if (picture_files_.size() == before) {
            ESP_LOGD(TAG, "No images in %s (depth=%d)", kDirs[i], kDirScanDepth[i]);
        } else {
            ESP_LOGI(TAG, "Scanned %s: +%u image(s)", kDirs[i],
                     static_cast<unsigned>(picture_files_.size() - before));
        }
    }
    std::sort(picture_files_.begin(), picture_files_.end());
    picture_files_count_ = picture_files_.size();
    ResetPictureFailureBlacklist();
    if (picture_index_ >= picture_files_.size()) {
        picture_index_ = 0;
    }
    ESP_LOGI(TAG, "Found %u picture(s) on SD card", static_cast<unsigned>(picture_files_.size()));
    if (picture_files_.size() >= kMaxPictureFiles) {
        ESP_LOGW(TAG, "Picture list capped at %u files", static_cast<unsigned>(kMaxPictureFiles));
    }
    return !picture_files_.empty();
}

void BrookesiaSubPages::ShowPictureBackButtonUnlocked(bool show)
{
    if (picture_back_btn_ == nullptr) {
        return;
    }
    if (show) {
        lv_obj_clear_flag(picture_back_btn_, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(picture_back_btn_, LV_OBJ_FLAG_HIDDEN);
    }
}

void BrookesiaSubPages::ApplyPictureFrameToUiUnlocked(uint8_t slot)
{
    if (picture_img_ == nullptr || slot >= kPictureFrameSlots || picture_frame_bufs_[slot] == nullptr ||
        picture_frame_size_ == 0) {
        return;
    }

    lv_image_dsc_t& dsc = picture_dscs_[slot];
    std::memset(&dsc, 0, sizeof(dsc));
    dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    dsc.header.w = static_cast<uint32_t>(std::max(1, width_));
    dsc.header.h = static_cast<uint32_t>(std::max(1, height_));
    dsc.header.stride = picture_frame_stride_;
    dsc.data = picture_frame_bufs_[slot];
    dsc.data_size = picture_frame_size_;

    lv_image_set_src(picture_img_, &dsc);
    picture_active_slot_ = slot;
    /* Keep the image at the bottom so the info/settings overlay stays on top. */
    lv_obj_move_background(picture_img_);
    if (picture_info_visible_) {
        SetPictureInfoVisible(true);
    }
    lv_obj_invalidate(picture_img_);
    if (picture_page_ != nullptr) {
        lv_obj_invalidate(picture_page_);
    }
    if (picture_info_visible_) {
        RefreshPictureInfoUi();
    }
    if (picture_back_btn_ != nullptr) {
        lv_obj_add_flag(picture_back_btn_, LV_OBJ_FLAG_HIDDEN);
    }
}

void BrookesiaSubPages::StopPictureLoopOnFailure(bool memory_error)
{
    picture_loop_started_ = false;
    if (picture_loop_timer_ != nullptr) {
        esp_timer_stop(picture_loop_timer_);
    }
    if (memory_error) {
        picture_loop_ = false;
        ESP_LOGW(TAG, "Picture loop stopped due to low memory");
    }
}

bool BrookesiaSubPages::DecodeAndApplyPictureFile(size_t index, uint32_t generation, uint8_t* file_data,
                                                  size_t file_len, bool* out_memory_error)
{
    if (out_memory_error != nullptr) {
        *out_memory_error = false;
    }
    if (file_data == nullptr || file_len == 0 || picture_files_.empty() || picture_img_ == nullptr) {
        return false;
    }
    if (!picture_visible_ || generation != picture_ui_generation_) {
        return false;
    }

    index %= picture_files_.size();
    picture_index_ = index;
    picture_files_count_ = picture_files_.size();
    const std::string& path = picture_files_[index];
    picture_current_name_ = BaseName(path);
    const bool is_png = IsPngPath(path);
    const bool is_bmp = IsBmpPath(path);

    const uint8_t target_slot = picture_frame_bufs_[picture_active_slot_] != nullptr
                                    ? static_cast<uint8_t>(1 - picture_active_slot_)
                                    : picture_active_slot_;

    const size_t dst_w = static_cast<size_t>(std::max(1, width_));
    const size_t dst_h = static_cast<size_t>(std::max(1, height_));
    const uint32_t stride = static_cast<uint32_t>(dst_w * 2);
    const size_t frame_bytes = static_cast<size_t>(stride) * dst_h;

    PictureHeaderInfo header;
    header.file_len = file_len;
    header.kind = DetectImageKind(file_data, file_len);
    if (header.kind == ImageKind::kPng) {
        ParsePngHeader(file_data, file_len, &header);
    } else if (header.kind == ImageKind::kJpeg) {
        ParseJpegHeader(file_data, file_len, &header);
    } else if (header.kind == ImageKind::kBmp) {
        ParseBmpHeader(file_data, file_len, &header);
    }
    bool header_memory_error = false;
    if (ShouldSkipPictureByHeader(path, header, frame_bytes, dst_w, dst_h, &header_memory_error)) {
        RequestPictureUiShowBack(true);
        if (out_memory_error != nullptr) {
            *out_memory_error = header_memory_error;
        }
        return false;
    }

    EnsurePictureFrameSlot(target_slot);
    uint8_t* frame_data = picture_frame_bufs_[target_slot];
    if (frame_data == nullptr) {
        RequestPictureUiShowBack(true);
        StopPictureLoopOnFailure(true);
        if (out_memory_error != nullptr) {
            *out_memory_error = true;
        }
        return false;
    }

    bool memory_error = false;
    bool ok = false;
    if (is_bmp) {
        size_t src_w = 0;
        size_t src_h = 0;
        ok = bmp_to_rgb565_frame(file_data, file_len, frame_data, dst_w, dst_h, stride, false, &src_w, &src_h);
        if (!ok) {
            ESP_LOGW(TAG, "BMP decode failed for %s", path.c_str());
        }
    } else if (is_png) {
        ok = DecodePngToFrame(file_data, file_len, frame_data, dst_w, dst_h, stride, path, &memory_error);
    } else {
        ok = DecodeJpegToFrame(file_data, file_len, frame_data, dst_w, dst_h, stride, path);
    }

    if (!ok || !picture_visible_ || generation != picture_ui_generation_) {
        if (!ok) {
            RequestPictureUiShowBack(true);
            if (memory_error) {
                StopPictureLoopOnFailure(true);
                if (out_memory_error != nullptr) {
                    *out_memory_error = true;
                }
            }
        }
        return ok;
    }

    if (kPictureForceRgb565Swap) {
        lv_draw_sw_rgb565_swap(frame_data, static_cast<uint32_t>((frame_bytes / 2)));
    }

    picture_ready_slot_ = target_slot;
    ApplyPictureFrameToUiUnlocked(target_slot);
    MaybeStartPictureLoop();

    ESP_LOGI(TAG, "Loaded %s (%ux%u slot=%u stride=%u)", path.c_str(), static_cast<unsigned>(dst_w),
             static_cast<unsigned>(dst_h), static_cast<unsigned>(target_slot), static_cast<unsigned>(stride));
    return true;
}

void BrookesiaSubPages::SchedulePictureLoadAt(size_t index, bool auto_load)
{
    if (picture_files_.empty() || !picture_visible_ || picture_decode_busy_) {
        return;
    }
    size_t candidate = 0;
    if (!FindNextPictureCandidate(index, &candidate)) {
        ESP_LOGW(TAG, "No picture candidate left in this round");
        StopPictureLoopOnFailure(false);
        return;
    }
    if (auto_load && ShouldDeferPictureAutoLoad()) {
        ESP_LOGD(TAG, "Defer picture auto load before schedule");
        return;
    }
    picture_decode_busy_ = true;
    picture_current_load_auto_ = auto_load;
    picture_pending_index_ = candidate % picture_files_.size();
    const size_t queued = picture_pending_index_;
    const uint32_t generation = picture_ui_generation_;
    Application::GetInstance().Schedule([this, queued, generation, auto_load]() {
        RunPictureLoadOnMainTask(queued, generation, auto_load);
    });
}

void BrookesiaSubPages::OnPictureLoopTick(void* arg)
{
    auto* self = static_cast<BrookesiaSubPages*>(arg);
    if (self == nullptr || !self->picture_visible_ || !self->picture_loop_ || self->picture_files_.size() <= 1 ||
        self->picture_decode_busy_) {
        return;
    }
    size_t next = 0;
    if (self->picture_random_) {
        next = static_cast<size_t>(esp_random() % self->picture_files_.size());
        if (next == self->picture_index_) {
            next = (next + 1) % self->picture_files_.size();
        }
    } else {
        next = (self->picture_index_ + 1) % self->picture_files_.size();
    }
    self->SchedulePictureLoadAt(next, true);
}

void BrookesiaSubPages::ShowPicture(bool show)
{
    if (show) {
        BuildPictureUi();
        DismissOthersExcept(picture_page_);
        ShowPage(picture_page_, true);
        picture_visible_ = true;
        picture_info_visible_ = false;
        picture_loop_started_ = false;
        ++picture_ui_generation_;
        SetPictureInfoVisible(false);
        picture_decode_fail_streak_ = 0;
        picture_current_name_.clear();
        picture_files_count_ = 0;
        ResetPictureFailureBlacklist();
        SchedulePictureLoadAt(picture_index_);
    } else {
        picture_visible_ = false;
        picture_loop_started_ = false;
        ++picture_ui_generation_;
        picture_decode_fail_streak_ = 0;
        picture_decode_ui_async_pending_ = false;
        picture_current_name_.clear();
        picture_files_count_ = 0;
        if (picture_loop_timer_) {
            esp_timer_stop(picture_loop_timer_);
        }
        DetachPictureImageFromUiUnlocked();
        ShowPage(picture_page_, false);
        if (picture_decode_busy_) {
            picture_free_buf_pending_ = true;
        } else {
            FreePictureFrameMemory();
        }
    }
}

bool BrookesiaSubPages::HandlePictureTouch(int sdx, int sdy, int sx, int sy, int ex, int ey)
{
    if (!picture_visible_) {
        return false;
    }
    const int tx = ex >= 0 ? ex : sx;
    const int ty = ey >= 0 ? ey : sy;

    constexpr int kMinUpSwipePx = 70;
    if (sdy <= -kMinUpSwipePx && std::abs(sdy) > std::abs(sdx) && sy >= 280) {
        ScheduleReturnToMainMenu(owner_);
        return true;
    }

    if (picture_back_btn_ != nullptr && !lv_obj_has_flag(picture_back_btn_, LV_OBJ_FLAG_HIDDEN) &&
        HitRect(tx, ty, width_ / 2, kPictureBackY + kPictureLabelH / 2, width_ - 20, kPictureLabelH)) {
        ScheduleReturnToMainMenu(owner_);
        return true;
    }

    if (std::abs(sdx) >= 55) {
        if (picture_files_.empty() || picture_decode_busy_) {
            return true;
        }
        if (sdx > 0) {
            SchedulePictureLoadAt((picture_index_ + picture_files_.size() - 1) % picture_files_.size());
        } else {
            SchedulePictureLoadAt((picture_index_ + 1) % picture_files_.size());
        }
        return true;
    }

    if (std::abs(sdx) < 20 && std::abs(sdy) < 20) {
        if (picture_info_visible_) {
            const int settings_cy = kPictureSettingsY + kPictureLabelH / 2;
            constexpr int kSidePad = 8;
            const int seg_w = std::max(1, (width_ - 2 * kSidePad) / 3);

            if (HitRect(tx, ty, width_ / 2, kPictureBackY + kPictureLabelH / 2, width_ - 20, kPictureLabelH)) {
                ScheduleReturnToMainMenu(owner_);
                return true;
            }
            if (HitRect(tx, ty, kSidePad + seg_w / 2, settings_cy, seg_w - 4, kPictureLabelH)) {
                picture_loop_ = !picture_loop_;
                if (picture_loop_timer_ != nullptr) {
                    esp_timer_stop(picture_loop_timer_);
                    picture_loop_started_ = false;
                    if (picture_loop_ && picture_visible_) {
                        MaybeStartPictureLoop();
                    }
                }
            } else if (HitRect(tx, ty, kSidePad + seg_w + seg_w / 2, settings_cy, seg_w - 4, kPictureLabelH)) {
                if (picture_interval_sec_ == 3) {
                    picture_interval_sec_ = 5;
                } else if (picture_interval_sec_ == 5) {
                    picture_interval_sec_ = 10;
                } else if (picture_interval_sec_ == 10) {
                    picture_interval_sec_ = 30;
                } else {
                    picture_interval_sec_ = 3;
                }
                if (picture_loop_timer_ != nullptr && picture_loop_ && picture_visible_ && picture_loop_started_) {
                    esp_timer_stop(picture_loop_timer_);
                    esp_timer_start_periodic(picture_loop_timer_,
                                             static_cast<uint64_t>(picture_interval_sec_) * 1000000ULL);
                }
            } else if (HitRect(tx, ty, kSidePad + 2 * seg_w + seg_w / 2, settings_cy, seg_w - 4, kPictureLabelH)) {
                picture_random_ = !picture_random_;
            } else {
                picture_info_visible_ = false;
            }
        } else {
            picture_info_visible_ = true;
        }
        RefreshPictureInfoUi();
        SetPictureInfoVisible(picture_info_visible_);
        return true;
    }
    return true;
}

}  // namespace vocat
