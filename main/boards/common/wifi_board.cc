#include "wifi_board.h"

#include "display.h"
#include "display/vocat_ui_display.h"
#include "application.h"
#include "audio_service.h"
#include "audio/audio_codec.h"
#include "esp32_music.h"
#include "system_info.h"
#include "settings.h"
#include "psram_task.h"
#include "assets/lang_config.h"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_event.h>
#include <esp_netif.h>
#include <esp_network.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <esp_heap_caps.h>
#include <esp_tls.h>
#include <atomic>
#include <cinttypes>
#include <cstddef>
#include <cstring>
#include <memory>
#include <utility>

#include <font_awesome.h>
#include <wifi_manager.h>
#include <wifi_station.h>
#include <ssid_manager.h>

#ifdef CONFIG_USE_BLUFI_NET_CONFIGURING
#include "blufi_wificfg.h"
#include "ota.h"
#include "protocol.h"
#include "mqtt_protocol.h"
#include "websocket_protocol.h"
#endif

static const char *TAG = "WifiBoard";

// Connection timeout in seconds
static constexpr int CONNECT_TIMEOUT_SEC = 60;
static constexpr uint32_t WIFI_CONFIG_PROMPT_MIN_PLAY_MS =
    1500;
static constexpr const char* kForceBlufiClearListKey = "blufi_clr";
static std::atomic<bool> s_hotspot_reboot_scheduled{false};

static void RebootTimerCallback(void* arg) {
    esp_restart();
}

static void ScheduleProvisioningReboot(const char* timer_name)
{
    ESP_LOGI(TAG, "Scheduling reboot in 3s...");
    esp_timer_handle_t reboot_timer = nullptr;
    const esp_timer_create_args_t reboot_args = {
        .callback = &RebootTimerCallback,
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = timer_name,
        .skip_unhandled_events = true,
    };
    esp_err_t timer_err = esp_timer_create(&reboot_args, &reboot_timer);
    if (timer_err != ESP_OK || reboot_timer == nullptr) {
        ESP_LOGE(TAG, "reboot timer create failed: %s", esp_err_to_name(timer_err));
        vTaskDelay(pdMS_TO_TICKS(3000));
        esp_restart();
        return;
    }
    esp_timer_start_once(reboot_timer, 3000000);
}

static void LogInternalHeap(const char* where) {
    ESP_LOGI(TAG, "%s: internal free=%u, largest_block=%u",
             where,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
}

/** Light RAM trim before first WiFi driver init at boot. */
static void PrepareRamForWifiInit() {
    auto& app = Application::GetInstance();
    auto& board = Board::GetInstance();
    app.GetAudioService().EnableWakeWordDetection(false);
    app.GetAudioService().ReleaseResourcesForBlufiProvisioning();
    board.SetAudioAnalysisMode(AudioAnalysisMode::DISABLED);
    if (auto* ui = vocat::GetVocatUiDisplay(board.GetDisplay())) {
        ui->TrimForBlufiProvisioning();
    }
    vTaskDelay(pdMS_TO_TICKS(200));
    LogInternalHeap("before WiFi init");
}

#ifdef CONFIG_USE_BLUFI_NET_CONFIGURING
static void PrepareRamForBlufiProvisioning();
#endif

static bool EnsureWifiManagerReady(WifiManager& wifi_manager, const WifiManagerConfig& config) {
    if (wifi_manager.IsInitialized()) {
        return true;
    }

    PrepareRamForWifiInit();
    if (wifi_manager.Initialize(config)) {
        return true;
    }

    ESP_LOGW(TAG, "WiFi init failed, releasing driver and retrying after RAM prep");
    wifi_manager.ReleaseDriverForBlufi();
    vTaskDelay(pdMS_TO_TICKS(300));
#ifdef CONFIG_USE_BLUFI_NET_CONFIGURING
    PrepareRamForBlufiProvisioning();
#else
    PrepareRamForWifiInit();
#endif
    if (wifi_manager.Initialize(config)) {
        return true;
    }

    wifi_manager.ReleaseDriverForBlufi();
    return false;
}

#ifdef CONFIG_USE_BLUFI_NET_CONFIGURING
static std::atomic<bool> s_blufi_config_running{false};

static bool EstablishServerHandshakeBeforeReboot(Ota& ota) {
    std::unique_ptr<Protocol> protocol;
    if (ota.HasMqttConfig()) {
        protocol = std::make_unique<MqttProtocol>();
    } else if (ota.HasWebsocketConfig()) {
        protocol = std::make_unique<WebsocketProtocol>();
    } else {
        ESP_LOGW(TAG, "No protocol config from OTA, skip pre-reboot server handshake");
        return false;
    }

    ESP_LOGI(TAG, "Starting pre-reboot server handshake");
    if (!protocol->Start()) {
        ESP_LOGE(TAG, "Pre-reboot protocol start failed");
        return false;
    }

    if (!protocol->OpenAudioChannel()) {
        ESP_LOGE(TAG, "Pre-reboot server hello failed");
        return false;
    }

    ESP_LOGI(TAG, "Pre-reboot server handshake completed, session_id=%s",
             protocol->session_id().c_str());
    protocol->CloseAudioChannel();
    return true;
}

/** Release runtime resources before BLUFI (hot enter from idle has ~40KB less internal than cold boot). */
static void PrepareRamForBlufiProvisioning() {
    auto& app = Application::GetInstance();
    auto& board = Board::GetInstance();
    app.GetAudioService().EnableWakeWordDetection(false);
    app.GetAudioService().EnableVoiceProcessing(false);
    app.GetAudioService().ReleaseResourcesForBlufiProvisioning();
    app.ResetProtocol();
    if (auto* esp_music = dynamic_cast<Esp32Music*>(board.GetMusic())) {
        esp_music->CancelAndJoinCurrentMusicDownload();
    }
    if (auto* music = board.GetMusic()) {
        if (music->MusicPlaying() || music->IsDownloading() || music->IsRequestingMusic()) {
            music->StopStreaming();
        }
    }
    if (auto* codec = board.GetAudioCodec()) {
        codec->EnableInput(false);
        codec->EnableOutput(false);
    }
    board.SetAudioAnalysisMode(AudioAnalysisMode::DISABLED);
    board.ReleaseDoaForBlufiProvisioning();
    WifiManager::GetInstance().ReleaseDriverForBlufi();
    if (auto* ui = vocat::GetVocatUiDisplay(board.GetDisplay())) {
        ui->ShowSettingsPage(false);
        if (!ui->TrimForBlufiProvisioning()) {
            ESP_LOGW(TAG, "TrimForBlufiProvisioning failed");
        }
    }
    vTaskDelay(pdMS_TO_TICKS(300));
    LogInternalHeap("before BLUFI start");
}

static void PrepareRamForOta() {
    auto& app = Application::GetInstance();
    auto& board = Board::GetInstance();
    if (auto* esp_music = dynamic_cast<Esp32Music*>(board.GetMusic())) {
        esp_music->CancelAndJoinCurrentMusicDownload();
    }
    if (auto* music = board.GetMusic()) {
        const bool music_active = music->MusicPlaying() || music->IsDownloading() || music->IsRequestingMusic();
        if (music_active) {
            ESP_LOGI(TAG, "Stop music resources before OTA check");
            music->StopStreaming();
        }
    }
    app.GetAudioService().EnableWakeWordDetection(false);
    app.GetAudioService().EnableVoiceProcessing(false);
    if (auto* codec = board.GetAudioCodec()) {
        codec->EnableInput(false);
        codec->EnableOutput(false);
    }
    blufi_wificfg_release_runtime_cache();
    if (auto display = Board::GetInstance().GetDisplay()) {
        display->ReleaseWifiQrUi();
    }
    esp_wifi_set_ps(WIFI_PS_NONE);
    LogInternalHeap("before OTA prep");
    vTaskDelay(pdMS_TO_TICKS(500));
}

static void SendBlufiStatusIfConnected(const char* status) {
    if (status == nullptr || !blufi_wificfg_is_ble_connected()) {
        return;
    }
    esp_err_t ret = blufi_wificfg_send_custom((uint8_t*)status, strlen(status));
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "Sent BLUFI status: %s", status);
        vTaskDelay(pdMS_TO_TICKS(200));
    } else {
        ESP_LOGW(TAG, "Failed to send BLUFI status %s: %s", status, esp_err_to_name(ret));
    }
}

static void WaitForProvisioningPromptDone(AudioService& audio_service)
{
    const int64_t start_us = esp_timer_get_time();
    const bool drained = audio_service.WaitForPlaybackQueueEmpty(12000);
    const int64_t elapsed_ms = (esp_timer_get_time() - start_us) / 1000;
    if (!drained) {
        ESP_LOGW(TAG, "Provisioning prompt drain timed out after %" PRId64 " ms", elapsed_ms);
        return;
    }

    if (elapsed_ms < WIFI_CONFIG_PROMPT_MIN_PLAY_MS) {
        const uint32_t tail_ms = WIFI_CONFIG_PROMPT_MIN_PLAY_MS - static_cast<uint32_t>(elapsed_ms);
        ESP_LOGI(TAG, "Provisioning prompt queue drained in %" PRId64 " ms, keep output for %u ms",
                 elapsed_ms, static_cast<unsigned>(tail_ms));
        vTaskDelay(pdMS_TO_TICKS(tail_ms));
    } else {
        ESP_LOGI(TAG, "Provisioning prompt drained in %" PRId64 " ms", elapsed_ms);
    }
    vTaskDelay(pdMS_TO_TICKS(300));
}

static void BlufiGotIpHandler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    auto* got_ip_flag = static_cast<std::atomic<bool>*>(arg);
    got_ip_flag->store(true, std::memory_order_release);
    auto got_ip = static_cast<ip_event_got_ip_t*>(event_data);
    ESP_LOGI(TAG, "Got IP: " IPSTR ", netmask: " IPSTR ", gw: " IPSTR,
             IP2STR(&got_ip->ip_info.ip),
             IP2STR(&got_ip->ip_info.netmask),
             IP2STR(&got_ip->ip_info.gw));
}

#endif

static void ClearManualReconfigWifiList() {
    auto& ssid_manager = SsidManager::GetInstance();
    const auto old_count = ssid_manager.GetSsidList().size();
    ssid_manager.Clear();
    ESP_LOGI(TAG, "Manual WiFi reconfig: cleared saved SSID list (%u entries)",
             static_cast<unsigned>(old_count));

    esp_wifi_scan_stop();
    esp_wifi_clear_ap_list();
#ifdef CONFIG_USE_BLUFI_NET_CONFIGURING
    blufi_wificfg_release_wifi_list_cache();
#endif
}

static void DrainStationStateBeforeBlufi()
{
    auto& wifi_manager = WifiManager::GetInstance();
    wifi_manager.StopStation();
    esp_wifi_scan_stop();
    esp_wifi_clear_ap_list();
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(300));
}

WifiBoard::WifiBoard() {
    // Create connection timeout timer
    esp_timer_create_args_t timer_args = {
        .callback = OnWifiConnectTimeout,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "wifi_connect_timer",
        .skip_unhandled_events = true
    };
    esp_timer_create(&timer_args, &connect_timer_);
}

WifiBoard::~WifiBoard() {
    if (connect_timer_) {
        esp_timer_stop(connect_timer_);
        esp_timer_delete(connect_timer_);
    }
}

std::string WifiBoard::GetBoardType() {
    return "wifi";
}

void WifiBoard::RegisterWifiManagerEventCallback() {
    WifiManager::GetInstance().SetEventCallback([this](WifiEvent event, const std::string& data) {
        switch (event) {
            case WifiEvent::Scanning:
                OnNetworkEvent(NetworkEvent::Scanning);
                break;
            case WifiEvent::Connecting:
                OnNetworkEvent(NetworkEvent::Connecting, data);
                break;
            case WifiEvent::Connected:
                OnNetworkEvent(NetworkEvent::Connected, data);
                break;
            case WifiEvent::Disconnected:
                OnNetworkEvent(NetworkEvent::Disconnected);
                break;
            case WifiEvent::ConfigModeEnter:
                OnNetworkEvent(NetworkEvent::WifiConfigModeEnter);
                break;
            case WifiEvent::ConfigModeExit:
                OnNetworkEvent(NetworkEvent::WifiConfigModeExit);
                break;
        }
    });
}

void WifiBoard::HandleHotspotProvisioningComplete() {
#ifdef CONFIG_USE_HOTSPOT_WIFI_PROVISIONING
    if (SsidManager::GetInstance().GetSsidList().empty()) {
        ESP_LOGW(TAG, "Hotspot provisioning exit ignored: no saved SSID");
        return;
    }
    if (s_hotspot_reboot_scheduled.exchange(true, std::memory_order_acq_rel)) {
        ESP_LOGI(TAG, "Hotspot reboot already scheduled, skip duplicate");
        return;
    }
    ESP_LOGI(TAG, "Hotspot WiFi configuration completed, reboot required");
    ScheduleProvisioningReboot("hotspot_reboot");
    if (auto display = Board::GetInstance().GetDisplay()) {
        ESP_LOGI(TAG, "ShowSuccessScreen after hotspot provisioning");
        display->ShowSuccessScreen(Lang::Strings::PROVISIONING_SUCCESS);
    }
#endif
}

void WifiBoard::StartNetwork() {
#if CONFIG_ESP_WIFI_STATIC_TX_BUFFER
    ESP_LOGI(TAG, "WiFi TX: static_num=%d cache_tx=%d (PSRAM WiFi/LWIP alloc)",
             CONFIG_ESP_WIFI_STATIC_TX_BUFFER_NUM,
#if defined(CONFIG_ESP_WIFI_CACHE_TX_BUFFER_NUM)
             CONFIG_ESP_WIFI_CACHE_TX_BUFFER_NUM
#else
             0
#endif
    );
#if CONFIG_ESP_WIFI_STATIC_TX_BUFFER_NUM > 10
    ESP_LOGW(TAG, "Static TX NUM=%d is high for VoCat SRAM; prefer 8 + CACHE_TX=32",
             CONFIG_ESP_WIFI_STATIC_TX_BUFFER_NUM);
#endif
#endif
    auto& ssid_manager = SsidManager::GetInstance();
    const bool have_ssid = !ssid_manager.GetSsidList().empty();

    {
        Settings settings("wifi", true);
        if (settings.GetInt("force_blufi", 0) == 1) {
            settings.SetInt("force_blufi", 0);
            const bool clear_wifi_list = settings.GetInt(kForceBlufiClearListKey, 0) == 1;
            settings.SetInt(kForceBlufiClearListKey, 0);
            ESP_LOGI(TAG, "force_blufi: enter BLUFI provisioning after reboot");
            in_config_mode_ = true;
            RegisterWifiManagerEventCallback();
            vTaskDelay(pdMS_TO_TICKS(1500));
            StartWifiConfigMode(clear_wifi_list);
            return;
        }
    }

    auto& wifi_manager = WifiManager::GetInstance();
    WifiManagerConfig config;
    config.ssid_prefix = "Cyber-Ai";
    config.language = Lang::CODE;

    if (!have_ssid) {
        ESP_LOGI(TAG, "No saved WiFi SSID, defer WiFi driver init until BLUFI");
        RegisterWifiManagerEventCallback();
        vTaskDelay(pdMS_TO_TICKS(1500));
        StartWifiConfigMode(false);
        return;
    }

    RegisterWifiManagerEventCallback();
    if (!EnsureWifiManagerReady(wifi_manager, config)) {
        ESP_LOGE(TAG, "WiFi driver init failed after retries, clear saved WiFi and enter provisioning");
        StartWifiConfigMode(true);
        return;
    }
    TryWifiConnect();
}

void WifiBoard::TryWifiConnect() {
    auto& wifi_manager = WifiManager::GetInstance();
    if (!wifi_manager.IsInitialized()) {
        ESP_LOGE(TAG, "WiFi not initialized, clear saved WiFi and enter provisioning");
        StartWifiConfigMode(true);
        return;
    }

    ESP_LOGI(TAG, "Starting WiFi connection attempt");
    esp_timer_start_once(connect_timer_, CONNECT_TIMEOUT_SEC * 1000000ULL);
    wifi_manager.StartStation();
}

void WifiBoard::OnNetworkEvent(NetworkEvent event, const std::string& data) {
    switch (event) {
        case NetworkEvent::Connected:
            // Stop timeout timer
            esp_timer_stop(connect_timer_);
            in_config_mode_ = false;
            wifi_soft_recover_pending_ = false;
            ESP_LOGI(TAG, "Connected to WiFi: %s", data.c_str());
            RefreshNetworkIconSoon();
            break;
        case NetworkEvent::Scanning:
            ESP_LOGI(TAG, "WiFi scanning");
            break;
        case NetworkEvent::Connecting:
            ESP_LOGI(TAG, "WiFi connecting to %s", data.c_str());
            break;
        case NetworkEvent::Disconnected:
            ESP_LOGW(TAG, "WiFi disconnected");
            mqtt_unreachable_streak_ = 0;
            RefreshNetworkIconSoon();
            break;
        case NetworkEvent::WifiConfigModeEnter:
            ESP_LOGI(TAG, "WiFi config mode entered");
            in_config_mode_ = true;
            break;
        case NetworkEvent::WifiConfigModeExit: {
            ESP_LOGI(TAG, "WiFi config mode exited");
            const bool hotspot_provisioned =
#ifdef CONFIG_USE_HOTSPOT_WIFI_PROVISIONING
                (in_config_mode_ ||
                 Application::GetInstance().GetDeviceState() == kDeviceStateWifiConfiguring) &&
                !SsidManager::GetInstance().GetSsidList().empty();
#else
                false;
#endif
            in_config_mode_ = false;
            if (hotspot_provisioned) {
                HandleHotspotProvisioningComplete();
                break;
            }
            // Try to connect with the new credentials
            TryWifiConnect();
            break;
        }
        default:
            break;
    }

    // Notify external callback if set
    if (network_event_callback_) {
        network_event_callback_(event, data);
    }
}

void WifiBoard::SetNetworkEventCallback(NetworkEventCallback callback) {
    network_event_callback_ = std::move(callback);
}

void WifiBoard::OnWifiConnectTimeout(void* arg) {
    auto* board = static_cast<WifiBoard*>(arg);
    ESP_LOGW(TAG, "WiFi connection timeout, schedule clean BLUFI provisioning");

    /* StartWifiConfigMode / SSID clear touch NVS — must use internal stack. */
    const BaseType_t ok = xTaskCreate(
        [](void* task_arg) {
            auto* self = static_cast<WifiBoard*>(task_arg);
            ESP_LOGW(TAG, "WiFi connection timeout task: clear saved WiFi and enter config mode");
            DrainStationStateBeforeBlufi();
            self->StartWifiConfigMode(true);
            vTaskDelete(nullptr);
        },
        "wifi_to_blufi", 12 * 1024, board, 4, nullptr);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to create wifi_to_blufi task");
    }
}

void WifiBoard::StartWifiConfigMode(bool clear_wifi_list) {
#ifdef CONFIG_USE_BLUFI_NET_CONFIGURING
    bool expected = false;
    if (!s_blufi_config_running.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        ESP_LOGW(TAG, "BLUFI provisioning already running, ignore duplicate config-mode request");
        return;
    }
#endif
    in_config_mode_ = true;
    s_hotspot_reboot_scheduled.store(false, std::memory_order_release);
    if (connect_timer_ != nullptr) {
        esp_timer_stop(connect_timer_);
    }
    DrainStationStateBeforeBlufi();
    if (clear_wifi_list) {
        ClearManualReconfigWifiList();
    }
    // Transition to wifi configuring state
    Application::GetInstance().SetDeviceState(kDeviceStateWifiConfiguring);
#ifdef CONFIG_USE_BLUFI_NET_CONFIGURING
    auto& application = Application::GetInstance();
    auto& wifi_manager = WifiManager::GetInstance();
    wifi_manager.StopStation();
    wifi_manager.ReleaseDriverForBlufi();

    ESP_LOGI(TAG, "Entering WiFi config mode via BLUFI");

    // Play provisioning prompt before codec is powered down for BLE.
    application.Alert(Lang::Strings::WIFI_CONFIG_MODE, Lang::Strings::ENTERING_WIFI_CONFIG_MODE,
                      "gear", Lang::Sounds::OGG_SCAN_BIND_CYBERPET());
    WaitForProvisioningPromptDone(application.GetAudioService());

    PrepareRamForBlufiProvisioning();

    uint8_t mac[6] = {0};
    static char blufi_device_name[20];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    /* Mini-program matches BLE local name case-sensitively; must be lowercase hex
     * (same as 喵伴 / echoear). QR URL m= stays uppercase. */
    snprintf(blufi_device_name, sizeof(blufi_device_name), "CYBER_%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    ESP_LOGI(TAG, "BLUFI device name: %s", blufi_device_name);

    char qr_url[160];
    snprintf(qr_url, sizeof(qr_url),
             "https://xiaozhi.cyberai.top/deviceBind/?m=%02X%02X%02X%02X%02X%02X&p=%s&n=%s&c=n",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], BOARD_NAME, GetBoardType().c_str());

    std::atomic<bool> is_got_ip{false};
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &BlufiGotIpHandler, &is_got_ip);

    blufi_wificfg_cbs_t cbs = {
        .sta_config_cb = [](const wifi_config_t *config, void *arg) {
            ESP_LOGI(TAG, "Received sta config, ssid: %s, password_len: %d",
                     config->sta.ssid, (int)strlen((const char*)config->sta.password));

            std::string ssid(reinterpret_cast<const char*>(config->sta.ssid));
            std::string password(reinterpret_cast<const char*>(config->sta.password));
            SsidManager::GetInstance().AddSsid(ssid, password);
            ESP_LOGI(TAG, "SSID stored. Total known SSIDs: %d",
                     (int)SsidManager::GetInstance().GetSsidList().size());
            auto* got_ip_flag = static_cast<std::atomic<bool>*>(arg);
            if (got_ip_flag != nullptr) {
                got_ip_flag->store(true, std::memory_order_release);
                ESP_LOGI(TAG, "BLUFI got-ip confirmed by sta_config_cb");
            }
        },
        .custom_data_cb = [](const uint8_t *data, size_t len, void *arg) {
            ESP_LOGI(TAG, "Received custom data (len=%d): %.*s", (int)len, (int)len, data);
            if (strncmp((char *)data, "AT+OTA=", 7) == 0) {
                std::string url(reinterpret_cast<const char*>(data + 7), len - 7);
                const char* ws = " \t\r\n`\"'";
                size_t start = url.find_first_not_of(ws);
                if (start == std::string::npos) {
                    url.clear();
                } else {
                    size_t end = url.find_last_not_of(ws);
                    url = url.substr(start, end - start + 1);
                }
                ESP_LOGI(TAG, "ota_url: %s", url.c_str());
                if (!url.empty()) {
                    Settings settings("wifi", true);
                    settings.SetString("ota_url", url);
                }
            } else if (strncmp((char *)data, "ERROR:", 6) == 0) {
                ESP_LOGE(TAG, "BLUFI error: %.*s", (int)(len - 6), data + 6);
            } else {
                ESP_LOGW(TAG, "Unknown custom data, ignored");
            }
        },
        .error_cb = [](blufi_wificfg_error_t error, const char *message, void *arg) {
            if (blufi_wificfg_is_stopping()) {
                return;
            }
            ESP_LOGE(TAG, "BLUFI error callback: error=%d, message=%s",
                     error, message ? message : "NULL");
            if (!blufi_wificfg_is_ble_connected()) {
                return;
            }

            const char* error_msg = "WIFI_CONFIG_FAILED";
            switch (error) {
                case BLUFI_ERROR_WIFI_PASSWORD_WRONG:
                    error_msg = "WIFI_AUTH_FAILED";
                    break;
                case BLUFI_ERROR_WIFI_NETWORK_UNAVAILABLE:
                    error_msg = "WIFI_NETWORK_UNAVAILABLE";
                    break;
                case BLUFI_ERROR_WIFI_CONNECTION_TIMEOUT:
                    error_msg = "WIFI_CONNECTION_TIMEOUT";
                    break;
                case BLUFI_ERROR_BLE_DISCONNECTED:
                    error_msg = "BLE_DISCONNECTED";
                    break;
                default:
                    break;
            }
            blufi_wificfg_send_error_message(error_msg);
        }
    };

    LogInternalHeap("after RAM prep, showing QR before BLUFI");

    if (auto display = Board::GetInstance().GetDisplay()) {
        ESP_LOGI(TAG, "Calling display->ShowQRCode for %s", qr_url);
        display->ShowQRCode(qr_url, blufi_device_name);
        if (auto* ui = vocat::GetVocatUiDisplay(display)) {
            ui->SuspendForBlufiProvisioning();
        }
    }
    vTaskDelay(pdMS_TO_TICKS(200));
    LogInternalHeap("after QR UI, starting BLUFI");

    // Same as lily: blufi creates/reuses WIFI_STA_DEF netif then starts WiFi (required for DHCP).
    esp_err_t ret = blufi_wificfg_start(true, blufi_device_name, cbs, &is_got_ip);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start BLUFI: %s", esp_err_to_name(ret));
        if (auto* ui = vocat::GetVocatUiDisplay(Board::GetInstance().GetDisplay())) {
            ui->ResumeProvisioningUi();
        }
        application.Alert(Lang::Strings::ERROR, Lang::Strings::BLUETOOTH_PROVISIONING_FAILED, "circle_xmark");
        esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &BlufiGotIpHandler);
        s_blufi_config_running.store(false, std::memory_order_release);
        return;
    }
    ESP_LOGI(TAG, "BLUFI service started, waiting for phone to send WiFi credentials...");
    int wait_got_ip_ms = 0;
    while (!is_got_ip.load(std::memory_order_acquire)) {
        vTaskDelay(pdMS_TO_TICKS(500));
        wait_got_ip_ms += 500;
        if (wait_got_ip_ms % 10000 == 0) {
            ESP_LOGW(TAG, "Still waiting for BLUFI WiFi got-ip confirmation (%d ms)", wait_got_ip_ms);
        }
    }

    SendBlufiStatusIfConnected("WIFI_CONNECTED");
    bool success_screen_shown = false;
    /* BLE 刚传完凭据，稍等再画成功页，避免与 WiFi 事件抢 SPI。 */
    vTaskDelay(pdMS_TO_TICKS(400));
    if (auto display = Board::GetInstance().GetDisplay()) {
        /* 勿 Resume LVGL：成功页由 Brookesia 直写面板（深色+对勾），避免白屏。 */
        ESP_LOGI(TAG, "ShowSuccessScreen after WiFi got IP");
        display->ShowSuccessScreen(Lang::Strings::PROVISIONING_SUCCESS);
        success_screen_shown = true;
        vTaskDelay(pdMS_TO_TICKS(2000));
    } else {
        vTaskDelay(pdMS_TO_TICKS(800));
    }

    ESP_LOGI(TAG, "WiFi configuration completed, starting OTA check");
    SendBlufiStatusIfConnected("OTA_CHECK_START");
    PrepareRamForOta();

    Ota ota;
    const int max_retry = 3;
    int retry_count = 0;
    int retry_delay = 5;
    const int ota_check_timeout_ms = 45000;
    int64_t ota_check_start = esp_timer_get_time() / 1000;
    bool ota_success = false;

    while (true) {
        int64_t elapsed = (esp_timer_get_time() / 1000) - ota_check_start;
        if (elapsed > ota_check_timeout_ms) {
            ESP_LOGE(TAG, "OTA check total timeout after %lld ms", elapsed);
            if (blufi_wificfg_is_ble_connected()) {
                blufi_wificfg_send_error_message("OTA_CHECK_TIMEOUT");
            }
            SendBlufiStatusIfConnected("OTA_CHECK_TIMEOUT");
            break;
        }

        LogInternalHeap("before OTA CheckVersion");
        esp_err_t ota_ret = ota.CheckVersion();
        LogInternalHeap("after OTA CheckVersion");

        if (ota_ret == ESP_OK) {
            ESP_LOGI(TAG, "OTA check success");
            ota_success = true;
            const std::string firmware_version = ota.GetFirmwareVersion();
            if (!firmware_version.empty()) {
                SendBlufiStatusIfConnected("OTA_CHECK_SUCCESS");
                ESP_LOGI(TAG, "Firmware version \"%s\" received", firmware_version.c_str());
            } else {
                SendBlufiStatusIfConnected("OTA_CHECK_FAILED");
                ESP_LOGW(TAG, "Firmware version missing, treating as OTA check failed");
            }
            break;
        }

        retry_count++;
        if (retry_count >= max_retry) {
            ESP_LOGE(TAG, "Too many retries, exit version check");
            if (blufi_wificfg_is_ble_connected()) {
                blufi_wificfg_send_error_message("OTA_CHECK_FAILED_TOO_MANY_RETRIES");
            }
            SendBlufiStatusIfConnected("OTA_CHECK_FAILED");
            break;
        }

        ESP_LOGW(TAG, "Check new version failed (%s), retry in %d seconds (%d/%d)",
                 esp_err_to_name(ota_ret), retry_delay, retry_count, max_retry);
        if (blufi_wificfg_is_ble_connected()) {
            char retry_msg[64];
            snprintf(retry_msg, sizeof(retry_msg), "OTA_CHECK_RETRY:%d/%d", retry_count, max_retry);
            SendBlufiStatusIfConnected(retry_msg);
        }

        vTaskDelay(pdMS_TO_TICKS(retry_delay * 1000));
        retry_delay = (retry_delay < 15) ? retry_delay * 2 : 15;
    }

    if (ota_success) {
        LogInternalHeap("before server handshake");
        bool server_ready = EstablishServerHandshakeBeforeReboot(ota);
        LogInternalHeap("after server handshake");
        const char* status = server_ready ? "SERVER_CONNECT_SUCCESS" : "SERVER_CONNECT_FAILED";
        SendBlufiStatusIfConnected(status);
    }

    /* Start reboot timer first: ShowSuccessScreen must not delay restart. */
    ScheduleProvisioningReboot("blufi_reboot");

    const bool need_binding_qr = ota_success && ota.HasActivationCode();
    if (auto display = Board::GetInstance().GetDisplay()) {
        if (need_binding_qr) {
            char bind_qr_url[256];
            snprintf(bind_qr_url, sizeof(bind_qr_url),
                     "https://xiaozhi.cyberai.top/deviceBind/?m=%02X%02X%02X%02X%02X%02X&p=%s&n=%s&c=y",
                     mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], BOARD_NAME, GetBoardType().c_str());
            ESP_LOGI(TAG, "Show binding QR after provisioning: %s", bind_qr_url);
            display->ShowQRCode(bind_qr_url, blufi_device_name);
            display->SetChatMessage("system", Lang::Strings::WIFI_CONNECTED_BIND_DEVICE);
        } else {
            /* 重启前再刷一次成功页：OTA/握手期间可能仍停在二维码白底残留。 */
            ESP_LOGI(TAG, "ShowSuccessScreen before reboot (refresh)");
            display->ShowSuccessScreen(Lang::Strings::PROVISIONING_SUCCESS);
            success_screen_shown = true;
        }
    }
    (void)success_screen_shown;

    ESP_LOGI(TAG, "Keep BLUFI alive until reboot");
    esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &BlufiGotIpHandler);
#endif
#ifdef CONFIG_USE_HOTSPOT_WIFI_PROVISIONING
    auto& wifi_manager = WifiManager::GetInstance();
    WifiManagerConfig config;
    config.ssid_prefix = "Cyber-Ai";
    config.language = Lang::CODE;
    RegisterWifiManagerEventCallback();
    if (!EnsureWifiManagerReady(wifi_manager, config)) {
        ESP_LOGE(TAG, "WiFi driver init failed, cannot start hotspot provisioning");
        Application::GetInstance().Alert(Lang::Strings::ERROR, Lang::Strings::ERROR, "circle_xmark");
        return;
    }
    if (auto* ui = vocat::GetVocatUiDisplay(Board::GetInstance().GetDisplay())) {
        ui->SetWifiConfigHint(Lang::Strings::WIFI_CONFIG_MODE, Lang::Strings::ENTERING_WIFI_CONFIG_MODE);
    }
    wifi_manager.StartConfigAp();

    // Fallback: reboot even if WifiManager event callback was not wired earlier.
    /* SsidManager may touch NVS — keep on internal stack. */
    xTaskCreate([](void* arg) {
        auto* board = static_cast<WifiBoard*>(arg);
        auto& wifi = WifiManager::GetInstance();
        while (wifi.IsConfigMode()) {
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        if (!SsidManager::GetInstance().GetSsidList().empty()) {
            board->HandleHotspotProvisioningComplete();
        }
        vTaskDelete(nullptr);
    }, "hotspot_done", 4096, this, 3, nullptr);

    Application::GetInstance().Schedule([&wifi_manager]() {
        std::string hint = Lang::Strings::CONNECT_TO_HOTSPOT;
        hint += wifi_manager.GetApSsid();
        hint += Lang::Strings::ACCESS_VIA_BROWSER;
        hint += wifi_manager.GetApWebUrl();

        ESP_LOGI(TAG, "Show hotspot provisioning hint: %s", hint.c_str());
        if (auto* ui = vocat::GetVocatUiDisplay(Board::GetInstance().GetDisplay())) {
            ui->SetWifiConfigHint(Lang::Strings::WIFI_CONFIG_MODE, hint.c_str());
        }
        Application::GetInstance().Alert(Lang::Strings::WIFI_CONFIG_MODE, hint.c_str(),
                                         "gear", Lang::Sounds::OGG_WIFICONFIG());
    });
#endif
}

void WifiBoard::ResetWifiConfiguration(bool clear_wifi_list) {
    ESP_LOGI(TAG, "ResetWifiConfiguration: reboot into BLUFI provisioning");

    /* 设置页点击在 LVGL 事件线程里，可能已持有锁；必须另起任务画全屏提示，
     * 否则 ShowNetworkRestartHint 无法拿到锁，看起来「没有任何界面」。 */
    const auto clear_flag = static_cast<uintptr_t>(clear_wifi_list ? 1 : 0);
    /* UI on PSRAM stack; NVS + restart on a short internal stack (PSRAM stack must not touch flash). */
    const BaseType_t ok = CreatePsramStackTask(
        [](void* arg) {
            const bool clear_list = reinterpret_cast<uintptr_t>(arg) != 0;
            /* 让 LVGL click 事件结束并释放显示锁。 */
            vTaskDelay(pdMS_TO_TICKS(80));

            auto& app = Application::GetInstance();
            auto& board = Board::GetInstance();
            app.GetAudioService().EnableWakeWordDetection(false);
            app.GetAudioService().EnableVoiceProcessing(false);
            if (auto* codec = board.GetAudioCodec()) {
                codec->EnableInput(false);
                codec->EnableOutput(false);
            }
            board.SetAudioAnalysisMode(AudioAnalysisMode::DISABLED);

            if (auto* ui = vocat::GetVocatUiDisplay(board.GetDisplay())) {
                ui->ShowNetworkRestartHint(Lang::Strings::ENTERING_WIFI_CONFIG_MODE, 2000);
            } else if (auto* display = board.GetDisplay()) {
                display->ShowNotification(Lang::Strings::ENTERING_WIFI_CONFIG_MODE, 2000);
                vTaskDelay(pdMS_TO_TICKS(2000));
            }

            const auto nvs_flag = static_cast<uintptr_t>(clear_list ? 1 : 0);
            const BaseType_t nvs_ok = xTaskCreate(
                [](void* nvs_arg) {
                    const bool clear = reinterpret_cast<uintptr_t>(nvs_arg) != 0;
                    Settings settings("wifi", true);
                    settings.SetInt("force_blufi", 1);
                    settings.SetInt(kForceBlufiClearListKey, clear ? 1 : 0);
                    ESP_LOGI(TAG, "ResetWifiConfiguration: restarting now");
                    esp_restart();
                },
                "wifi_reprov_nvs", 2048, reinterpret_cast<void*>(nvs_flag), 5, nullptr);
            if (nvs_ok != pdPASS) {
                ESP_LOGE(TAG, "Failed to create wifi_reprov_nvs task, restart immediately");
                Settings settings("wifi", true);
                settings.SetInt("force_blufi", 1);
                settings.SetInt(kForceBlufiClearListKey, clear_list ? 1 : 0);
                esp_restart();
            }
            vTaskDelete(nullptr);
        },
        "wifi_reprov", 6144, reinterpret_cast<void*>(clear_flag), 5, nullptr);

    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to create wifi_reprov task, restart immediately");
        Settings settings("wifi", true);
        settings.SetInt("force_blufi", 1);
        settings.SetInt(kForceBlufiClearListKey, clear_wifi_list ? 1 : 0);
        esp_restart();
    }
}

void WifiBoard::EnterWifiConfigMode(bool clear_wifi_list) {
    ESP_LOGI(TAG, "EnterWifiConfigMode called");

    auto& app = Application::GetInstance();
    auto state = app.GetDeviceState();

    /* Runtime → config needs a clean heap (same as Lily ResetWifiConfiguration). */
    if (state == kDeviceStateSpeaking || state == kDeviceStateListening ||
        state == kDeviceStateIdle || state == kDeviceStateConnecting ||
        state == kDeviceStateActivating) {
        ResetWifiConfiguration(clear_wifi_list);
        return;
    }

    if (state != kDeviceStateStarting) {
        ESP_LOGW(TAG, "EnterWifiConfigMode: unexpected state %d, reboot to provision", state);
        ResetWifiConfiguration(clear_wifi_list);
        return;
    }

    esp_timer_stop(connect_timer_);
    WifiManager::GetInstance().StopStation();
    StartWifiConfigMode(clear_wifi_list);
}

bool WifiBoard::IsInWifiConfigMode() const {
    return in_config_mode_ || WifiManager::GetInstance().IsConfigMode();
}

NetworkInterface* WifiBoard::GetNetwork() {
    static EspNetwork network;
    return &network;
}

const char* WifiBoard::GetNetworkStateIcon() {
    auto& wifi = WifiManager::GetInstance();

    if (in_config_mode_ || wifi.IsConfigMode()) {
        return FONT_AWESOME_WIFI;
    }
    if (!wifi.IsConnected()) {
        return FONT_AWESOME_WIFI_SLASH;
    }

    /* Associated but MQTT/TCP cannot reach host: keep WEAK until link recovers.
     * Do not show full bars from RSSI alone during a ghost association. */
    if (network_link_degraded_) {
        return FONT_AWESOME_WIFI_WEAK;
    }

    int rssi = wifi.GetRssi();
    if (rssi >= -65) {
        return FONT_AWESOME_WIFI;
    } else if (rssi >= -75) {
        return FONT_AWESOME_WIFI_FAIR;
    }
    return FONT_AWESOME_WIFI_WEAK;
}

bool WifiBoard::IsNetworkAssociated() const {
    return WifiManager::GetInstance().IsConnected();
}

void WifiBoard::RefreshNetworkIconSoon() {
    Application::GetInstance().Schedule([]() {
        auto* display = Board::GetInstance().GetDisplay();
        if (display != nullptr) {
            display->UpdateStatusBar(true);
        }
    });
}

void WifiBoard::SoftRecoverWifiStation() {
    constexpr int64_t kSoftRecoverCooldownUs = 30LL * 1000 * 1000;
    const int64_t now_us = esp_timer_get_time();
    if (wifi_soft_recover_pending_) {
        ESP_LOGW(TAG, "WiFi soft recover already pending");
        return;
    }
    if (last_wifi_soft_recover_us_ != 0 &&
        now_us - last_wifi_soft_recover_us_ < kSoftRecoverCooldownUs) {
        ESP_LOGW(TAG, "Skip WiFi soft recover (cooldown)");
        return;
    }

    last_wifi_soft_recover_us_ = now_us;
    wifi_soft_recover_pending_ = true;
    ESP_LOGW(TAG, "WiFi soft recover: stop/start station after MQTT host unreachable");

    /* Run off caller context — StopStation may block and MQTT path holds locks. */
    Application::GetInstance().Schedule([this]() {
        auto& wifi = WifiManager::GetInstance();
        wifi.StopStation();
        vTaskDelay(pdMS_TO_TICKS(300));
        TryWifiConnect();
        RefreshNetworkIconSoon();
    });
}

void WifiBoard::NotifyMqttTransportFailure(int err) {
    auto& wifi = WifiManager::GetInstance();
    if (!wifi.IsConnected()) {
        mqtt_unreachable_streak_ = 0;
        return;
    }

    /* Memory/OOM failures are not link problems — do not bounce WiFi. */
    if (err == ESP_ERR_NO_MEM || err == ESP_FAIL) {
        return;
    }

    const bool host_unreachable =
        err == ESP_ERR_ESP_TLS_FAILED_CONNECT_TO_HOST || err == 0;
    if (!host_unreachable) {
        return;
    }

    network_link_degraded_ = true;
    ++mqtt_unreachable_streak_;
    ESP_LOGW(TAG, "MQTT unreachable while WiFi associated (streak=%d err=%d)",
             mqtt_unreachable_streak_, err);
    RefreshNetworkIconSoon();

    if (mqtt_unreachable_streak_ >= 2) {
        mqtt_unreachable_streak_ = 0;
        SoftRecoverWifiStation();
    }
}

void WifiBoard::NotifyMqttTransportSuccess() {
    mqtt_unreachable_streak_ = 0;
    wifi_soft_recover_pending_ = false;
    if (network_link_degraded_) {
        network_link_degraded_ = false;
        ESP_LOGI(TAG, "MQTT reachable again, clear WiFi degraded icon");
        RefreshNetworkIconSoon();
    }
}

std::string WifiBoard::GetBoardJson() {
    auto& wifi = WifiManager::GetInstance();
    std::string json = R"({"type":")" + std::string(BOARD_TYPE) + R"(",)";
    json += R"("name":")" + std::string(BOARD_NAME) + R"(",)";

    if (!in_config_mode_ && !wifi.IsConfigMode()) {
        json += R"("ssid":")" + wifi.GetSsid() + R"(",)";
        json += R"("rssi":)" + std::to_string(wifi.GetRssi()) + R"(,)";
        json += R"("channel":)" + std::to_string(wifi.GetChannel()) + R"(,)";
        json += R"("ip":")" + wifi.GetIpAddress() + R"(",)";
    }

    json += R"("mac":")" + SystemInfo::GetMacAddress() + R"("})";
    return json;
}

void WifiBoard::SetPowerSaveLevel(PowerSaveLevel level) {
    WifiPowerSaveLevel wifi_level;
    switch (level) {
        case PowerSaveLevel::LOW_POWER:
            /* Do not use WIFI_PS_MAX_MODEM while LVGL/AFE (and other audio tasks)
             * keep stacks in PSRAM: cache disable → InstrFetchProhibited in LVGL
             * flush (seen on esp-vocat right after idle). MIN_MODEM still saves
             * power without breaking PSRAM stacks. */
            wifi_level = WifiPowerSaveLevel::BALANCED;
            break;
        case PowerSaveLevel::BALANCED:
            wifi_level = WifiPowerSaveLevel::BALANCED;
            break;
        case PowerSaveLevel::PERFORMANCE:
        default:
            wifi_level = WifiPowerSaveLevel::PERFORMANCE;
            break;
    }
    WifiManager::GetInstance().SetPowerSaveLevel(wifi_level);
}

std::string WifiBoard::GetDeviceStatusJson() {
    auto& board = Board::GetInstance();
    auto root = cJSON_CreateObject();

    // Audio speaker
    auto audio_speaker = cJSON_CreateObject();
    if (auto codec = board.GetAudioCodec()) {
        cJSON_AddNumberToObject(audio_speaker, "volume", codec->output_volume());
    }
    cJSON_AddItemToObject(root, "audio_speaker", audio_speaker);

    // Screen
    auto screen = cJSON_CreateObject();
    if (auto backlight = board.GetBacklight()) {
        cJSON_AddNumberToObject(screen, "brightness", backlight->brightness());
    }
    if (auto display = board.GetDisplay(); display && display->height() > 64) {
        if (auto theme = display->GetTheme()) {
            cJSON_AddStringToObject(screen, "theme", theme->name().c_str());
        }
    }
    cJSON_AddItemToObject(root, "screen", screen);

    // Battery
    int level = 0;
    bool charging = false, discharging = false;
    if (board.GetBatteryLevel(level, charging, discharging)) {
        auto battery = cJSON_CreateObject();
        cJSON_AddNumberToObject(battery, "level", level);
        cJSON_AddBoolToObject(battery, "charging", charging);
        cJSON_AddItemToObject(root, "battery", battery);
    }

    // Network
    auto& wifi = WifiManager::GetInstance();
    auto network = cJSON_CreateObject();
    cJSON_AddStringToObject(network, "type", "wifi");
    cJSON_AddStringToObject(network, "ssid", wifi.GetSsid().c_str());
    int rssi = wifi.GetRssi();
    const char* signal = rssi >= -60 ? "strong" : (rssi >= -70 ? "medium" : "weak");
    cJSON_AddStringToObject(network, "signal", signal);
    cJSON_AddItemToObject(root, "network", network);

    // Chip temperature
    float temp = 0.0f;
    if (board.GetTemperature(temp)) {
        auto chip = cJSON_CreateObject();
        cJSON_AddNumberToObject(chip, "temperature", temp);
        cJSON_AddItemToObject(root, "chip", chip);
    }

    auto str = cJSON_PrintUnformatted(root);
    std::string result(str);
    cJSON_free(str);
    cJSON_Delete(root);
    return result;
}
