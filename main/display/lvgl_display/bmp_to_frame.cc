#include "bmp_to_frame.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace {

constexpr uint32_t kBmpCompressionRgb = 0;
constexpr uint32_t kBmpCompressionBitfields = 3;

uint16_t ReadLe16(const uint8_t* p)
{
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t ReadLe32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

int32_t ReadLeS32(const uint8_t* p)
{
    return static_cast<int32_t>(ReadLe32(p));
}

uint16_t MaybeSwapRgb565(uint16_t value, bool swap)
{
    return swap ? static_cast<uint16_t>((value >> 8) | (value << 8)) : value;
}

uint16_t PackRgb565(uint8_t r, uint8_t g, uint8_t b, bool swap)
{
    const uint16_t rgb565 = static_cast<uint16_t>(((r & 0xF8) << 8) |
                                                 ((g & 0xFC) << 3) |
                                                 (b >> 3));
    return MaybeSwapRgb565(rgb565, swap);
}

int MaskShift(uint32_t mask)
{
    if (mask == 0) {
        return 0;
    }
    int shift = 0;
    while ((mask & 1U) == 0U) {
        mask >>= 1;
        ++shift;
    }
    return shift;
}

int MaskBits(uint32_t mask)
{
    mask >>= MaskShift(mask);
    int bits = 0;
    while ((mask & 1U) != 0U) {
        mask >>= 1;
        ++bits;
    }
    return bits;
}

uint8_t ExpandMaskedChannel(uint32_t px, uint32_t mask)
{
    if (mask == 0) {
        return 0;
    }
    const int shift = MaskShift(mask);
    const int bits = MaskBits(mask);
    if (bits <= 0) {
        return 0;
    }
    const uint64_t value = (px & mask) >> shift;
    const uint64_t max_value = (uint64_t{1} << bits) - 1U;
    return static_cast<uint8_t>((value * 255U + max_value / 2U) / max_value);
}

bool MulWouldOverflow(size_t a, size_t b)
{
    return a != 0 && b > std::numeric_limits<size_t>::max() / a;
}

}  // namespace

bool bmp_to_rgb565_frame(const uint8_t* data, size_t len,
                         uint8_t* dst, size_t dst_w, size_t dst_h, size_t dst_stride,
                         bool swap_rgb565_bytes,
                         size_t* out_src_w, size_t* out_src_h)
{
    if (out_src_w != nullptr) {
        *out_src_w = 0;
    }
    if (out_src_h != nullptr) {
        *out_src_h = 0;
    }
    if (data == nullptr || dst == nullptr || len < 54 || dst_w == 0 || dst_h == 0 || dst_stride < dst_w * 2) {
        return false;
    }
    if (data[0] != 'B' || data[1] != 'M') {
        return false;
    }

    const uint32_t pixel_offset = ReadLe32(data + 10);
    const uint32_t dib_size = ReadLe32(data + 14);
    if (dib_size < 40 || pixel_offset >= len || dib_size > len - 14U) {
        return false;
    }

    const int32_t signed_w = ReadLeS32(data + 18);
    const int32_t signed_h = ReadLeS32(data + 22);
    const uint16_t planes = ReadLe16(data + 26);
    const uint16_t bpp = ReadLe16(data + 28);
    const uint32_t compression = ReadLe32(data + 30);
    if (signed_w <= 0 || signed_h == 0 || signed_h == std::numeric_limits<int32_t>::min() || planes != 1) {
        return false;
    }
    if (bpp != 16 && bpp != 24 && bpp != 32) {
        return false;
    }
    if (compression != kBmpCompressionRgb && compression != kBmpCompressionBitfields) {
        return false;
    }
    if ((bpp == 24 || bpp == 32) && compression != kBmpCompressionRgb) {
        return false;
    }

    const size_t src_w = static_cast<size_t>(signed_w);
    const size_t src_h = static_cast<size_t>(signed_h < 0 ? -signed_h : signed_h);
    const bool top_down = signed_h < 0;
    if (src_w == 0 || src_h == 0) {
        return false;
    }

    if (src_w > std::numeric_limits<size_t>::max() / bpp) {
        return false;
    }
    const size_t row_bits = src_w * static_cast<size_t>(bpp);
    if (row_bits > std::numeric_limits<size_t>::max() - 31U) {
        return false;
    }
    const size_t row_stride = ((row_bits + 31U) / 32U) * 4U;
    const size_t row_min_bytes = (row_bits + 7U) / 8U;
    if (row_stride < row_min_bytes || MulWouldOverflow(row_stride, src_h) ||
        row_stride > len - static_cast<size_t>(pixel_offset)) {
        return false;
    }
    const size_t pixel_data_bytes = row_stride * (src_h - 1U) + row_min_bytes;
    if (pixel_data_bytes > len - static_cast<size_t>(pixel_offset)) {
        return false;
    }

    uint32_t red_mask = 0x7C00;
    uint32_t green_mask = 0x03E0;
    uint32_t blue_mask = 0x001F;
    if (bpp == 16 && compression == kBmpCompressionBitfields) {
        const size_t masks_offset = 14U + 40U;
        if (masks_offset + 12U > len) {
            return false;
        }
        red_mask = ReadLe32(data + masks_offset);
        green_mask = ReadLe32(data + masks_offset + 4U);
        blue_mask = ReadLe32(data + masks_offset + 8U);
        if (red_mask == 0 || green_mask == 0 || blue_mask == 0) {
            return false;
        }
    }

    std::memset(dst, 0, dst_stride * dst_h);
    size_t fit_w = dst_w;
    size_t fit_h = (src_h * dst_w) / std::max<size_t>(1, src_w);
    if (fit_h > dst_h) {
        fit_h = dst_h;
        fit_w = (src_w * dst_h) / std::max<size_t>(1, src_h);
    }
    fit_w = std::max<size_t>(1, std::min(fit_w, dst_w));
    fit_h = std::max<size_t>(1, std::min(fit_h, dst_h));
    const size_t x0 = (dst_w - fit_w) / 2U;
    const size_t y0 = (dst_h - fit_h) / 2U;
    const size_t dst_stride_px = dst_stride / 2U;
    auto* dst_px = reinterpret_cast<uint16_t*>(dst);

    for (size_t y = 0; y < fit_h; ++y) {
        const size_t sy = std::min(src_h - 1U, (y * src_h) / fit_h);
        const size_t file_y = top_down ? sy : (src_h - 1U - sy);
        const uint8_t* src_row = data + static_cast<size_t>(pixel_offset) + file_y * row_stride;
        uint16_t* dst_row = dst_px + (y0 + y) * dst_stride_px + x0;
        for (size_t x = 0; x < fit_w; ++x) {
            const size_t sx = std::min(src_w - 1U, (x * src_w) / fit_w);
            if (bpp == 24) {
                const uint8_t* px = src_row + sx * 3U;
                dst_row[x] = PackRgb565(px[2], px[1], px[0], swap_rgb565_bytes);
            } else if (bpp == 32) {
                const uint8_t* px = src_row + sx * 4U;
                dst_row[x] = PackRgb565(px[2], px[1], px[0], swap_rgb565_bytes);
            } else {
                const uint16_t raw = ReadLe16(src_row + sx * 2U);
                const uint8_t r = ExpandMaskedChannel(raw, red_mask);
                const uint8_t g = ExpandMaskedChannel(raw, green_mask);
                const uint8_t b = ExpandMaskedChannel(raw, blue_mask);
                dst_row[x] = PackRgb565(r, g, b, swap_rgb565_bytes);
            }
        }
    }

    if (out_src_w != nullptr) {
        *out_src_w = src_w;
    }
    if (out_src_h != nullptr) {
        *out_src_h = src_h;
    }
    return true;
}
