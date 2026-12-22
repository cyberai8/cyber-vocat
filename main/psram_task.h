#pragma once

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

/** Create a FreeRTOS task with stack in PSRAM.
 *  Only fall back to internal for tiny stacks (<3KB) — large internal stacks
 *  fragment the ~20KB free SRAM watermark and cause create failures later.
 */
inline BaseType_t CreatePsramStackTask(TaskFunction_t fn, const char* name, configSTACK_DEPTH_TYPE stack,
                                       void* arg, UBaseType_t prio, TaskHandle_t* out = nullptr)
{
    BaseType_t ok =
        xTaskCreateWithCaps(fn, name, stack, arg, prio, out, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok != pdPASS && stack < 3072) {
        ESP_LOGW("PsramTask", "%s: PSRAM stack failed, retry internal (free=%u largest=%u)", name,
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
        ok = xTaskCreate(fn, name, stack, arg, prio, out);
    } else if (ok != pdPASS) {
        ESP_LOGE("PsramTask", "%s: PSRAM stack failed (no internal fallback, stack=%u free_psram=%u)",
                 name, static_cast<unsigned>(stack),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    }
    return ok;
}
