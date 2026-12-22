#pragma once

#include <stddef.h>

#include <lvgl.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Alarm ring icon — embedded in app/OTA partition (not assets mmap). */
#define ALARM_ICON_W 140
#define ALARM_ICON_H 128

extern const lv_image_dsc_t alarm_icon;

/** Runtime size of the EMBED blob (expect W*H*2). */
size_t AlarmIconEmbeddedBytes(void);

#ifdef __cplusplus
}
#endif
