#pragma once

#include <esp_mmap_assets.h>
#include <lvgl.h>

#include <vector>

namespace vocat {

/** Load emote gfx icon (*.bin in mmap assets) into an LVGL image descriptor.
 *  cache must outlive out_dsc; RGB565 plane is byte-swapped to LVGL native order. */
bool LoadGfxIconFromMmap(mmap_assets_handle_t assets, const char* icon_name, lv_image_dsc_t* out_dsc,
                         std::vector<uint8_t>* cache);

}  // namespace vocat
