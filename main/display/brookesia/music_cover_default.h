#pragma once

#include <stddef.h>

#include <lvgl.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Default album cover — embedded in app/OTA partition (not assets mmap). */
#define MUSIC_COVER_DEFAULT_W 160
#define MUSIC_COVER_DEFAULT_H 160

extern const lv_image_dsc_t music_cover_default;

/** Runtime size of the EMBED blob (expect W*H*2). */
size_t MusicCoverDefaultEmbeddedBytes(void);

#ifdef __cplusplus
}
#endif
