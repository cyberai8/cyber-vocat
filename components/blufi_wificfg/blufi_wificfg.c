#include "sdkconfig.h"
#ifdef CONFIG_BLUFI_WIFICFG_ENABLED
#include "blufi_wificfg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_timer.h"
#if CONFIG_BT_CONTROLLER_ENABLED || !CONFIG_BT_NIMBLE_ENABLED
#include "esp_bt.h"
#endif
#include "esp_heap_caps.h"
#if CONFIG_BT_NIMBLE_ENABLED
#include "host/ble_gap.h"
#endif

#include "esp_blufi_api.h"

#include "esp_blufi.h"

#include "blufi_log.h"

#define EXAMPLE_WIFI_CONNECTION_MAXIMUM_RETRY 10
#define EXAMPLE_INVALID_REASON                255
#define EXAMPLE_INVALID_RSSI                  -128
#define WIFI_CONNECTION_TIMEOUT_MS            30000  // 30秒超时
#define OTA_CHECK_TIMEOUT_MS                  60000  // 60秒超时

void blufi_dh_negotiate_data_handler(uint8_t *data, int len, uint8_t **output_data, int *output_len, bool *need_free);
int blufi_aes_encrypt(uint8_t iv8, uint8_t *crypt_data, int crypt_len);
int blufi_aes_decrypt(uint8_t iv8, uint8_t *crypt_data, int crypt_len);
uint16_t blufi_crc_checksum(uint8_t iv8, uint8_t *data, int len);

int blufi_security_init(void);
void blufi_security_deinit(void);
int esp_blufi_gap_register_callback(void);
void esp_blufi_set_device_name(char *device_name);
esp_err_t esp_blufi_host_init(void);
esp_err_t esp_blufi_host_and_cb_init(esp_blufi_callbacks_t *callbacks);
esp_err_t esp_blufi_host_deinit(void);
esp_err_t esp_blufi_controller_init(void);
esp_err_t esp_blufi_controller_deinit(void);

static void example_event_callback(esp_blufi_cb_event_t event, esp_blufi_cb_param_t *param);
static void example_record_wifi_conn_info(int rssi, uint8_t reason);
static int softap_get_current_connection_number(void);
static void reset_wifi_connection_state(void);
static bool blufi_send_cached_wifi_list(void);
esp_err_t blufi_wificfg_send_custom(uint8_t *data, size_t len);

#define WIFI_LIST_NUM   10
static wifi_config_t sta_config;
static wifi_config_t ap_config;

/* FreeRTOS event group to signal when we are connected & ready to make a request */
static EventGroupHandle_t wifi_event_group;

/* The event group allows multiple bits for each event,
   but we only care about one event - are we connected
   to the AP with an IP? */
const int CONNECTED_BIT = BIT0;

static uint8_t example_wifi_retry = 0;

/* store the station info for send back to phone */
static bool gl_sta_connected = false;
static bool gl_sta_got_ip = false;
static bool ble_is_connected = false;
static uint8_t gl_sta_bssid[6];
static uint8_t gl_sta_ssid[32];
static int gl_sta_ssid_len;
static wifi_sta_list_t gl_sta_list;
static bool gl_sta_is_connecting = false;
static esp_blufi_extra_info_t gl_sta_conn_info;
static int64_t gl_wifi_connect_start_time = 0;
static bool gl_wifi_config_received = false;
static bool gl_ignore_next_disconnect_after_ip_timeout = false;

// 重置WiFi连接状态，为下次配网做准备
static void reset_wifi_connection_state(void)
{
    gl_sta_connected = false;
    gl_sta_got_ip = false;
    gl_sta_is_connecting = false;
    gl_wifi_connect_start_time = 0;
    memset(gl_sta_ssid, 0, sizeof(gl_sta_ssid));
    memset(gl_sta_bssid, 0, sizeof(gl_sta_bssid));
    gl_sta_ssid_len = 0;
    memset(&gl_sta_conn_info, 0, sizeof(esp_blufi_extra_info_t));
    if (wifi_event_group) {
        xEventGroupClearBits(wifi_event_group, CONNECTED_BIT);
    }
    BLUFI_INFO("WiFi connection state reset for next configuration");
}

static blufi_wificfg_cbs_t g_cbs = {0};
static void *g_cbs_arg = NULL;
static TaskHandle_t g_timeout_task_handle = NULL;
static bool g_is_stopping = false;
static bool g_is_started = false;
static bool g_ble_suspended_for_https = false;

/* 发给小程序的 WiFi 列表上限（按 RSSI 排序后对同名 SSID 去重）。
 * 扫描缓冲略大于上限，用于过滤同名 / 空 SSID。
 * 多轮扫描合并，尽量凑够附近真实不同 SSID。 */
#define BLUFI_WIFI_LIST_MAX_AP           16
#define BLUFI_WIFI_LIST_SCAN_BUFFER_AP   32
#define BLUFI_WIFI_LIST_SCAN_ROUNDS      1
#define BLUFI_WIFI_LIST_LIVE_SCAN_ROUNDS 2
#define BLUFI_WIFI_ACTIVE_SCAN_MIN_MS    120
#define BLUFI_WIFI_ACTIVE_SCAN_MAX_MS    360
#define BLUFI_WIFI_LIST_MIN_INTERNAL     6144
#define BLUFI_WIFI_LIST_SCAN_TIMEOUT_MS  20000

static esp_blufi_ap_record_t *s_wifi_list_cache = NULL;
static uint16_t s_wifi_list_count = 0;
/** Blocking scan in prefetch: SCAN_DONE handler must not consume/clear AP records early. */
static bool s_sync_scan_in_progress = false;
static bool s_ble_scan_in_progress = false;
static uint8_t s_live_scan_round = 0;
static TaskHandle_t s_ble_scan_timeout_task_handle = NULL;

static void blufi_cancel_live_wifi_scan(bool clear_ap_list)
{
    if (s_ble_scan_in_progress) {
        BLUFI_INFO("Cancel live WiFi list scan before STA config/connect");
        esp_wifi_scan_stop();
    }
    s_ble_scan_in_progress = false;
    s_live_scan_round = 0;
    if (clear_ap_list) {
        esp_wifi_clear_ap_list();
    }
    if (s_ble_scan_timeout_task_handle != NULL &&
        s_ble_scan_timeout_task_handle != xTaskGetCurrentTaskHandle()) {
        vTaskDelete(s_ble_scan_timeout_task_handle);
        s_ble_scan_timeout_task_handle = NULL;
    }
}

static wifi_scan_config_t blufi_make_wifi_scan_config(bool ble_coexist)
{
    wifi_scan_config_t cfg = {0};
    cfg.ssid = NULL;
    cfg.bssid = NULL;
    cfg.channel = 0;
    cfg.show_hidden = true;
    cfg.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    /* BT/BLE 共存时必须用默认主动扫描时间（0），否则会告警且 SCAN_DONE 可能卡住超时。 */
    if (ble_coexist) {
        cfg.scan_time.active.min = 0;
        cfg.scan_time.active.max = 0;
    } else {
        cfg.scan_time.active.min = BLUFI_WIFI_ACTIVE_SCAN_MIN_MS;
        cfg.scan_time.active.max = BLUFI_WIFI_ACTIVE_SCAN_MAX_MS;
    }
    return cfg;
}

static void blufi_reset_wifi_scan_state(bool restart_wifi)
{
    esp_wifi_scan_stop();
    esp_wifi_clear_ap_list();
    esp_wifi_disconnect();
    if (!restart_wifi) {
        return;
    }
    esp_err_t err = esp_wifi_stop();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED) {
        BLUFI_INFO("esp_wifi_stop before BLUFI scan reset: %s", esp_err_to_name(err));
    }
    vTaskDelay(pdMS_TO_TICKS(200));
    err = esp_wifi_start();
    if (err != ESP_OK && err != ESP_ERR_WIFI_CONN && err != ESP_ERR_INVALID_STATE) {
        BLUFI_INFO("esp_wifi_start after BLUFI scan reset: %s", esp_err_to_name(err));
    }
    vTaskDelay(pdMS_TO_TICKS(300));
}

static void blufi_ble_scan_timeout_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(BLUFI_WIFI_LIST_SCAN_TIMEOUT_MS));
    if (s_ble_scan_in_progress) {
        BLUFI_ERROR("BLUFI WiFi list scan timeout, stop scan and send current list");
        esp_wifi_scan_stop();
        s_ble_scan_in_progress = false;
        s_live_scan_round = 0;
        if (ble_is_connected && !blufi_send_cached_wifi_list()) {
            esp_blufi_send_wifi_list(0, NULL);
            blufi_wificfg_send_custom((uint8_t *)"WIFI_LIST_EMPTY", strlen("WIFI_LIST_EMPTY"));
        }
    }
    s_ble_scan_timeout_task_handle = NULL;
    vTaskDelete(NULL);
}

static void blufi_free_wifi_list_cache(void)
{
    if (s_wifi_list_cache) {
        heap_caps_free(s_wifi_list_cache);
        s_wifi_list_cache = NULL;
    }
    s_wifi_list_count = 0;
}

static void blufi_log_heap_for_ble(const char *where)
{
    BLUFI_INFO("%s: free=%u internal=%u largest_internal=%u",
               where,
               (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
               (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
               (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
}

static void blufi_reclaim_wifi_scan_memory(void)
{
    esp_wifi_scan_stop();
    esp_wifi_clear_ap_list();
}

static bool blufi_adv_is_active(void)
{
#if CONFIG_BT_NIMBLE_ENABLED
    return ble_gap_adv_active() != 0;
#else
    return true;
#endif
}

/** After INIT_FINISH starts adv asynchronously; reclaim WiFi scan RAM and retry if needed. */
static bool blufi_wait_and_ensure_adv(void)
{
    for (int i = 0; i < 20; ++i) {
        vTaskDelay(pdMS_TO_TICKS(50));
        if (blufi_adv_is_active()) {
            BLUFI_INFO("BLUFI advertising active");
            return true;
        }
    }

    BLUFI_ERROR("BLUFI adv not active (likely BLE_ERR_MEM_CAPACITY), reclaim RAM and retry");
    blufi_reclaim_wifi_scan_memory();
    blufi_free_wifi_list_cache();
    vTaskDelay(pdMS_TO_TICKS(250));
    blufi_log_heap_for_ble("before adv retry");
    esp_blufi_adv_start();

    for (int i = 0; i < 20; ++i) {
        vTaskDelay(pdMS_TO_TICKS(50));
        if (blufi_adv_is_active()) {
            BLUFI_INFO("BLUFI advertising active after retry");
            return true;
        }
    }
    BLUFI_ERROR("BLUFI advertising still inactive — phone will not discover device");
    return false;
}

static bool blufi_ensure_wifi_list_cache(void)
{
    if (s_wifi_list_cache != NULL) {
        return true;
    }
    s_wifi_list_cache = (esp_blufi_ap_record_t *)heap_caps_malloc(
        BLUFI_WIFI_LIST_MAX_AP * sizeof(esp_blufi_ap_record_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_wifi_list_cache) {
        s_wifi_list_cache = (esp_blufi_ap_record_t *)malloc(
            BLUFI_WIFI_LIST_MAX_AP * sizeof(esp_blufi_ap_record_t));
    }
    if (!s_wifi_list_cache) {
        return false;
    }
    memset(s_wifi_list_cache, 0, BLUFI_WIFI_LIST_MAX_AP * sizeof(esp_blufi_ap_record_t));
    s_wifi_list_count = 0;
    return true;
}

static bool blufi_populate_cache_from_wifi_scan(bool reset_cache)
{
    uint16_t found_count = 0;
    esp_wifi_scan_get_ap_num(&found_count);
    if (found_count == 0) {
        if (reset_cache) {
            blufi_free_wifi_list_cache();
        }
        return true;
    }
    uint16_t fetch_count = found_count;
    if (fetch_count > BLUFI_WIFI_LIST_SCAN_BUFFER_AP) {
        fetch_count = BLUFI_WIFI_LIST_SCAN_BUFFER_AP;
    }

    if (reset_cache) {
        blufi_free_wifi_list_cache();
    }
    if (!blufi_ensure_wifi_list_cache()) {
        BLUFI_ERROR("malloc error, wifi list cache is NULL");
        esp_wifi_clear_ap_list();
        return false;
    }

    wifi_ap_record_t *ap_list = (wifi_ap_record_t *)heap_caps_malloc(sizeof(wifi_ap_record_t) * fetch_count,
                                                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ap_list) {
        ap_list = (wifi_ap_record_t *)malloc(sizeof(wifi_ap_record_t) * fetch_count);
    }
    if (!ap_list) {
        BLUFI_ERROR("malloc error, ap_list is NULL");
        esp_wifi_clear_ap_list();
        return false;
    }
    ESP_ERROR_CHECK(esp_wifi_scan_get_ap_records(&fetch_count, ap_list));

    for (int i = 0; i < fetch_count - 1; ++i) {
        for (int j = i + 1; j < fetch_count; ++j) {
            if (ap_list[j].rssi > ap_list[i].rssi) {
                wifi_ap_record_t tmp = ap_list[i];
                ap_list[i] = ap_list[j];
                ap_list[j] = tmp;
            }
        }
    }

    int skipped_empty = 0;
    int skipped_dup = 0;
    int added = 0;
    for (int i = 0; i < fetch_count && s_wifi_list_count < BLUFI_WIFI_LIST_MAX_AP; ++i) {
        if (ap_list[i].ssid[0] == '\0') {
            ++skipped_empty;
            continue;
        }
        bool duplicate = false;
        for (int j = 0; j < s_wifi_list_count; ++j) {
            if (strncmp((const char *)s_wifi_list_cache[j].ssid,
                        (const char *)ap_list[i].ssid,
                        sizeof(s_wifi_list_cache[j].ssid)) == 0) {
                duplicate = true;
                /* Keep the stronger RSSI for an already-cached SSID. */
                if (ap_list[i].rssi > s_wifi_list_cache[j].rssi) {
                    s_wifi_list_cache[j].rssi = ap_list[i].rssi;
                }
                break;
            }
        }
        if (duplicate) {
            ++skipped_dup;
            continue;
        }
        s_wifi_list_cache[s_wifi_list_count].rssi = ap_list[i].rssi;
        memcpy(s_wifi_list_cache[s_wifi_list_count].ssid, ap_list[i].ssid, sizeof(ap_list[i].ssid));
        s_wifi_list_cache[s_wifi_list_count].ssid[sizeof(s_wifi_list_cache[s_wifi_list_count].ssid) - 1] = '\0';
        ++s_wifi_list_count;
        ++added;
    }

    /* Re-sort cache by RSSI so phone list prefers stronger APs. */
    for (int i = 0; i < (int)s_wifi_list_count - 1; ++i) {
        for (int j = i + 1; j < (int)s_wifi_list_count; ++j) {
            if (s_wifi_list_cache[j].rssi > s_wifi_list_cache[i].rssi) {
                esp_blufi_ap_record_t tmp = s_wifi_list_cache[i];
                s_wifi_list_cache[i] = s_wifi_list_cache[j];
                s_wifi_list_cache[j] = tmp;
            }
        }
    }

    BLUFI_INFO("WiFi scan found=%d fetched=%d added=%d skipped_dup=%d skipped_empty=%d cached_unique=%d max=%d",
               found_count, fetch_count, added, skipped_dup, skipped_empty,
               s_wifi_list_count, BLUFI_WIFI_LIST_MAX_AP);
    free(ap_list);
    esp_wifi_clear_ap_list();
    return true;
}

static bool blufi_send_cached_wifi_list(void)
{
    if (!ble_is_connected || s_wifi_list_count == 0 || !s_wifi_list_cache) {
        return false;
    }

    size_t internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    blufi_log_heap_for_ble("Before esp_blufi_send_wifi_list");

    uint16_t send_count = s_wifi_list_count;
    /* esp_blufi_send_wifi_list copies records internally. Prefer sending up to
     * BLUFI_WIFI_LIST_MAX_AP when SRAM is comfortable; only shrink when the
     * largest contiguous internal block is tight. Retry smaller on BLE OOM.
     */
    if (largest >= 8192 && internal >= 16384) {
        if (send_count > BLUFI_WIFI_LIST_MAX_AP) {
            send_count = BLUFI_WIFI_LIST_MAX_AP;
        }
    } else if (largest >= 6144 && internal >= 12288) {
        if (send_count > 12) {
            send_count = 12;
        }
    } else if (largest >= 4096 && internal >= 10240) {
        if (send_count > 8) {
            send_count = 8;
        }
    } else if (largest >= 3584 && internal >= 8192) {
        if (send_count > 4) {
            send_count = 4;
        }
    } else if (largest >= 3072 && internal >= 8192) {
        if (send_count > 3) {
            send_count = 3;
        }
    } else if (largest >= 2048) {
        if (send_count > 2) {
            send_count = 2;
        }
    } else if (send_count > 1) {
        send_count = 1;
    }
    if (send_count != s_wifi_list_count) {
        BLUFI_INFO("Reduce wifi list from %d to %d (internal=%u largest=%u)",
                   s_wifi_list_count, send_count, (unsigned)internal, (unsigned)largest);
    }
    if (largest < 1024) {
        BLUFI_ERROR("Internal RAM too low for BLE wifi list (largest=%u)", (unsigned)largest);
        esp_blufi_send_error_info(ESP_BLUFI_WIFI_SCAN_FAIL);
        blufi_wificfg_send_custom((uint8_t *)"WIFI_LIST_LOW_MEMORY", strlen("WIFI_LIST_LOW_MEMORY"));
        return false;
    }

    while (send_count > 0) {
        esp_err_t err = esp_blufi_send_wifi_list(send_count, s_wifi_list_cache);
        if (err == ESP_OK) {
            BLUFI_INFO("Sent WiFi list: %d AP(s)", send_count);
            return true;
        }
        BLUFI_ERROR("esp_blufi_send_wifi_list(%d) failed: %s", send_count, esp_err_to_name(err));
        --send_count;
    }

    esp_blufi_send_error_info(ESP_BLUFI_WIFI_SCAN_FAIL);
    return false;
}

static void wifi_connection_timeout_task(void *pvParameters)
{
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000)); // 每秒检查一次
        
        if ((gl_sta_is_connecting || (gl_sta_connected && !gl_sta_got_ip)) && gl_wifi_connect_start_time > 0) {
            int64_t current_time = esp_timer_get_time() / 1000; // 转换为毫秒
            int64_t elapsed = current_time - gl_wifi_connect_start_time;
            
            if (elapsed > WIFI_CONNECTION_TIMEOUT_MS) {
                BLUFI_ERROR("WiFi connection timeout after %lld ms", elapsed);
                
                // 断开WiFi连接
                gl_ignore_next_disconnect_after_ip_timeout = true;
                esp_wifi_disconnect();
                
                // 如果BLE已连接，发送超时错误给设备端
                if (ble_is_connected && gl_wifi_config_received) {
                    wifi_mode_t mode;
                    esp_wifi_get_mode(&mode);
                    
                    const char* error_msg = "WIFI_CONNECTION_TIMEOUT";
                    blufi_wificfg_send_error_message(error_msg);
                    
                    // 记录超时错误信息
                    example_record_wifi_conn_info(EXAMPLE_INVALID_RSSI, WIFI_REASON_CONNECTION_FAIL);
                    esp_blufi_extra_info_t info;
                    memset(&info, 0, sizeof(esp_blufi_extra_info_t));
                    info.sta_conn_end_reason_set = true;
                    info.sta_conn_end_reason = WIFI_REASON_CONNECTION_FAIL;
                    esp_blufi_send_wifi_conn_report(mode, ESP_BLUFI_STA_CONN_FAIL, 
                                                    softap_get_current_connection_number(), 
                                                    &info);
                    
                    // 调用错误回调
                    if (g_cbs.error_cb) {
                        g_cbs.error_cb(BLUFI_ERROR_WIFI_CONNECTION_TIMEOUT, error_msg, g_cbs_arg);
                    }
                }
                
                // 重置连接状态，但保持配置接收标志，允许设备端重新尝试
                reset_wifi_connection_state();
                // 保持 gl_wifi_config_received = true，允许设备端修改配置后重新尝试
            }
        }
    }
}

static void example_record_wifi_conn_info(int rssi, uint8_t reason)
{
    static bool wifi_is_started = false;
    memset(&gl_sta_conn_info, 0, sizeof(esp_blufi_extra_info_t));
    if (gl_sta_is_connecting) {
        gl_sta_conn_info.sta_max_conn_retry_set = true;
        gl_sta_conn_info.sta_max_conn_retry = EXAMPLE_WIFI_CONNECTION_MAXIMUM_RETRY;
    } else {
        gl_sta_conn_info.sta_conn_rssi_set = true;
        gl_sta_conn_info.sta_conn_rssi = rssi;
        gl_sta_conn_info.sta_conn_end_reason_set = true;
        gl_sta_conn_info.sta_conn_end_reason = reason;
    }

    if(wifi_is_started == false) {
        wifi_is_started = true;
        esp_wifi_start();
    }
}

static void example_wifi_connect(void)
{
    example_wifi_retry = 0;
    blufi_cancel_live_wifi_scan(true);
    esp_wifi_set_ps(WIFI_PS_NONE);
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_mode(WIFI_MODE_STA));
    esp_err_t err = esp_wifi_connect();
    gl_sta_is_connecting = (err == ESP_OK);
    if (err != ESP_OK) {
        BLUFI_ERROR("esp_wifi_connect failed: %s", esp_err_to_name(err));
    } else {
        BLUFI_INFO("esp_wifi_connect started for SSID: %s", sta_config.sta.ssid);
    }
    gl_wifi_connect_start_time = esp_timer_get_time() / 1000; // 转换为毫秒
    example_record_wifi_conn_info(EXAMPLE_INVALID_RSSI, EXAMPLE_INVALID_REASON);
}

static const char* wifi_reason_to_string(wifi_err_reason_t reason)
{
    switch (reason) {
        case WIFI_REASON_AUTH_EXPIRE:
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_AUTH_FAIL:
        case WIFI_REASON_ASSOC_FAIL:
        case WIFI_REASON_HANDSHAKE_TIMEOUT:
            return "WiFi password incorrect or authentication failed";
        case WIFI_REASON_NO_AP_FOUND:
        case WIFI_REASON_NOT_AUTHED:
        case WIFI_REASON_NOT_ASSOCED:
            return "WiFi network unavailable or AP not found";
        case WIFI_REASON_BEACON_TIMEOUT:
        case WIFI_REASON_CONNECTION_FAIL:
            return "WiFi connection failed";
        default:
            return "WiFi connection error";
    }
}

static bool example_wifi_reconnect(void)
{
    bool ret;
    if (gl_sta_is_connecting && example_wifi_retry++ < EXAMPLE_WIFI_CONNECTION_MAXIMUM_RETRY) {
        BLUFI_INFO("BLUFI WiFi starts reconnection\n");
        gl_sta_is_connecting = (esp_wifi_connect() == ESP_OK);
        example_record_wifi_conn_info(EXAMPLE_INVALID_RSSI, EXAMPLE_INVALID_REASON);
        ret = true;
    } else {
        ret = false;
    }
    return ret;
}

static int softap_get_current_connection_number(void)
{
    esp_err_t ret;
    ret = esp_wifi_ap_get_sta_list(&gl_sta_list);
    if (ret == ESP_OK)
    {
        return gl_sta_list.num;
    }

    return 0;
}

static void ip_event_handler(void* arg, esp_event_base_t event_base,
                                int32_t event_id, void* event_data)
{
    wifi_mode_t mode;

    switch (event_id) {
    case IP_EVENT_STA_GOT_IP: {
        esp_blufi_extra_info_t info;

        if (wifi_event_group != NULL) {
            xEventGroupSetBits(wifi_event_group, CONNECTED_BIT);
        }
        esp_wifi_get_mode(&mode);

        memset(&info, 0, sizeof(esp_blufi_extra_info_t));
        memcpy(info.sta_bssid, gl_sta_bssid, 6);
        info.sta_bssid_set = true;
        info.sta_ssid = gl_sta_ssid;
        info.sta_ssid_len = gl_sta_ssid_len;
        gl_sta_got_ip = true;
        gl_sta_is_connecting = false;
        gl_ignore_next_disconnect_after_ip_timeout = false;
        gl_wifi_connect_start_time = 0; // 清除超时计时，连接成功
        if (ble_is_connected == true) {
            if(g_cbs.sta_config_cb) {
                g_cbs.sta_config_cb(&sta_config, g_cbs_arg);
            }
            esp_blufi_send_wifi_conn_report(mode, ESP_BLUFI_STA_CONN_SUCCESS, softap_get_current_connection_number(), &info);
        } else {
            BLUFI_INFO("BLUFI BLE is not connected yet\n");
        }
        break;
    }
    default:
        break;
    }
    return;
}

static void wifi_event_handler(void* arg, esp_event_base_t event_base,
                                int32_t event_id, void* event_data)
{
    wifi_event_sta_connected_t *event;
    wifi_event_sta_disconnected_t *disconnected_event;
    wifi_mode_t mode;

    switch (event_id) {
    case WIFI_EVENT_STA_START:
        /* Only connect after BLUFI has delivered SSID/password (avoid empty-config connect). */
        if (gl_wifi_config_received) {
            example_wifi_connect();
        }
        break;
    case WIFI_EVENT_STA_CONNECTED:
        gl_sta_connected = true;
        gl_sta_is_connecting = true; // AP 已连接，但仍需等待 DHCP GOT_IP
        event = (wifi_event_sta_connected_t*) event_data;
        memcpy(gl_sta_bssid, event->bssid, 6);
        memcpy(gl_sta_ssid, event->ssid, event->ssid_len);
        gl_sta_ssid_len = event->ssid_len;
        BLUFI_INFO("WiFi connected to SSID: %.*s", gl_sta_ssid_len, gl_sta_ssid);
        break;
    case WIFI_EVENT_STA_DISCONNECTED:
        disconnected_event = (wifi_event_sta_disconnected_t*) event_data;
        BLUFI_INFO("WiFi disconnected reason=%d (%s)", disconnected_event->reason, wifi_reason_to_string(disconnected_event->reason));
        if (gl_ignore_next_disconnect_after_ip_timeout) {
            gl_ignore_next_disconnect_after_ip_timeout = false;
            reset_wifi_connection_state();
            break;
        }
        /* Only handle reconnection during connecting */
        if (gl_sta_connected == false && example_wifi_reconnect() == false) {
            // 重试失败，记录错误信息
            example_record_wifi_conn_info(disconnected_event->rssi, disconnected_event->reason);
            
            // 如果BLE已连接，发送错误信息给设备端
            if (ble_is_connected && gl_wifi_config_received) {
                wifi_mode_t mode;
                esp_wifi_get_mode(&mode);
                
                // 判断错误类型
                const char* error_code = NULL;
                if (disconnected_event->reason == WIFI_REASON_AUTH_FAIL ||
                    disconnected_event->reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
                    disconnected_event->reason == WIFI_REASON_AUTH_EXPIRE ||
                    disconnected_event->reason == WIFI_REASON_HANDSHAKE_TIMEOUT ||
                    disconnected_event->reason == WIFI_REASON_ASSOC_FAIL) {
                    error_code = "WIFI_AUTH_FAILED";
                } else if (disconnected_event->reason == WIFI_REASON_NO_AP_FOUND ||
                           disconnected_event->reason == WIFI_REASON_NOT_AUTHED ||
                           disconnected_event->reason == WIFI_REASON_NOT_ASSOCED) {
                    error_code = "WIFI_NETWORK_UNAVAILABLE";
                } else {
                    error_code = "WIFI_CONNECTION_FAILED";
                }
                blufi_wificfg_send_error_message(error_code);
                
                // 发送连接失败报告
                esp_blufi_send_wifi_conn_report(mode, ESP_BLUFI_STA_CONN_FAIL, 
                                                softap_get_current_connection_number(), 
                                                &gl_sta_conn_info);
                
                // 调用错误回调
                if (g_cbs.error_cb) {
                    if (disconnected_event->reason == WIFI_REASON_AUTH_FAIL || 
                        disconnected_event->reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
                        disconnected_event->reason == WIFI_REASON_AUTH_EXPIRE ||
                        disconnected_event->reason == WIFI_REASON_HANDSHAKE_TIMEOUT ||
                        disconnected_event->reason == WIFI_REASON_ASSOC_FAIL) {
                        g_cbs.error_cb(BLUFI_ERROR_WIFI_PASSWORD_WRONG, error_code, g_cbs_arg);
                    } else if (disconnected_event->reason == WIFI_REASON_NO_AP_FOUND ||
                               disconnected_event->reason == WIFI_REASON_NOT_AUTHED ||
                               disconnected_event->reason == WIFI_REASON_NOT_ASSOCED) {
                        g_cbs.error_cb(BLUFI_ERROR_WIFI_NETWORK_UNAVAILABLE, error_code, g_cbs_arg);
                    } else {
                        g_cbs.error_cb(BLUFI_ERROR_WIFI_CONNECTION_FAILED, error_code, g_cbs_arg);
                    }
                }
            }
            
            // 重置连接状态，允许接收新的配置并重新尝试
            reset_wifi_connection_state();
            // 保持 gl_wifi_config_received = true，允许设备端重新发送配置
            // 这样设备端可以修改密码后重新尝试
        } else if (gl_sta_connected == true) {
            // 已连接后断开，重置状态
            reset_wifi_connection_state();
        }
        break;
    case WIFI_EVENT_AP_START:
        esp_wifi_get_mode(&mode);

        /* TODO: get config or information of softap, then set to report extra_info */
        if (ble_is_connected == true) {
            if (gl_sta_connected) {
                esp_blufi_extra_info_t info;
                memset(&info, 0, sizeof(esp_blufi_extra_info_t));
                memcpy(info.sta_bssid, gl_sta_bssid, 6);
                info.sta_bssid_set = true;
                info.sta_ssid = gl_sta_ssid;
                info.sta_ssid_len = gl_sta_ssid_len;
                esp_blufi_send_wifi_conn_report(mode, gl_sta_got_ip ? ESP_BLUFI_STA_CONN_SUCCESS : ESP_BLUFI_STA_NO_IP, softap_get_current_connection_number(), &info);
            } else if (gl_sta_is_connecting) {
                esp_blufi_send_wifi_conn_report(mode, ESP_BLUFI_STA_CONNECTING, softap_get_current_connection_number(), &gl_sta_conn_info);
            } else {
                esp_blufi_send_wifi_conn_report(mode, ESP_BLUFI_STA_CONN_FAIL, softap_get_current_connection_number(), &gl_sta_conn_info);
            }
        } else {
            BLUFI_INFO("BLUFI BLE is not connected yet\n");
        }
        break;
    case WIFI_EVENT_SCAN_DONE: {
        if (s_sync_scan_in_progress) {
            BLUFI_INFO("SCAN_DONE during blocking prefetch (handled by caller)");
            break;
        }
        if (gl_wifi_config_received || gl_sta_is_connecting) {
            BLUFI_INFO("Ignore WiFi list SCAN_DONE during STA config/connect");
            s_ble_scan_in_progress = false;
            s_live_scan_round = 0;
            if (s_ble_scan_timeout_task_handle != NULL) {
                vTaskDelete(s_ble_scan_timeout_task_handle);
                s_ble_scan_timeout_task_handle = NULL;
            }
            esp_wifi_clear_ap_list();
            break;
        }
        uint16_t apCount = 0;
        esp_wifi_scan_get_ap_num(&apCount);
        blufi_log_heap_for_ble("WIFI_EVENT_SCAN_DONE");

        if (apCount == 0) {
            BLUFI_INFO("Nothing AP found");
            esp_wifi_clear_ap_list();
            s_ble_scan_in_progress = false;
            if (s_ble_scan_timeout_task_handle != NULL) {
                vTaskDelete(s_ble_scan_timeout_task_handle);
                s_ble_scan_timeout_task_handle = NULL;
            }
            if (ble_is_connected) {
                esp_blufi_send_wifi_list(0, NULL);
                blufi_wificfg_send_custom((uint8_t *)"WIFI_LIST_EMPTY", strlen("WIFI_LIST_EMPTY"));
            }
            break;
        }
        if (!blufi_populate_cache_from_wifi_scan(/*reset_cache=*/false)) {
            s_ble_scan_in_progress = false;
            break;
        }
        /* 多轮实扫合并不同 SSID；未凑满则再扫一轮，否则立刻发给小程序。 */
        if (ble_is_connected &&
            s_wifi_list_count < BLUFI_WIFI_LIST_MAX_AP &&
            s_live_scan_round + 1 < BLUFI_WIFI_LIST_LIVE_SCAN_ROUNDS) {
            ++s_live_scan_round;
            wifi_scan_config_t scanConf = blufi_make_wifi_scan_config(/*ble_coexist=*/true);
            esp_err_t ret = esp_wifi_scan_start(&scanConf, false);
            if (ret == ESP_OK) {
                BLUFI_INFO("Re-scan for more SSIDs (have %d, live_round=%d)",
                           s_wifi_list_count, s_live_scan_round);
                break;
            }
            BLUFI_INFO("Re-scan start failed (%s), sending %d AP(s) now",
                       esp_err_to_name(ret), s_wifi_list_count);
        }
        if (ble_is_connected) {
            blufi_send_cached_wifi_list();
        } else {
            BLUFI_INFO("Scan done, cached %d AP(s), BLE not connected yet", s_wifi_list_count);
        }
        s_ble_scan_in_progress = false;
        s_live_scan_round = 0;
        if (s_ble_scan_timeout_task_handle != NULL) {
            vTaskDelete(s_ble_scan_timeout_task_handle);
            s_ble_scan_timeout_task_handle = NULL;
        }
        esp_wifi_scan_stop();
        break;
    }
    case WIFI_EVENT_AP_STACONNECTED: {
        // wifi_event_ap_staconnected_t* event = (wifi_event_ap_staconnected_t*) event_data;
        // BLUFI_INFO("station "MACSTR" join, AID=%d", MAC2STR(event->mac), event->aid);
        break;
    }
    case WIFI_EVENT_AP_STADISCONNECTED: {
        // wifi_event_ap_stadisconnected_t* event = (wifi_event_ap_stadisconnected_t*) event_data;
        // BLUFI_INFO("station "MACSTR" leave, AID=%d, reason=%d", MAC2STR(event->mac), event->aid, event->reason);
        break;
    }

    default:
        break;
    }
    return;
}

#ifdef CONFIG_EXAMPLE_USE_SC
static esp_blufi_callbacks_t example_callbacks = {
    .event_cb = example_event_callback,
    .negotiate_data_handler = blufi_dh_negotiate_data_handler,
    .encrypt_func = blufi_aes_encrypt,
    .decrypt_func = blufi_aes_decrypt,
    .checksum_func = blufi_crc_checksum,
};
#else
static esp_blufi_callbacks_t example_callbacks = {
    .event_cb = example_event_callback,
};
#endif

static void example_event_callback(esp_blufi_cb_event_t event, esp_blufi_cb_param_t *param)
{
    /* actually, should post to blufi_task handle the procedure,
     * now, as a example, we do it more simply */

    BLUFI_INFO("event: %d\n", event);

    switch (event) {
    case ESP_BLUFI_EVENT_INIT_FINISH:
        BLUFI_INFO("BLUFI init finish\n");

        esp_blufi_adv_start();
        BLUFI_INFO("BLUFI adv start called\n");
        break;
    case ESP_BLUFI_EVENT_DEINIT_FINISH:
        BLUFI_INFO("BLUFI deinit finish\n");
        break;
    case ESP_BLUFI_EVENT_BLE_CONNECT:
        BLUFI_INFO("BLUFI ble connect\n");
        ble_is_connected = true;
        if (!g_ble_suspended_for_https && !gl_sta_got_ip) {
            gl_wifi_config_received = false;
        }
        esp_blufi_adv_stop();
#ifdef CONFIG_EXAMPLE_USE_SC
        blufi_security_init();
#endif
        break;
    case ESP_BLUFI_EVENT_BLE_DISCONNECT:
        BLUFI_INFO("BLUFI ble disconnect\n");
        if (g_ble_suspended_for_https) {
            /* Intentional stack teardown for HTTPS; keep WiFi/BLUFI state. */
            ble_is_connected = false;
            break;
        }
        if (g_is_stopping) {
            ble_is_connected = false;
            reset_wifi_connection_state();
            gl_wifi_config_received = false;
#ifdef CONFIG_EXAMPLE_USE_SC
            blufi_security_deinit();
#endif
            break;
        }

        if (gl_sta_got_ip) {
            /* Phone may drop/reconnect BLUFI during OTA check. Keep the WiFi
             * state intact so OTA retries do not lose the already connected STA.
             */
            ble_is_connected = false;
#ifdef CONFIG_EXAMPLE_USE_SC
            blufi_security_deinit();
#endif
            esp_blufi_adv_start();
            break;
        }
        
        // 在BLE断开前，如果WiFi连接失败，尝试发送错误消息
        if (gl_sta_is_connecting && gl_wifi_config_received) {
            // WiFi is connecting but not yet successful, send failure code
            wifi_mode_t mode;
            esp_wifi_get_mode(&mode);
            esp_blufi_send_wifi_conn_report(mode, ESP_BLUFI_STA_CONN_FAIL, 
                                            softap_get_current_connection_number(), 
                                            &gl_sta_conn_info);
            blufi_wificfg_send_error_message("BLE_DISCONNECTED");
        }
        
        ble_is_connected = false;
        // 重置所有状态，允许重新连接时重新配网
        reset_wifi_connection_state();
        gl_wifi_config_received = false;  // 清除配置接收标志，需要重新接收配置
        
#ifdef CONFIG_EXAMPLE_USE_SC
        blufi_security_deinit();
#endif
        esp_blufi_adv_start();
        
        // 调用错误回调通知上层
        if (g_cbs.error_cb) {
            g_cbs.error_cb(BLUFI_ERROR_BLE_DISCONNECTED, "BLE disconnected", g_cbs_arg);
        }
        break;
    case ESP_BLUFI_EVENT_SET_WIFI_OPMODE:
        BLUFI_INFO("BLUFI Set WIFI opmode %d\n", param->wifi_mode.op_mode);
        ESP_ERROR_CHECK( esp_wifi_set_mode(param->wifi_mode.op_mode) );
        break;
    case ESP_BLUFI_EVENT_REQ_CONNECT_TO_AP:
        BLUFI_INFO("BLUFI request wifi connect to AP\n");
        /* there is no wifi callback when the device has already connected to this wifi
        so disconnect wifi before connection.
        */
        blufi_cancel_live_wifi_scan(true);
        // 重置之前的连接状态
        reset_wifi_connection_state();
        esp_wifi_disconnect();
        example_wifi_connect();
        break;
    case ESP_BLUFI_EVENT_REQ_DISCONNECT_FROM_AP:
        BLUFI_INFO("BLUFI request wifi disconnect from AP\n");
        esp_wifi_disconnect();
        break;
    case ESP_BLUFI_EVENT_REPORT_ERROR:
        BLUFI_ERROR("BLUFI report error, error code %d\n", param->report_error.state);
        esp_blufi_send_error_info(param->report_error.state);
        break;
    case ESP_BLUFI_EVENT_GET_WIFI_STATUS: {
        wifi_mode_t mode;
        esp_blufi_extra_info_t info;

        esp_wifi_get_mode(&mode);

        if (gl_sta_connected) {
            memset(&info, 0, sizeof(esp_blufi_extra_info_t));
            memcpy(info.sta_bssid, gl_sta_bssid, 6);
            info.sta_bssid_set = true;
            info.sta_ssid = gl_sta_ssid;
            info.sta_ssid_len = gl_sta_ssid_len;
            esp_blufi_send_wifi_conn_report(mode, gl_sta_got_ip ? ESP_BLUFI_STA_CONN_SUCCESS : ESP_BLUFI_STA_NO_IP, softap_get_current_connection_number(), &info);
        } else if (gl_sta_is_connecting) {
            esp_blufi_send_wifi_conn_report(mode, ESP_BLUFI_STA_CONNECTING, softap_get_current_connection_number(), &gl_sta_conn_info);
        } else {
            esp_blufi_send_wifi_conn_report(mode, ESP_BLUFI_STA_CONN_FAIL, softap_get_current_connection_number(), &gl_sta_conn_info);
        }
        BLUFI_INFO("BLUFI get wifi status from AP\n");

        break;
    }
    case ESP_BLUFI_EVENT_RECV_SLAVE_DISCONNECT_BLE:
        BLUFI_INFO("blufi close a gatt connection");
        esp_blufi_disconnect();
        break;
    case ESP_BLUFI_EVENT_DEAUTHENTICATE_STA:
        /* TODO */
        break;
	case ESP_BLUFI_EVENT_RECV_STA_BSSID:
        blufi_cancel_live_wifi_scan(true);
        memcpy(sta_config.sta.bssid, param->sta_bssid.bssid, 6);
        sta_config.sta.bssid_set = 1;
        esp_wifi_set_config(WIFI_IF_STA, &sta_config);
        BLUFI_INFO("Recv STA BSSID %s\n", sta_config.sta.ssid);
        break;
	case ESP_BLUFI_EVENT_RECV_STA_SSID:
        blufi_cancel_live_wifi_scan(true);
        if (param->sta_ssid.ssid_len >= sizeof(sta_config.sta.ssid)/sizeof(sta_config.sta.ssid[0])) {
            esp_blufi_send_error_info(ESP_BLUFI_DATA_FORMAT_ERROR);
            BLUFI_INFO("Invalid STA SSID\n");
            break;
        }
        // 接收到新的SSID，重置之前的连接状态，允许重新配网
        if (gl_wifi_config_received) {
            BLUFI_INFO("Received new SSID, resetting previous connection state");
            reset_wifi_connection_state();
            esp_wifi_disconnect();  // 断开当前连接
        }
        strncpy((char *)sta_config.sta.ssid, (char *)param->sta_ssid.ssid, param->sta_ssid.ssid_len);
        sta_config.sta.ssid[param->sta_ssid.ssid_len] = '\0';
        esp_wifi_set_config(WIFI_IF_STA, &sta_config);
        gl_wifi_config_received = true; // 标记已收到WiFi配置
        BLUFI_INFO("Recv STA SSID %s\n", sta_config.sta.ssid);
        break;
	case ESP_BLUFI_EVENT_RECV_STA_PASSWD:
        blufi_cancel_live_wifi_scan(true);
        if (param->sta_passwd.passwd_len >= sizeof(sta_config.sta.password)/sizeof(sta_config.sta.password[0])) {
            esp_blufi_send_error_info(ESP_BLUFI_DATA_FORMAT_ERROR);
            BLUFI_INFO("Invalid STA PASSWORD\n");
            break;
        }
        // 接收到新的密码，如果之前连接失败，重置状态允许重新尝试
        if (gl_wifi_config_received && (gl_sta_is_connecting || !gl_sta_connected)) {
            BLUFI_INFO("Received new password, resetting connection state for retry");
            reset_wifi_connection_state();
            esp_wifi_disconnect();  // 断开当前连接
        }
        strncpy((char *)sta_config.sta.password, (char *)param->sta_passwd.passwd, param->sta_passwd.passwd_len);
        sta_config.sta.password[param->sta_passwd.passwd_len] = '\0';
        esp_wifi_set_config(WIFI_IF_STA, &sta_config);
        gl_wifi_config_received = true; // 标记已收到WiFi配置
        BLUFI_INFO("Recv STA PASSWORD len=%d\n", param->sta_passwd.passwd_len);
        break;
	case ESP_BLUFI_EVENT_RECV_SOFTAP_SSID:
        if (param->softap_ssid.ssid_len >= sizeof(ap_config.ap.ssid)/sizeof(ap_config.ap.ssid[0])) {
            esp_blufi_send_error_info(ESP_BLUFI_DATA_FORMAT_ERROR);
            BLUFI_INFO("Invalid SOFTAP SSID\n");
            break;
        }
        strncpy((char *)ap_config.ap.ssid, (char *)param->softap_ssid.ssid, param->softap_ssid.ssid_len);
        ap_config.ap.ssid[param->softap_ssid.ssid_len] = '\0';
        ap_config.ap.ssid_len = param->softap_ssid.ssid_len;
        esp_wifi_set_config(WIFI_IF_AP, &ap_config);
        BLUFI_INFO("Recv SOFTAP SSID %s, ssid len %d\n", ap_config.ap.ssid, ap_config.ap.ssid_len);
        break;
	case ESP_BLUFI_EVENT_RECV_SOFTAP_PASSWD:
        if (param->softap_passwd.passwd_len >= sizeof(ap_config.ap.password)/sizeof(ap_config.ap.password[0])) {
            esp_blufi_send_error_info(ESP_BLUFI_DATA_FORMAT_ERROR);
            BLUFI_INFO("Invalid SOFTAP PASSWD\n");
            break;
        }
        strncpy((char *)ap_config.ap.password, (char *)param->softap_passwd.passwd, param->softap_passwd.passwd_len);
        ap_config.ap.password[param->softap_passwd.passwd_len] = '\0';
        esp_wifi_set_config(WIFI_IF_AP, &ap_config);
        BLUFI_INFO("Recv SOFTAP PASSWORD %s len = %d\n", ap_config.ap.password, param->softap_passwd.passwd_len);
        break;
	case ESP_BLUFI_EVENT_RECV_SOFTAP_MAX_CONN_NUM:
        if (param->softap_max_conn_num.max_conn_num > 4) {
            return;
        }
        ap_config.ap.max_connection = param->softap_max_conn_num.max_conn_num;
        esp_wifi_set_config(WIFI_IF_AP, &ap_config);
        BLUFI_INFO("Recv SOFTAP MAX CONN NUM %d\n", ap_config.ap.max_connection);
        break;
	case ESP_BLUFI_EVENT_RECV_SOFTAP_AUTH_MODE:
        if (param->softap_auth_mode.auth_mode >= WIFI_AUTH_MAX) {
            return;
        }
        ap_config.ap.authmode = param->softap_auth_mode.auth_mode;
        esp_wifi_set_config(WIFI_IF_AP, &ap_config);
        BLUFI_INFO("Recv SOFTAP AUTH MODE %d\n", ap_config.ap.authmode);
        break;
	case ESP_BLUFI_EVENT_RECV_SOFTAP_CHANNEL:
        if (param->softap_channel.channel > 13) {
            return;
        }
        ap_config.ap.channel = param->softap_channel.channel;
        esp_wifi_set_config(WIFI_IF_AP, &ap_config);
        BLUFI_INFO("Recv SOFTAP CHANNEL %d\n", ap_config.ap.channel);
        break;
    case ESP_BLUFI_EVENT_GET_WIFI_LIST:{
        BLUFI_INFO("GET_WIFI_LIST");
        if (gl_sta_got_ip) {
            wifi_mode_t mode;
            esp_blufi_extra_info_t info;
            esp_wifi_get_mode(&mode);
            memset(&info, 0, sizeof(esp_blufi_extra_info_t));
            memcpy(info.sta_bssid, gl_sta_bssid, 6);
            info.sta_bssid_set = true;
            info.sta_ssid = gl_sta_ssid;
            info.sta_ssid_len = gl_sta_ssid_len;
            esp_blufi_send_wifi_conn_report(mode, ESP_BLUFI_STA_CONN_SUCCESS,
                                            softap_get_current_connection_number(), &info);
            BLUFI_INFO("Ignore WiFi list scan after STA got IP");
            break;
        }
        if (gl_wifi_config_received || gl_sta_is_connecting) {
            wifi_mode_t mode;
            esp_wifi_get_mode(&mode);
            esp_blufi_send_wifi_conn_report(mode,
                                            gl_sta_is_connecting ? ESP_BLUFI_STA_CONNECTING : ESP_BLUFI_STA_CONN_FAIL,
                                            softap_get_current_connection_number(),
                                            &gl_sta_conn_info);
            BLUFI_INFO("Ignore WiFi list scan during STA config/connect");
            break;
        }
        if (s_ble_scan_in_progress) {
            BLUFI_INFO("WiFi scan already running, wait for SCAN_DONE");
            break;
        }

        if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < 2048) {
            BLUFI_ERROR("Internal RAM too low to scan/send WiFi list");
            if (!blufi_send_cached_wifi_list()) {
                esp_blufi_send_error_info(ESP_BLUFI_WIFI_SCAN_FAIL);
                blufi_wificfg_send_custom((uint8_t *)"WIFI_LIST_LOW_MEMORY", strlen("WIFI_LIST_LOW_MEMORY"));
            }
            break;
        }

        esp_wifi_set_mode(WIFI_MODE_STA);
        blufi_reset_wifi_scan_state(false);

        s_live_scan_round = 0;
        wifi_scan_config_t scanConf = blufi_make_wifi_scan_config(/*ble_coexist=*/true);
        esp_err_t ret = esp_wifi_scan_start(&scanConf, false);
        if (ret != ESP_OK) {
            BLUFI_ERROR("BLUFI wifi scan fail: %s", esp_err_to_name(ret));
            if (s_wifi_list_count > 0 && s_wifi_list_cache) {
                BLUFI_INFO("Serving cached WiFi list after scan start failed (%d AP)", s_wifi_list_count);
                blufi_send_cached_wifi_list();
            } else {
                esp_blufi_send_error_info(ESP_BLUFI_WIFI_SCAN_FAIL);
            }
        } else {
            s_ble_scan_in_progress = true;
            if (s_ble_scan_timeout_task_handle == NULL) {
                xTaskCreate(blufi_ble_scan_timeout_task, "blufi_scan_to", 2048, NULL, 4,
                            &s_ble_scan_timeout_task_handle);
            }
            BLUFI_INFO("Live WiFi scan started for BLUFI list (prefetch_cached=%d)", s_wifi_list_count);
        }
        break;
    }
    case ESP_BLUFI_EVENT_RECV_CUSTOM_DATA:
        BLUFI_INFO("Recv Custom Data %" PRIu32 "\n", param->custom_data.data_len);
        // ESP_LOG_BUFFER_HEX("Custom Data", param->custom_data.data, param->custom_data.data_len);
        if(g_cbs.custom_data_cb) {
            g_cbs.custom_data_cb(param->custom_data.data, param->custom_data.data_len, g_cbs_arg);
        }
        break;
	case ESP_BLUFI_EVENT_RECV_USERNAME:
        /* Not handle currently */
        break;
	case ESP_BLUFI_EVENT_RECV_CA_CERT:
        /* Not handle currently */
        break;
	case ESP_BLUFI_EVENT_RECV_CLIENT_CERT:
        /* Not handle currently */
        break;
	case ESP_BLUFI_EVENT_RECV_SERVER_CERT:
        /* Not handle currently */
        break;
	case ESP_BLUFI_EVENT_RECV_CLIENT_PRIV_KEY:
        /* Not handle currently */
        break;;
	case ESP_BLUFI_EVENT_RECV_SERVER_PRIV_KEY:
        /* Not handle currently */
        break;
    default:
        break;
    }
}

esp_err_t blufi_wificfg_send_custom(uint8_t *data, size_t len) {
    if(ble_is_connected == false){
        BLUFI_ERROR("BLUFI BLE is not connected yet");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = esp_blufi_send_custom_data((uint8_t *)data, len);
    if(err != ESP_OK){
        BLUFI_ERROR("BLUFI send custom failed: %s", esp_err_to_name(err));
        return err;
    }
    BLUFI_INFO("BLUFI send custom success");
    return ESP_OK;
}

esp_err_t blufi_wificfg_send_error_message(const char *error_msg) {
    if (error_msg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    // Directly send the given error code string (already in unified format like OTA_CHECK_TIMEOUT)
    return blufi_wificfg_send_custom((uint8_t*)error_msg, strlen(error_msg));
}

bool blufi_wificfg_is_ble_connected(void) {
    return ble_is_connected;
}

esp_err_t blufi_wificfg_start(bool init_wifi, char *device_name, blufi_wificfg_cbs_t cbs, void *cbs_arg)
{
    esp_err_t ret;

    if (g_is_started && !g_is_stopping) {
        BLUFI_INFO("BLUFI already started, ignore duplicate start");
        return ESP_OK;
    }

    if (init_wifi)
    {
        esp_err_t nif_err = esp_netif_init();
        if (nif_err != ESP_OK && nif_err != ESP_ERR_INVALID_STATE) {
            ESP_ERROR_CHECK(nif_err);
        }
        esp_netif_t *sta_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (sta_netif == NULL) {
            sta_netif = esp_netif_create_default_wifi_sta();
            assert(sta_netif);
        }
#ifdef CONFIG_ESP_WIFI_SOFTAP_SUPPORT
        esp_netif_t *ap_netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
        if (ap_netif == NULL) {
            ap_netif = esp_netif_create_default_wifi_ap();
            assert(ap_netif);
        }
#endif

        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        esp_err_t w_err = esp_wifi_init(&cfg);
        if (w_err == ESP_ERR_INVALID_STATE) {
            /* WiFi already initialized by WifiManager */
        } else {
            ESP_ERROR_CHECK(w_err);
        }

        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        esp_err_t start_err = esp_wifi_start();
        if (start_err != ESP_OK && start_err != ESP_ERR_INVALID_STATE) {
            ESP_ERROR_CHECK(start_err);
        }
    }

    memset(&sta_config, 0, sizeof(sta_config));
    memset(&ap_config, 0, sizeof(ap_config));

    g_is_stopping = false;

    /* Prefetch BEFORE BLE fragments internal SRAM and commonly causes
     * BLE_ERR_MEM_CAPACITY (hci 0x207) when enabling advertising. Start BLE
     * first; do at most one coexist scan afterwards if heap allows. */
    blufi_reclaim_wifi_scan_memory();
    vTaskDelay(pdMS_TO_TICKS(100));

    wifi_event_group = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &ip_event_handler, NULL));
    
    // 创建超时检查任务
    if (g_timeout_task_handle == NULL) {
        xTaskCreate(wifi_connection_timeout_task, "wifi_timeout", 2048, NULL, 5, &g_timeout_task_handle);
    }

    blufi_log_heap_for_ble("before BLE controller init");
    {
        size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        if (largest < 49152) {
            BLUFI_INFO("Low largest_internal=%u, reclaim WiFi scan + wait for compaction",
                       (unsigned)largest);
            blufi_reclaim_wifi_scan_memory();
            vTaskDelay(pdMS_TO_TICKS(500));
            blufi_log_heap_for_ble("after compaction wait");
        }
    }
#if CONFIG_BT_CONTROLLER_ENABLED || !CONFIG_BT_NIMBLE_ENABLED
    ret = esp_blufi_controller_init();
    if (ret) {
        BLUFI_ERROR("%s BLUFI controller init failed: %s\n", __func__, esp_err_to_name(ret));
        return ESP_FAIL;
    }
#endif
    esp_blufi_set_device_name(device_name);

    ret = esp_blufi_host_and_cb_init(&example_callbacks);
    if (ret) {
        BLUFI_ERROR("%s initialise failed: %s\n", __func__, esp_err_to_name(ret));
        return ESP_FAIL;
    }

    g_cbs = cbs;
    g_cbs_arg = cbs_arg;
    g_is_started = true;
    g_is_stopping = false;

    const bool adv_ok = blufi_wait_and_ensure_adv();

    /* Prefetch only when BLE is discoverable; live scan still covers GET_WIFI_LIST. */
    if (adv_ok) {
        size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        if (largest >= 24576) {
            esp_err_t prefetch_ret = blufi_wificfg_prefetch_wifi_list();
            if (prefetch_ret != ESP_OK) {
                BLUFI_INFO("WiFi list prefetch failed: %s", esp_err_to_name(prefetch_ret));
            }
            blufi_reclaim_wifi_scan_memory();
            if (!blufi_adv_is_active()) {
                BLUFI_INFO("Adv dropped after prefetch, restart");
                esp_blufi_adv_start();
                (void)blufi_wait_and_ensure_adv();
            }
        } else {
            BLUFI_INFO("Skip WiFi prefetch (largest_internal=%u), rely on live scan",
                       (unsigned)largest);
        }
    } else {
        BLUFI_INFO("Skip WiFi prefetch because advertising is inactive");
    }

    return ESP_OK;
}

esp_err_t blufi_wificfg_suspend_ble(void)
{
    BLUFI_INFO("Suspend BLE for HTTPS (WiFi stays up)");
    blufi_log_heap_for_ble("before BLE suspend");

#if CONFIG_BT_CONTROLLER_ENABLED || !CONFIG_BT_NIMBLE_ENABLED
    esp_err_t ret = esp_blufi_host_deinit();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        BLUFI_ERROR("blufi host deinit: %s", esp_err_to_name(ret));
        return ret;
    }
    ret = esp_blufi_controller_deinit();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        BLUFI_ERROR("blufi controller deinit: %s", esp_err_to_name(ret));
        return ret;
    }
#endif
    ble_is_connected = false;
    g_ble_suspended_for_https = true;
    blufi_log_heap_for_ble("after BLE suspend");
    return ESP_OK;
}

esp_err_t blufi_wificfg_resume_ble(char *device_name)
{
    esp_err_t ret;

    BLUFI_INFO("Resume BLE after HTTPS");
#if CONFIG_BT_CONTROLLER_ENABLED || !CONFIG_BT_NIMBLE_ENABLED
    ret = esp_blufi_controller_init();
    if (ret != ESP_OK) {
        BLUFI_ERROR("controller init: %s", esp_err_to_name(ret));
        g_ble_suspended_for_https = false;
        return ret;
    }
#endif
    esp_blufi_set_device_name(device_name);
    ret = esp_blufi_host_and_cb_init(&example_callbacks);
    if (ret != ESP_OK) {
        BLUFI_ERROR("host init: %s", esp_err_to_name(ret));
        g_ble_suspended_for_https = false;
        return ret;
    }
    g_ble_suspended_for_https = false;
    return ESP_OK;
}

bool blufi_wificfg_wait_ble_connected(int timeout_ms)
{
    int waited = 0;
    while (!ble_is_connected && waited < timeout_ms) {
        vTaskDelay(pdMS_TO_TICKS(200));
        waited += 200;
    }
    if (ble_is_connected) {
        BLUFI_INFO("BLE connected after %d ms", waited);
        return true;
    }
    BLUFI_INFO("BLE not connected within %d ms", timeout_ms);
    return false;
}

esp_err_t blufi_wificfg_prefetch_wifi_list(void)
{
    /* Prefer calling after BLE is advertising. Use coexist scan timings. */
    BLUFI_INFO("Prefetch WiFi list (coexist with BLE)");
    blufi_log_heap_for_ble("prefetch start");

    blufi_reset_wifi_scan_state(false);
    for (int round = 0; round < BLUFI_WIFI_LIST_SCAN_ROUNDS; ++round) {
        wifi_scan_config_t scanConf = blufi_make_wifi_scan_config(/*ble_coexist=*/true);
        s_sync_scan_in_progress = true;
        esp_err_t ret = esp_wifi_scan_start(&scanConf, true);
        if (ret != ESP_OK) {
            s_sync_scan_in_progress = false;
            blufi_reset_wifi_scan_state(false);
            BLUFI_ERROR("Prefetch scan round %d failed: %s", round, esp_err_to_name(ret));
            if (round == 0) {
                return ret;
            }
            break;
        }
        if (!blufi_populate_cache_from_wifi_scan(/*reset_cache=*/(round == 0))) {
            s_sync_scan_in_progress = false;
            return ESP_ERR_NO_MEM;
        }
        s_sync_scan_in_progress = false;
        esp_wifi_scan_stop();
        BLUFI_INFO("Prefetch round %d cached %d AP(s)", round, s_wifi_list_count);
        if (s_wifi_list_count >= BLUFI_WIFI_LIST_MAX_AP) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(150));
    }
    BLUFI_INFO("Prefetch cached %d AP(s)", s_wifi_list_count);
    blufi_log_heap_for_ble("prefetch done");
    return ESP_OK;
}

void blufi_wificfg_release_wifi_list_cache(void)
{
    blufi_free_wifi_list_cache();
}

void blufi_wificfg_release_runtime_cache(void)
{
    blufi_free_wifi_list_cache();
    esp_wifi_scan_stop();
    esp_wifi_clear_ap_list();
    if (s_ble_scan_timeout_task_handle != NULL) {
        vTaskDelete(s_ble_scan_timeout_task_handle);
        s_ble_scan_timeout_task_handle = NULL;
    }
    if (g_timeout_task_handle != NULL) {
        vTaskDelete(g_timeout_task_handle);
        g_timeout_task_handle = NULL;
    }
    if (wifi_event_group != NULL) {
        vEventGroupDelete(wifi_event_group);
        wifi_event_group = NULL;
    }
    BLUFI_INFO("Released BLUFI provisioning runtime cache/tasks after got IP");
    blufi_log_heap_for_ble("after runtime cache release");
}

bool blufi_wificfg_is_stopping(void)
{
    return g_is_stopping;
}

esp_err_t blufi_wificfg_stop(void){
    esp_err_t ret;
    g_is_stopping = true;
    g_ble_suspended_for_https = false;
    blufi_free_wifi_list_cache();

    // 删除超时检查任务
    if (g_timeout_task_handle != NULL) {
        vTaskDelete(g_timeout_task_handle);
        g_timeout_task_handle = NULL;
    }
    if (s_ble_scan_timeout_task_handle != NULL) {
        vTaskDelete(s_ble_scan_timeout_task_handle);
        s_ble_scan_timeout_task_handle = NULL;
    }

    if (wifi_event_group) {
        vEventGroupDelete(wifi_event_group);
        wifi_event_group = NULL;
    }

    esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler);
    esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &ip_event_handler);
    
    // 完全重置所有状态
    reset_wifi_connection_state();
    gl_wifi_config_received = false;
    ble_is_connected = false;
    g_is_started = false;

#if CONFIG_BT_CONTROLLER_ENABLED || !CONFIG_BT_NIMBLE_ENABLED
    ret = esp_blufi_controller_deinit();
    if (ret) {
        BLUFI_ERROR("%s BLUFI controller init failed: %s\n", __func__, esp_err_to_name(ret));
        return ESP_FAIL;
    }
#endif

    ret = esp_blufi_host_deinit();
    return ret;
}
#endif
