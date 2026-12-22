#include <esp_check.h>
#include <esp_err.h>
#include <esp_heap_caps.h>
#include <jpeglib.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/param.h>

#include "esp_jpeg_common.h"
#include "esp_jpeg_dec.h"

#include "jpeg_to_image.h"

#ifdef CONFIG_XIAOZHI_ENABLE_CAMERA_DEBUG_MODE
#undef LOG_LOCAL_LEVEL
#define LOG_LOCAL_LEVEL MAX(CONFIG_LOG_DEFAULT_LEVEL, ESP_LOG_DEBUG)
#endif  // CONFIG_XIAOZHI_ENABLE_CAMERA_DEBUG_MODE
#include <esp_log.h>

#ifdef CONFIG_XIAOZHI_ENABLE_HARDWARE_JPEG_DECODER
#include "driver/jpeg_decode.h"
#endif

#define TAG "jpeg_to_image"

typedef enum {
    JPEG_STREAM_UNKNOWN = 0,
    JPEG_STREAM_BASELINE,
    JPEG_STREAM_LIBJPEG,
} jpeg_stream_kind_t;

typedef struct {
    struct jpeg_error_mgr pub;
    jmp_buf jmp;
} libjpeg_error_mgr_t;

static uint16_t read_be16(const uint8_t* p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static jpeg_stream_kind_t detect_jpeg_stream_kind(const uint8_t* src, size_t src_len) {
    if (src == NULL || src_len < 4 || src[0] != 0xFF || src[1] != 0xD8) {
        return JPEG_STREAM_UNKNOWN;
    }

    size_t p = 2;
    while (p + 4 <= src_len) {
        if (src[p] != 0xFF) {
            ++p;
            continue;
        }

        uint8_t marker = src[p + 1];
        while (marker == 0xFF && p + 2 < src_len) {
            ++p;
            marker = src[p + 1];
        }

        if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
            p += 2;
            continue;
        }
        if (marker == 0xD9 || marker == 0xDA) {
            break;
        }

        const size_t seg_len = read_be16(src + p + 2);
        if (seg_len < 2 || p + 2 + seg_len > src_len) {
            break;
        }

        const bool is_sof = (marker >= 0xC0 && marker <= 0xCF) && marker != 0xC4 &&
                            marker != 0xC8 && marker != 0xCC;
        if (is_sof) {
            if (marker == 0xC0 || marker == 0xC1) {
                return JPEG_STREAM_BASELINE;
            }
            return JPEG_STREAM_LIBJPEG;
        }

        p += 2 + seg_len;
    }

    return JPEG_STREAM_UNKNOWN;
}

static uint8_t* alloc_output_buffer(size_t size) {
    uint8_t* buf = (uint8_t*)heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = (uint8_t*)heap_caps_malloc(size, MALLOC_CAP_8BIT);
    }
    return buf;
}

static void libjpeg_error_exit(j_common_ptr cinfo) {
    libjpeg_error_mgr_t* err = (libjpeg_error_mgr_t*)cinfo->err;
    longjmp(err->jmp, 1);
}

static void libjpeg_output_message(j_common_ptr cinfo) {
    char msg[JMSG_LENGTH_MAX];
    (*cinfo->err->format_message)(cinfo, msg);
    ESP_LOGW(TAG, "libjpeg-turbo: %s", msg);
}

static esp_err_t decode_with_libjpeg_turbo(const uint8_t* src, size_t src_len, uint8_t** out, size_t* out_len,
                                           size_t* width, size_t* height, size_t* stride) {
    ESP_LOGD(TAG, "Decoding JPEG with libjpeg-turbo");

    struct jpeg_decompress_struct cinfo;
    libjpeg_error_mgr_t jerr;
    uint8_t* out_buf = NULL;
    volatile uint8_t* out_buf_v = NULL;
    uint8_t* row_tmp = NULL;
    volatile uint8_t* row_tmp_v = NULL;

    memset(&cinfo, 0, sizeof(cinfo));
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = libjpeg_error_exit;
    jerr.pub.output_message = libjpeg_output_message;

    if (setjmp(jerr.jmp)) {
        if (out_buf_v != NULL) {
            heap_caps_free((void*)out_buf_v);
        }
        if (row_tmp_v != NULL) {
            heap_caps_free((void*)row_tmp_v);
        }
        jpeg_destroy_decompress(&cinfo);
        *out = NULL;
        *out_len = 0;
        *width = 0;
        *height = 0;
        *stride = 0;
        return ESP_FAIL;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, src, (unsigned long)src_len);
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        *out = NULL;
        *out_len = 0;
        *width = 0;
        *height = 0;
        *stride = 0;
        return ESP_ERR_INVALID_ARG;
    }

    cinfo.out_color_space = JCS_RGB;
    cinfo.dct_method = JDCT_IFAST;
    cinfo.do_fancy_upsampling = FALSE;
    cinfo.do_block_smoothing = FALSE;

    jpeg_start_decompress(&cinfo);

    const size_t w = (size_t)cinfo.output_width;
    const size_t h = (size_t)cinfo.output_height;
    const size_t components = (size_t)cinfo.output_components;
    if (w == 0 || h == 0 || components != 3 || w > SIZE_MAX / h / 2U) {
        jpeg_destroy_decompress(&cinfo);
        *out = NULL;
        *out_len = 0;
        *width = 0;
        *height = 0;
        *stride = 0;
        return ESP_ERR_INVALID_SIZE;
    }

    const size_t row_stride = w * 2U;
    const size_t buf_size = row_stride * h;
    out_buf = alloc_output_buffer(buf_size);
    out_buf_v = out_buf;
    row_tmp = alloc_output_buffer(w * components);
    row_tmp_v = row_tmp;
    if (out_buf == NULL || row_tmp == NULL) {
        if (out_buf != NULL) {
            heap_caps_free(out_buf);
        }
        if (row_tmp != NULL) {
            heap_caps_free(row_tmp);
        }
        jpeg_destroy_decompress(&cinfo);
        *out = NULL;
        *out_len = 0;
        *width = 0;
        *height = 0;
        *stride = 0;
        return ESP_ERR_NO_MEM;
    }

    while (cinfo.output_scanline < cinfo.output_height) {
        const size_t y = (size_t)cinfo.output_scanline;
        JSAMPROW row = row_tmp;
        jpeg_read_scanlines(&cinfo, &row, 1);
        uint8_t* dst_row = out_buf + y * row_stride;
        for (size_t x = 0; x < w; ++x) {
            const uint8_t* p = row_tmp + x * components;
            const uint16_t value = (uint16_t)(((p[0] & 0xF8) << 8) | ((p[1] & 0xFC) << 3) | (p[2] >> 3));
            dst_row[x * 2U] = (uint8_t)(value & 0xFF);
            dst_row[x * 2U + 1U] = (uint8_t)(value >> 8);
        }
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    heap_caps_free(row_tmp);
    row_tmp_v = NULL;

    *out = out_buf;
    out_buf_v = NULL;
    *out_len = buf_size;
    *width = w;
    *height = h;
    *stride = row_stride;
    return ESP_OK;
}

static void write_rgb565_pixel(uint8_t* dst, uint16_t value, bool swap) {
    if (swap) {
        dst[0] = (uint8_t)(value >> 8);
        dst[1] = (uint8_t)(value & 0xFF);
    } else {
        dst[0] = (uint8_t)(value & 0xFF);
        dst[1] = (uint8_t)(value >> 8);
    }
}

static uint16_t rgb888_to_rgb565(const uint8_t* p) {
    return (uint16_t)(((p[0] & 0xF8) << 8) | ((p[1] & 0xFC) << 3) | (p[2] >> 3));
}

static void calc_contain_size(size_t src_w, size_t src_h, size_t dst_w, size_t dst_h,
                              size_t* fit_w, size_t* fit_h) {
    *fit_w = dst_w;
    uint64_t h = ((uint64_t)src_h * dst_w) / MAX((size_t)1, src_w);
    if (h > dst_h) {
        *fit_h = dst_h;
        uint64_t w = ((uint64_t)src_w * dst_h) / MAX((size_t)1, src_h);
        *fit_w = (size_t)MIN((uint64_t)dst_w, MAX((uint64_t)1, w));
    } else {
        *fit_h = (size_t)MIN((uint64_t)dst_h, MAX((uint64_t)1, h));
    }
}

static int choose_jpeg_scale_denom(size_t src_w, size_t src_h, size_t fit_w, size_t fit_h) {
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

static void scale_contain_rgb888_to_frame(const uint8_t* src, size_t src_w, size_t src_h, size_t src_stride,
                                          uint8_t* dst, size_t dst_w, size_t dst_h, size_t dst_stride,
                                          bool swap_rgb565_bytes) {
    memset(dst, 0, dst_stride * dst_h);

    size_t fit_w = 1;
    size_t fit_h = 1;
    calc_contain_size(src_w, src_h, dst_w, dst_h, &fit_w, &fit_h);
    const size_t x0 = (dst_w - fit_w) / 2U;
    const size_t y0 = (dst_h - fit_h) / 2U;

    for (size_t y = 0; y < fit_h; ++y) {
        const size_t sy = MIN(src_h - 1U, (y * src_h) / fit_h);
        const uint8_t* src_row = src + sy * src_stride;
        uint8_t* dst_row = dst + (y0 + y) * dst_stride + x0 * 2U;
        for (size_t x = 0; x < fit_w; ++x) {
            const size_t sx = MIN(src_w - 1U, (x * src_w) / fit_w);
            write_rgb565_pixel(dst_row + x * 2U, rgb888_to_rgb565(src_row + sx * 3U), swap_rgb565_bytes);
        }
    }
}

esp_err_t jpeg_to_rgb565_frame(const uint8_t* src, size_t src_len,
                               uint8_t* dst, size_t dst_w, size_t dst_h, size_t dst_stride,
                               bool swap_rgb565_bytes,
                               size_t* out_src_w, size_t* out_src_h) {
#ifdef CONFIG_XIAOZHI_ENABLE_CAMERA_DEBUG_MODE
    esp_log_level_set(TAG, ESP_LOG_DEBUG);
#endif  // CONFIG_XIAOZHI_ENABLE_CAMERA_DEBUG_MODE
    if (out_src_w != NULL) {
        *out_src_w = 0;
    }
    if (out_src_h != NULL) {
        *out_src_h = 0;
    }
    if (src == NULL || src_len == 0 || dst == NULL || dst_w == 0 || dst_h == 0 || dst_stride < dst_w * 2U) {
        ESP_LOGE(TAG, "Invalid parameters");
        return ESP_ERR_INVALID_ARG;
    }

    struct jpeg_decompress_struct cinfo;
    libjpeg_error_mgr_t jerr;
    uint8_t* tmp = NULL;
    volatile uint8_t* tmp_v = NULL;

    memset(&cinfo, 0, sizeof(cinfo));
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = libjpeg_error_exit;
    jerr.pub.output_message = libjpeg_output_message;

    if (setjmp(jerr.jmp)) {
        if (tmp_v != NULL) {
            heap_caps_free((void*)tmp_v);
        }
        jpeg_destroy_decompress(&cinfo);
        return ESP_FAIL;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, src, (unsigned long)src_len);
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return ESP_ERR_INVALID_ARG;
    }

    const size_t src_w = (size_t)cinfo.image_width;
    const size_t src_h = (size_t)cinfo.image_height;
    if (src_w == 0 || src_h == 0) {
        jpeg_destroy_decompress(&cinfo);
        return ESP_ERR_INVALID_SIZE;
    }
    if (out_src_w != NULL) {
        *out_src_w = src_w;
    }
    if (out_src_h != NULL) {
        *out_src_h = src_h;
    }

    size_t fit_w = 1;
    size_t fit_h = 1;
    calc_contain_size(src_w, src_h, dst_w, dst_h, &fit_w, &fit_h);
    const int scale_denom = choose_jpeg_scale_denom(src_w, src_h, fit_w, fit_h);

    cinfo.scale_num = 1;
    cinfo.scale_denom = scale_denom;
    cinfo.out_color_space = JCS_RGB;
    cinfo.dct_method = JDCT_IFAST;
    cinfo.do_fancy_upsampling = FALSE;
    cinfo.do_block_smoothing = FALSE;

    jpeg_start_decompress(&cinfo);

    const size_t dec_w = (size_t)cinfo.output_width;
    const size_t dec_h = (size_t)cinfo.output_height;
    const size_t components = (size_t)cinfo.output_components;
    if (dec_w == 0 || dec_h == 0 || components != 3 || dec_w > SIZE_MAX / dec_h / components) {
        ESP_LOGW(TAG, "Unsupported JPEG output geometry: %ux%u components=%u",
                 (unsigned)dec_w, (unsigned)dec_h, (unsigned)components);
        jpeg_destroy_decompress(&cinfo);
        return ESP_ERR_INVALID_SIZE;
    }

    const size_t tmp_stride = dec_w * components;
    const size_t tmp_size = tmp_stride * dec_h;
    tmp = alloc_output_buffer(tmp_size);
    tmp_v = tmp;
    if (tmp == NULL) {
        jpeg_destroy_decompress(&cinfo);
        return ESP_ERR_NO_MEM;
    }

    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW row = tmp + (size_t)cinfo.output_scanline * tmp_stride;
        jpeg_read_scanlines(&cinfo, &row, 1);
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);

    scale_contain_rgb888_to_frame(tmp, dec_w, dec_h, tmp_stride, dst, dst_w, dst_h, dst_stride,
                                  swap_rgb565_bytes);
    heap_caps_free(tmp);
    tmp_v = NULL;

    ESP_LOGD(TAG, "JPEG frame decode: %ux%u -> %ux%u denom=%d tmp=%u",
             (unsigned)src_w, (unsigned)src_h, (unsigned)dst_w, (unsigned)dst_h,
             scale_denom, (unsigned)tmp_size);
    return ESP_OK;
}

static esp_err_t decode_with_new_jpeg(const uint8_t* src, size_t src_len, uint8_t** out, size_t* out_len, size_t* width,
                                      size_t* height, size_t* stride) {
    ESP_LOGD(TAG, "Decoding JPEG with software decoder");
    esp_err_t ret = ESP_OK;
    jpeg_error_t jpeg_ret = JPEG_ERR_OK;
    uint8_t* out_buf = NULL;
    jpeg_dec_io_t jpeg_io = {0};
    jpeg_dec_header_info_t out_info = {0};

    jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
    config.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    config.rotate = JPEG_ROTATE_0D;

    jpeg_dec_handle_t jpeg_dec = NULL;
    jpeg_ret = jpeg_dec_open(&config, &jpeg_dec);
    if (jpeg_ret != JPEG_ERR_OK) {
        ESP_LOGE(TAG, "Failed to open JPEG decoder");
        ret = ESP_FAIL;
        goto jpeg_dec_failed;
    }

    jpeg_io.inbuf = (uint8_t*)src;
    jpeg_io.inbuf_len = (int)src_len;

    jpeg_ret = jpeg_dec_parse_header(jpeg_dec, &jpeg_io, &out_info);
    if (jpeg_ret != JPEG_ERR_OK) {
        ESP_LOGE(TAG, "Failed to parse JPEG header");
        ret = ESP_ERR_INVALID_ARG;
        goto jpeg_dec_failed;
    }

    ESP_LOGD(TAG, "JPEG header info: width=%d, height=%d", out_info.width, out_info.height);

    out_buf = jpeg_calloc_align(out_info.width * out_info.height * 2, 16);
    if (out_buf == NULL) {
        ESP_LOGE(TAG, "Failed to allocate memory for JPEG output buffer");
        ret = ESP_ERR_NO_MEM;
        goto jpeg_dec_failed;
    }

    jpeg_io.outbuf = out_buf;
    jpeg_ret = jpeg_dec_process(jpeg_dec, &jpeg_io);
    if (jpeg_ret != JPEG_ERR_OK) {
        ESP_LOGE(TAG, "Failed to decode JPEG");
        ret = ESP_FAIL;
        goto jpeg_dec_failed;
    }

    ESP_LOG_BUFFER_HEXDUMP(TAG, out_buf, MIN(out_info.width * out_info.height * 2, 256), ESP_LOG_DEBUG);

    *out = out_buf;
    out_buf = NULL;
    *out_len = (size_t)(out_info.width * out_info.height * 2);
    *width = (size_t)out_info.width;
    *height = (size_t)out_info.height;
    *stride = (size_t)out_info.width * 2;
    jpeg_dec_close(jpeg_dec);
    jpeg_dec = NULL;

    return ret;

jpeg_dec_failed:
    if (jpeg_dec) {
        jpeg_dec_close(jpeg_dec);
        jpeg_dec = NULL;
    }
    if (out_buf) {
        jpeg_free_align(out_buf);
        out_buf = NULL;
    }

    *out = NULL;
    *out_len = 0;
    *width = 0;
    *height = 0;
    *stride = 0;
    return ret;
}

#ifdef CONFIG_XIAOZHI_ENABLE_HARDWARE_JPEG_DECODER
static esp_err_t decode_with_hardware_jpeg(const uint8_t* src, size_t src_len, uint8_t** out, size_t* out_len,
                                           size_t* width, size_t* height, size_t* stride) {
    ESP_LOGD(TAG, "Decoding JPEG with hardware decoder");
    esp_err_t ret = ESP_OK;

    jpeg_decoder_handle_t jpeg_dec = NULL;
    uint8_t* bit_stream = NULL;
    uint8_t* out_buf = NULL;
    size_t out_buf_len = 0;
    size_t tx_buffer_size = 0;
    size_t rx_buffer_size = 0;

    jpeg_decode_engine_cfg_t eng_cfg = {
        .intr_priority = 1,
        .timeout_ms = 1000,
    };

    jpeg_decode_cfg_t decode_cfg_rgb = {
        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
    };

    ret = jpeg_new_decoder_engine(&eng_cfg, &jpeg_dec);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create JPEG decoder engine");
        goto jpeg_hw_dec_failed;
    }

    jpeg_decode_memory_alloc_cfg_t tx_mem_cfg = {
        .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER,
    };

    jpeg_decode_memory_alloc_cfg_t rx_mem_cfg = {
        .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER,
    };

    bit_stream = (uint8_t*)jpeg_alloc_decoder_mem(src_len, &tx_mem_cfg, &tx_buffer_size);
    if (bit_stream == NULL || tx_buffer_size < src_len) {
        ESP_LOGE(TAG, "Failed to allocate memory for JPEG bit stream");
        ret = ESP_ERR_NO_MEM;
        goto jpeg_hw_dec_failed;
    }

    memcpy(bit_stream, src, src_len);

    jpeg_decode_picture_info_t header_info;
    ESP_GOTO_ON_ERROR(jpeg_decoder_get_info(bit_stream, src_len, &header_info), jpeg_hw_dec_failed, TAG,
                      "Failed to get JPEG header info");

    ESP_LOGD(TAG, "JPEG header info: width=%d, height=%d, sample_method=%d", header_info.width, header_info.height,
             (int)header_info.sample_method);

    switch (header_info.sample_method) {
        case JPEG_DOWN_SAMPLING_GRAY:
        case JPEG_DOWN_SAMPLING_YUV444:
            out_buf_len = header_info.width * header_info.height * 2;
            *stride = header_info.width * 2;
            break;
        case JPEG_DOWN_SAMPLING_YUV422:
        case JPEG_DOWN_SAMPLING_YUV420:
            out_buf_len = ((header_info.width + 15) & ~15) * ((header_info.height + 15) & ~15) * 2;
            *stride = ((header_info.width + 15) & ~15) * 2;
            break;
        default:
            ESP_LOGE(TAG, "Unsupported JPEG sample method");
            ret = ESP_ERR_NOT_SUPPORTED;
            goto jpeg_hw_dec_failed;
    }

    out_buf = (uint8_t*)jpeg_alloc_decoder_mem(out_buf_len, &rx_mem_cfg, &rx_buffer_size);
    if (out_buf == NULL || rx_buffer_size < out_buf_len) {
        ESP_LOGE(TAG, "Failed to allocate memory for JPEG output buffer");
        ret = ESP_ERR_NO_MEM;
        goto jpeg_hw_dec_failed;
    }

    uint32_t out_size = 0;

    ESP_GOTO_ON_ERROR(
        jpeg_decoder_process(jpeg_dec, &decode_cfg_rgb, bit_stream, src_len, out_buf, out_buf_len, &out_size),
        jpeg_hw_dec_failed, TAG, "Failed to decode JPEG");

    ESP_LOGD(TAG, "Expected %d bytes, got %" PRIu32 " bytes", out_buf_len, out_size);

    if (out_size != out_buf_len) {
        ESP_LOGE(TAG, "Decoded image size mismatch: Expected %zu bytes, got %" PRIu32 " bytes", out_buf_len, out_size);
        ret = ESP_ERR_INVALID_SIZE;
        goto jpeg_hw_dec_failed;
    }

    if (header_info.sample_method == JPEG_DOWN_SAMPLING_GRAY) {
        // convert GRAY8 to RGB565
        uint32_t i = header_info.width * header_info.height;
        do {
            --i;
            uint8_t r = (out_buf[i] >> 3) & 0x1F;
            uint8_t g = (out_buf[i] >> 2) & 0x3F;
            // b is same as r
            uint16_t rgb565 = (r << 11) | (g << 5) | r;
            out_buf[2 * i + 1] = (rgb565 >> 8) & 0xFF;
            out_buf[2 * i] = rgb565 & 0xFF;
        } while (i != 0);
        out_size = header_info.width * header_info.height * 2;
        ESP_LOGD(TAG, "Converted GRAY8 to RGB565, new size: %zu", out_size);
    }

    ESP_LOG_BUFFER_HEXDUMP(TAG, out_buf, MIN(out_size, 256), ESP_LOG_DEBUG);

    *out = out_buf;
    out_buf = NULL;
    *out_len = (size_t)out_size;
    jpeg_del_decoder_engine(jpeg_dec);
    jpeg_dec = NULL;
    heap_caps_free(bit_stream);
    bit_stream = NULL;
    *width = header_info.width;
    *height = header_info.height;

    return ret;

jpeg_hw_dec_failed:
    if (out_buf) {
        heap_caps_free(out_buf);
        out_buf = NULL;
    }
    if (bit_stream) {
        heap_caps_free(bit_stream);
        bit_stream = NULL;
    }
    if (jpeg_dec) {
        jpeg_del_decoder_engine(jpeg_dec);
        jpeg_dec = NULL;
    }
    *out = NULL;
    *out_len = 0;
    *width = 0;
    *height = 0;
    *stride = 0;
    return ret;
}
#endif  // CONFIG_XIAOZHI_ENABLE_HARDWARE_JPEG_DECODER

esp_err_t jpeg_to_image(const uint8_t* src, size_t src_len, uint8_t** out, size_t* out_len, size_t* width,
                        size_t* height, size_t* stride) {
#ifdef CONFIG_XIAOZHI_ENABLE_CAMERA_DEBUG_MODE
    esp_log_level_set(TAG, ESP_LOG_DEBUG);
#endif  // CONFIG_XIAOZHI_ENABLE_CAMERA_DEBUG_MODE
    if (src == NULL || src_len == 0 || out == NULL || out_len == NULL || width == NULL || height == NULL ||
        stride == NULL) {
        ESP_LOGE(TAG, "Invalid parameters");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = ESP_OK;
    const jpeg_stream_kind_t kind = detect_jpeg_stream_kind(src, src_len);
    if (kind == JPEG_STREAM_LIBJPEG) {
        ESP_LOGI(TAG, "Non-baseline JPEG detected, decode with libjpeg-turbo");
        return decode_with_libjpeg_turbo(src, src_len, out, out_len, width, height, stride);
    }

#ifdef CONFIG_XIAOZHI_ENABLE_HARDWARE_JPEG_DECODER
    ret = decode_with_hardware_jpeg(src, src_len, out, out_len, width, height, stride);
    if (ret == ESP_OK) {
        return ret;
    }
    ESP_LOGW(TAG, "Failed to decode with hardware JPEG, fallback to software decoder");
    // Fallback to esp_new_jpeg
#endif
    ret = decode_with_new_jpeg(src, src_len, out, out_len, width, height, stride);
    if (ret == ESP_OK) {
        return ret;
    }

    ESP_LOGW(TAG, "Failed to decode with esp_new_jpeg, fallback to libjpeg-turbo");
    return decode_with_libjpeg_turbo(src, src_len, out, out_len, width, height, stride);
}
