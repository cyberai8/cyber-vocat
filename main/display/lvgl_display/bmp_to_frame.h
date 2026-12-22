#pragma once

#include <cstddef>
#include <cstdint>

bool bmp_to_rgb565_frame(const uint8_t* data, size_t len,
                         uint8_t* dst, size_t dst_w, size_t dst_h, size_t dst_stride,
                         bool swap_rgb565_bytes,
                         size_t* out_src_w, size_t* out_src_h);

