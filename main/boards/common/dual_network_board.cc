#include "dual_network_board.h"
#include "application.h"
#include "display.h"
#include "display/vocat_ui_display.h"
#include "assets/lang_config.h"
#include "settings.h"
#include "psram_task.h"
#include "at_uart.h"
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <driver/gpio.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <cJSON.h>
#include <utility>
#include <cstring>
#include <memory>

static const char *TAG = "DualNetworkBoard";

static constexpr int kInitialMl307PowerSettleMs = 3000;
static constexpr int kInitialMl307DetectTimeoutMs = 6000;
static constexpr int kInitialMl307RetryDelayMs = 1000;
static constexpr int kInitialMl307DetectAttempts = 2;
static constexpr int kDeferredMl307ProbeIdleStableMs = 15000;
static constexpr int kDeferredMl307ProbeMaxWaitMs = 120000;
/* Brookesia + AFE idle typically leaves ~15–30KB free / ~8–12KB largest after
 * Dynamic WiFi TX. Old 96/32KB gates never opened → probe always skipped. */
static constexpr size_t kDeferredMl307ProbeMinInternalFree = 20 * 1024;
static constexpr size_t kDeferredMl307ProbeMinInternalLargest = 8 * 1024;
static constexpr const char* kMl307RevisionKey = "ml307_revision";
static constexpr const char* kMl307ImeiKey = "ml307_imei";
static constexpr const char* kMl307IccidKey = "ml307_iccid";
/* After one deferred UHCI Detect (ok or fail), skip re-probe on every boot.
 * Failed Detect + UHCI teardown has caused FreeRTOS corruption / random panics
 * on WiFi-only DualNetwork boards (esp-vocat / cyber-vocat / vocat-3.0). */
static constexpr const char* kMl307ProbedKey = "ml307_probed";

/* 设置页在 LVGL 事件线程持锁；另起任务画提示并重启，避免二次拿锁失败。 */
static void ScheduleNetworkRestartHintAndReboot(const char* hint)
{
    const char* text = (hint != nullptr && hint[0] != '\0') ? hint : Lang::Strings::RESTARTING_SOON;
    /* 复制到静态缓冲：任务跑时 Settings 调用栈已结束，原指针可能在栈上。 */
    static char s_hint[96];
    std::strncpy(s_hint, text, sizeof(s_hint) - 1);
    s_hint[sizeof(s_hint) - 1] = '\0';

    const BaseType_t ok = CreatePsramStackTask(
        [](void* /*arg*/) {
            vTaskDelay(pdMS_TO_TICKS(80));
            auto& board = Board::GetInstance();
            if (auto* ui = vocat::GetVocatUiDisplay(board.GetDisplay())) {
                ui->ShowNetworkRestartHint(s_hint, 2000);
            } else if (auto* display = board.GetDisplay()) {
                display->ShowNotification(s_hint, 2000);
                vTaskDelay(pdMS_TO_TICKS(2000));
            }
            Application::GetInstance().Reboot();
        },
        "net_rehint", 6144, nullptr, 5, nullptr);

    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to create net_rehint task, reboot immediately");
        Application::GetInstance().Reboot();
    }
}

DualNetworkBoard::DualNetworkBoard(gpio_num_t ml307_tx_pin, gpio_num_t ml307_rx_pin, gpio_num_t ml307_dtr_pin,
                                   int32_t default_net_type, gpio_num_t ml307_power_en_pin,
                                   uart_port_t ml307_uart_num) 
    : Board(), 
      ml307_tx_pin_(ml307_tx_pin), 
      ml307_rx_pin_(ml307_rx_pin), 
      ml307_dtr_pin_(ml307_dtr_pin),
      ml307_power_en_pin_(ml307_power_en_pin),
      ml307_uart_num_(ml307_uart_num) {
    
    {
        Settings settings("network", false);
        ml307_available_ = settings.GetBool("ml307_available", false);
        auto_select_done_ = settings.GetBool("auto_done", settings.GetInt("type", -1) != -1);
    }

    ConfigureMl307PowerPin();

    network_type_ = LoadNetworkTypeFromSettings(default_net_type);
    InitializeCurrentBoard();
}

NetworkType DualNetworkBoard::LoadNetworkTypeFromSettings(int32_t default_net_type) {
    Settings settings("network", true);
    int network_type = settings.GetInt("type", default_net_type); // 默认使用ML307 (1)
    return network_type == 1 ? NetworkType::ML307 : NetworkType::WIFI;
}

void DualNetworkBoard::SaveNetworkTypeToSettings(NetworkType type) {
    Settings settings("network", true);
    int network_type = (type == NetworkType::ML307) ? 1 : 0;
    settings.SetInt("type", network_type);
    settings.SetBool("auto_done", true);
}

void DualNetworkBoard::InitializeCurrentBoard() {
    current_board_.reset();
    if (network_type_ == NetworkType::ML307) {
        ESP_LOGI(TAG, "Initialize ML307 board");
        SetMl307Power(true);
        current_board_ = std::make_unique<Ml307Board>(ml307_tx_pin_, ml307_rx_pin_, ml307_dtr_pin_, ml307_uart_num_);
        ml307_available_ = false;
    } else {
        ESP_LOGI(TAG, "Initialize WiFi board");
        SetMl307Power(false);
        current_board_ = std::make_unique<WifiBoard>();
    }
    ApplyNetworkEventCallback();
}

void DualNetworkBoard::ConfigureMl307PowerPin() {
    if (ml307_power_en_pin_ == GPIO_NUM_NC) {
        return;
    }
    gpio_config_t config = {};
    config.pin_bit_mask = (1ULL << ml307_power_en_pin_);
    config.mode = GPIO_MODE_OUTPUT;
    config.pull_up_en = GPIO_PULLUP_DISABLE;
    config.pull_down_en = GPIO_PULLDOWN_DISABLE;
    config.intr_type = GPIO_INTR_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&config));
}

void DualNetworkBoard::SetMl307Power(bool enabled) {
    if (ml307_power_en_pin_ == GPIO_NUM_NC) {
        return;
    }
    gpio_set_level(ml307_power_en_pin_, enabled ? 1 : 0);
}

void DualNetworkBoard::WaitForMl307ProbeIdle() {
    while (ml307_probe_task_handle_ != nullptr) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

void DualNetworkBoard::StartMl307AvailabilityProbe() {
    if (ml307_power_en_pin_ == GPIO_NUM_NC || ml307_probe_task_handle_ != nullptr) {
        return;
    }
    /* Touches NVS/Settings throughout — must stay on internal stack. */
    xTaskCreate([](void* arg) {
        auto* self = static_cast<DualNetworkBoard*>(arg);
        self->Ml307AvailabilityProbeTask();
        self->ml307_probe_task_handle_ = nullptr;
        vTaskDelete(nullptr);
    }, "ml307_probe", 4096, this, 3, &ml307_probe_task_handle_);
}

bool DualNetworkBoard::WaitForIdleMl307ProbeWindow() {
    int waited_ms = 0;
    int idle_ms = 0;
    while (waited_ms < kDeferredMl307ProbeMaxWaitMs) {
        if (network_type_ != NetworkType::WIFI) {
            return false;
        }

        const DeviceState state = Application::GetInstance().GetDeviceState();
        const size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        const size_t largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        const bool can_probe = state == kDeviceStateIdle &&
            free_internal >= kDeferredMl307ProbeMinInternalFree &&
            largest_internal >= kDeferredMl307ProbeMinInternalLargest;

        if (can_probe) {
            idle_ms += 500;
            if (idle_ms >= kDeferredMl307ProbeIdleStableMs) {
                ESP_LOGI(TAG, "ML307 deferred probe window: internal free=%u largest=%u",
                         (unsigned)free_internal, (unsigned)largest_internal);
                return true;
            }
        } else {
            if (idle_ms > 0) {
                ESP_LOGI(TAG, "ML307 deferred probe wait reset: state=%d internal free=%u largest=%u",
                         static_cast<int>(state), (unsigned)free_internal, (unsigned)largest_internal);
            }
            idle_ms = 0;
        }

        vTaskDelay(pdMS_TO_TICKS(500));
        waited_ms += 500;
    }

    ESP_LOGW(TAG, "Skip ML307 deferred probe: no idle heap window within %d ms",
             kDeferredMl307ProbeMaxWaitMs);
    return false;
}

void DualNetworkBoard::Ml307AvailabilityProbeTask() {
    if (network_type_ != NetworkType::WIFI) {
        return;
    }

    if (!WaitForIdleMl307ProbeWindow()) {
        return;
    }

    ESP_LOGI(TAG, "WiFi mode: briefly enable ML307 for presence probe");
    ESP_LOGI(TAG, "ML307 probe heap: internal free=%u largest=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    SetMl307Power(true);
    vTaskDelay(pdMS_TO_TICKS(2500));

    if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
        ESP_LOGI(TAG, "Abort ML307 presence probe: conversation started");
        SetMl307Power(false);
        return;
    }

    /* Do NOT use AtModem::Detect() here: on failure it destroys AtUart/UHCI
     * before we can power the module down, which has corrupted FreeRTOS and
     * caused delayed panics on esp-vocat / other DualNetwork boards. */
    bool available = false;
    std::string revision;
    {
        auto uart = std::make_shared<AtUart>(ml307_tx_pin_, ml307_rx_pin_, ml307_dtr_pin_,
                                             GPIO_NUM_NC, ml307_uart_num_);
        uart->Initialize();
        if (uart->IsInitialized() && uart->SetBaudRate(921600, 5000)) {
            if (uart->SendCommand("AT+CGMR", 3000)) {
                available = true;
                revision = uart->GetResponse();
                ESP_LOGI(TAG, "ML307 presence probe succeeded: %s", revision.c_str());
            } else {
                ESP_LOGW(TAG, "ML307 presence probe: AT+CGMR failed");
            }
        } else {
            ESP_LOGW(TAG, "ML307 presence probe failed");
        }

        SetMl307Power(false);
        vTaskDelay(pdMS_TO_TICKS(50));
        uart.reset();
    }

    if (available && !revision.empty()) {
        SaveMl307InfoToSettings(revision, "", "");
    }

    {
        Settings settings("network", true);
        settings.SetBool("ml307_available", available);
        settings.SetBool(kMl307ProbedKey, true);
    }
    ml307_available_ = available;
    ESP_LOGI(TAG, "WiFi mode: ML307 power disabled after presence probe (available=%d)",
             available ? 1 : 0);
}

bool DualNetworkBoard::ProbeMl307Presence(int delay_ms, int timeout_ms) {
    if (ml307_power_en_pin_ == GPIO_NUM_NC) {
        return false;
    }

    SetMl307Power(true);
    if (delay_ms > 0) {
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }

    for (int attempt = 1; attempt <= kInitialMl307DetectAttempts; ++attempt) {
        /* Same teardown rule as deferred probe: never destroy UHCI while the
         * modem rail is still up after a failed Detect. */
        auto uart = std::make_shared<AtUart>(ml307_tx_pin_, ml307_rx_pin_, ml307_dtr_pin_,
                                             GPIO_NUM_NC, ml307_uart_num_);
        uart->Initialize();
        bool ok = false;
        std::string revision;
        if (uart->IsInitialized() && uart->SetBaudRate(921600, timeout_ms)) {
            if (uart->SendCommand("AT+CGMR", 3000)) {
                ok = true;
                revision = uart->GetResponse();
            }
        }

        if (ok) {
            ESP_LOGI(TAG, "Initial ML307 presence probe succeeded (attempt %d/%d)",
                     attempt, kInitialMl307DetectAttempts);
            SaveMl307InfoToSettings(revision, "", "");
            uart.reset();
            return true;
        }

        ESP_LOGW(TAG, "Initial ML307 presence probe failed (attempt %d/%d)",
                 attempt, kInitialMl307DetectAttempts);
        SetMl307Power(false);
        vTaskDelay(pdMS_TO_TICKS(50));
        uart.reset();

        if (attempt < kInitialMl307DetectAttempts) {
            SetMl307Power(true);
            vTaskDelay(pdMS_TO_TICKS(kInitialMl307RetryDelayMs));
        }
    }
    return false;
}

void DualNetworkBoard::SelectInitialNetworkIfNeeded() {
    if (auto_select_done_) {
        return;
    }

    auto display = GetDisplay();
    if (display != nullptr) {
        display->SetStatus(Lang::Strings::CONNECTING);
        display->SetStatus(Lang::Strings::DETECTING_MODULE);
    }

    const bool available = ProbeMl307Presence(kInitialMl307PowerSettleMs, kInitialMl307DetectTimeoutMs);
    ml307_available_ = available;
    network_type_ = available ? NetworkType::ML307 : NetworkType::WIFI;

    {
        Settings settings("network", true);
        settings.SetBool("ml307_available", available);
        settings.SetBool("auto_done", true);
    }
    SaveNetworkTypeToSettings(network_type_);
    auto_select_done_ = true;

    if (!available) {
        SetMl307Power(false);
    }
    InitializeCurrentBoard();
}

void DualNetworkBoard::ApplyNetworkEventCallback() {
    if (!current_board_) {
        return;
    }
    current_board_->SetNetworkEventCallback([this](NetworkEvent event, const std::string& data) {
        if (network_type_ == NetworkType::ML307) {
            if (event == NetworkEvent::Connecting || event == NetworkEvent::Connected) {
                ml307_available_ = true;
                Settings settings("network", true);
                settings.SetBool("ml307_available", true);
            } else if (event == NetworkEvent::ModemErrorInitFailed || event == NetworkEvent::ModemErrorTimeout) {
                ml307_available_ = false;
                Settings settings("network", true);
                settings.SetBool("ml307_available", false);
            }
        }
        if (network_event_callback_) {
            network_event_callback_(event, data);
        }
    });
}

void DualNetworkBoard::SaveMl307InfoToSettings(const std::string& revision,
                                               const std::string& imei,
                                               const std::string& iccid) {
    Settings settings("network", true);
    if (!revision.empty()) {
        settings.SetString(kMl307RevisionKey, revision);
    }
    if (!imei.empty()) {
        settings.SetString(kMl307ImeiKey, imei);
    }
    if (!iccid.empty()) {
        settings.SetString(kMl307IccidKey, iccid);
    }
}

void DualNetworkBoard::SaveMl307InfoFromJson(const std::string& json) {
    cJSON* root = cJSON_Parse(json.c_str());
    if (root == nullptr) {
        return;
    }

    auto get_string = [root](const char* key) -> std::string {
        cJSON* item = cJSON_GetObjectItem(root, key);
        return cJSON_IsString(item) && item->valuestring != nullptr ? item->valuestring : "";
    };

    SaveMl307InfoToSettings(get_string("revision"), get_string("imei"), get_string("iccid"));
    cJSON_Delete(root);
}

std::string DualNetworkBoard::LoadCachedMl307InfoJson() const {
    Settings settings("network", false);
    const std::string revision = settings.GetString(kMl307RevisionKey, "");
    const std::string imei = settings.GetString(kMl307ImeiKey, "");
    const std::string iccid = settings.GetString(kMl307IccidKey, "");

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "available", ml307_available_);
    if (!revision.empty()) {
        cJSON_AddStringToObject(root, "revision", revision.c_str());
    }
    if (!imei.empty()) {
        cJSON_AddStringToObject(root, "imei", imei.c_str());
    }
    if (!iccid.empty()) {
        cJSON_AddStringToObject(root, "iccid", iccid.c_str());
    }

    char* rendered = cJSON_PrintUnformatted(root);
    std::string result = rendered != nullptr ? rendered : "{}";
    if (rendered != nullptr) {
        cJSON_free(rendered);
    }
    cJSON_Delete(root);
    return result;
}

std::string DualNetworkBoard::GetMl307InfoJson() {
    auto* ml307_board = dynamic_cast<Ml307Board*>(current_board_.get());
    if (ml307_board != nullptr) {
        const std::string info_json = ml307_board->GetModemInfoJson();
        SaveMl307InfoFromJson(info_json);
        return info_json;
    }
    return LoadCachedMl307InfoJson();
}

void DualNetworkBoard::SwitchNetworkType() {
    const char* hint = (network_type_ == NetworkType::WIFI) ? Lang::Strings::SWITCH_TO_4G_NETWORK
                                                            : Lang::Strings::SWITCH_TO_WIFI_NETWORK;
    if (network_type_ == NetworkType::WIFI) {
        /* Allow a fresh presence probe after user explicitly asks for 4G. */
        Settings settings("network", true);
        settings.SetBool(kMl307ProbedKey, false);
        SaveNetworkTypeToSettings(NetworkType::ML307);
    } else {
        SaveNetworkTypeToSettings(NetworkType::WIFI);
    }
    ScheduleNetworkRestartHintAndReboot(hint);
}

void DualNetworkBoard::SetNetworkType(NetworkType type) {
    if (type == NetworkType::ML307 && !ml307_available_) {
        auto display = GetDisplay();
        if (display != nullptr) {
            display->ShowNotification(Lang::Strings::SETTINGS_NO_4G_NOTIFY);
        }
        return;
    }
    if (network_type_ == type) {
        auto display = GetDisplay();
        if (display != nullptr) {
            display->ShowNotification(type == NetworkType::ML307 ? Lang::Strings::ALREADY_ON_4G
                                                                 : Lang::Strings::ALREADY_ON_WIFI);
        }
        return;
    }
    SaveNetworkTypeToSettings(type);
    const char* hint = (type == NetworkType::ML307) ? Lang::Strings::SWITCH_TO_4G_NETWORK
                                                    : Lang::Strings::SWITCH_TO_WIFI_NETWORK;
    ScheduleNetworkRestartHintAndReboot(hint);
}

void DualNetworkBoard::EnterWifiConfigMode() {
    auto* wifi_board = dynamic_cast<WifiBoard*>(current_board_.get());
    if (wifi_board != nullptr) {
        wifi_board->EnterWifiConfigMode();
        return;
    }

    ESP_LOGW(TAG, "EnterWifiConfigMode requested while current network is ML307, switching to WiFi");
    SaveNetworkTypeToSettings(NetworkType::WIFI);
    ScheduleNetworkRestartHintAndReboot(Lang::Strings::ENTERING_WIFI_CONFIG_MODE);
}

 
std::string DualNetworkBoard::GetBoardType() {
    return current_board_->GetBoardType();
}

void DualNetworkBoard::StartNetwork() {
    auto display = Board::GetInstance().GetDisplay();
    SelectInitialNetworkIfNeeded();

    if (network_type_ == NetworkType::WIFI) {
        display->SetStatus(Lang::Strings::CONNECTING);
        // Wait on PSRAM stack; StartNetwork touches NVS/flash and must run internally
        // (esp_task_stack_is_sane_cache_disabled assert if stack is in PSRAM).
        const BaseType_t ok = CreatePsramStackTask([](void* arg) {
            auto* self = static_cast<DualNetworkBoard*>(arg);
            self->WaitForMl307ProbeIdle();
            vTaskDelay(pdMS_TO_TICKS(500));
            const BaseType_t int_ok = xTaskCreate([](void* p) {
                auto* board = static_cast<DualNetworkBoard*>(p);
                board->current_board_->StartNetwork();
                vTaskDelete(nullptr);
            }, "net_boot_int", 12 * 1024, self, 3, nullptr);
            if (int_ok != pdPASS) {
                ESP_LOGE(TAG, "Failed to create net_boot_int task");
            }
            vTaskDelete(nullptr);
        }, "net_boot", 3072, this, 3, nullptr);
        if (ok != pdPASS) {
            ESP_LOGE(TAG, "Failed to create net_boot task");
            display->SetStatus(Lang::Strings::ERROR);
        }
        return;
    }

    display->SetStatus(Lang::Strings::DETECTING_MODULE);
    current_board_->StartNetwork();
}

void DualNetworkBoard::OnNetworkConnected() {
}

void DualNetworkBoard::OnActivationComplete() {
    if (auto_select_done_ && network_type_ == NetworkType::WIFI) {
        /* Never start UHCI/GDMA on the idle WiFi path. Failed presence Detect
         * (no module / baud timeout) has left delayed FreeRTOS / AFE panics on
         * esp-vocat and other DualNetwork boards. Presence is probed only when
         * the user switches to 4G (ProbeMl307Presence / SwitchNetworkType). */
        Settings settings("network", true);
        if (!settings.GetBool(kMl307ProbedKey, false)) {
            settings.SetBool(kMl307ProbedKey, true);
            /* Keep existing ml307_available_ from NVS; default remains false. */
        }
        ESP_LOGI(TAG, "Skip ML307 deferred UHCI probe on WiFi (available=%d)",
                 ml307_available_ ? 1 : 0);
    }
}

void DualNetworkBoard::SetNetworkEventCallback(NetworkEventCallback callback) {
    network_event_callback_ = std::move(callback);
    ApplyNetworkEventCallback();
}

NetworkInterface* DualNetworkBoard::GetNetwork() {
    return current_board_->GetNetwork();
}

const char* DualNetworkBoard::GetNetworkStateIcon() {
    return current_board_->GetNetworkStateIcon();
}

bool DualNetworkBoard::IsNetworkAssociated() const {
    return current_board_ != nullptr && current_board_->IsNetworkAssociated();
}

void DualNetworkBoard::NotifyMqttTransportFailure(int err) {
    if (current_board_ != nullptr) {
        current_board_->NotifyMqttTransportFailure(err);
    }
}

void DualNetworkBoard::NotifyMqttTransportSuccess() {
    if (current_board_ != nullptr) {
        current_board_->NotifyMqttTransportSuccess();
    }
}

void DualNetworkBoard::SetPowerSaveLevel(PowerSaveLevel level) {
    current_board_->SetPowerSaveLevel(level);
}

std::string DualNetworkBoard::GetBoardJson() {   
    return current_board_->GetBoardJson();
}

std::string DualNetworkBoard::GetBaseStationJson() {
    if (current_board_ == nullptr) {
        return "";
    }
    return current_board_->GetBaseStationJson();
}

std::string DualNetworkBoard::GetDeviceStatusJson() {
    return current_board_->GetDeviceStatusJson();
}
