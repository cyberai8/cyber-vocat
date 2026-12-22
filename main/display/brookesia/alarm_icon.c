#include "alarm_icon.h"

#include <stddef.h>

/* Linked from EMBED_FILES display/brookesia/assets/alarm_icon.bin
 * Lives in the app / OTA partition. Pixel layout: raw RGB565 little-endian. */
extern const uint8_t alarm_icon_bin_start[] asm("_binary_alarm_icon_bin_start");
extern const uint8_t alarm_icon_bin_end[] asm("_binary_alarm_icon_bin_end");

enum {
    kAlarmIconBytes = ALARM_ICON_W * ALARM_ICON_H * 2,
};

const lv_image_dsc_t alarm_icon = {
    .header.magic = LV_IMAGE_HEADER_MAGIC,
    .header.cf = LV_COLOR_FORMAT_RGB565,
    .header.flags = 0,
    .header.w = ALARM_ICON_W,
    .header.h = ALARM_ICON_H,
    .header.stride = ALARM_ICON_W * 2,
    .header.reserved_2 = 0,
    .data_size = kAlarmIconBytes,
    .data = alarm_icon_bin_start,
};

size_t AlarmIconEmbeddedBytes(void)
{
    return (size_t)(alarm_icon_bin_end - alarm_icon_bin_start);
}
