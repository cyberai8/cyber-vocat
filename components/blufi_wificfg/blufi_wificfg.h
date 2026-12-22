#ifndef __BLUFI_APP_H__
#define __BLUFI_APP_H__

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include "esp_err.h"

#include "esp_wifi.h"

typedef enum {
    BLUFI_ERROR_WIFI_PASSWORD_WRONG = 1,
    BLUFI_ERROR_WIFI_NETWORK_UNAVAILABLE = 2,
    BLUFI_ERROR_WIFI_CONNECTION_TIMEOUT = 3,
    BLUFI_ERROR_OTA_CHECK_FAILED = 4,
    BLUFI_ERROR_OTA_CHECK_TIMEOUT = 5,
    BLUFI_ERROR_BLE_DISCONNECTED = 6,
    BLUFI_ERROR_WIFI_CONNECTION_FAILED = 7,
} blufi_wificfg_error_t;

typedef struct {
    void (*sta_config_cb)(const wifi_config_t *wifi_config, void *arg);
    void (*custom_data_cb)(const uint8_t *data, size_t len, void *arg);
    void (*error_cb)(blufi_wificfg_error_t error, const char *message, void *arg);
}blufi_wificfg_cbs_t;

esp_err_t blufi_wificfg_send_custom(uint8_t *data, size_t len);

esp_err_t blufi_wificfg_send_error_message(const char *error_msg);

/** Scan WiFi and cache AP list in PSRAM before BLE starts (avoids scan while BLE is active). */
esp_err_t blufi_wificfg_prefetch_wifi_list(void);

/** Free prefetched WiFi list after GET_WIFI_LIST (keeps BLE up, frees RAM for HTTPS). */
void blufi_wificfg_release_wifi_list_cache(void);
/** Release temporary provisioning tasks/cache after WiFi got IP; BLE custom status remains available. */
void blufi_wificfg_release_runtime_cache(void);

esp_err_t blufi_wificfg_start(bool init_wifi, char *device_name, blufi_wificfg_cbs_t cbs, void *cbs_arg);

/** Tear down BLE stack only (WiFi/BLUFI handlers stay). Frees internal SRAM for HTTPS. */
esp_err_t blufi_wificfg_suspend_ble(void);

/** Bring BLE/BLUFI back after suspend; advertising restarts for auto-reconnect. */
esp_err_t blufi_wificfg_resume_ble(char *device_name);

bool blufi_wificfg_wait_ble_connected(int timeout_ms);

esp_err_t blufi_wificfg_stop(void);

bool blufi_wificfg_is_ble_connected(void);

/** True while blufi_wificfg_stop() is tearing down (ignore late BLE disconnect errors). */
bool blufi_wificfg_is_stopping(void);

#ifdef __cplusplus
}
#endif

#endif //__BLUFI_APP_H__
