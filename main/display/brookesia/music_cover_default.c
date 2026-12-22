#include "music_cover_default.h"

#include <stddef.h>

/* Linked from EMBED_FILES display/brookesia/assets/music_cover_default.bin
 * → lives in the app / OTA partition (not expression assets mmap).
 * Pixel layout: raw RGB565 little-endian, 160x160, no gfx header. */
extern const uint8_t music_cover_default_bin_start[] asm("_binary_music_cover_default_bin_start");
extern const uint8_t music_cover_default_bin_end[] asm("_binary_music_cover_default_bin_end");

enum {
    kMusicCoverDefaultBytes = MUSIC_COVER_DEFAULT_W * MUSIC_COVER_DEFAULT_H * 2,
};

const lv_image_dsc_t music_cover_default = {
    .header.magic = LV_IMAGE_HEADER_MAGIC,
    .header.cf = LV_COLOR_FORMAT_RGB565,
    .header.flags = 0,
    .header.w = MUSIC_COVER_DEFAULT_W,
    .header.h = MUSIC_COVER_DEFAULT_H,
    .header.stride = MUSIC_COVER_DEFAULT_W * 2,
    .header.reserved_2 = 0,
    .data_size = kMusicCoverDefaultBytes,
    .data = music_cover_default_bin_start,
};

size_t MusicCoverDefaultEmbeddedBytes(void)
{
    return (size_t)(music_cover_default_bin_end - music_cover_default_bin_start);
}
