#ifndef WIFI_BOARD_H
#define WIFI_BOARD_H

#include "board.h"
#include <cstdint>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <esp_timer.h>

class WifiBoard : public Board {
protected:
    esp_timer_handle_t connect_timer_ = nullptr;
    bool in_config_mode_ = false;
    NetworkEventCallback network_event_callback_ = nullptr;

    virtual std::string GetBoardJson() override;

    /**
     * Handle network event (called from WiFi manager callbacks)
     * @param event The network event type
     * @param data Additional data (e.g., SSID for Connecting/Connected events)
     */
    void OnNetworkEvent(NetworkEvent event, const std::string& data = "");

    /**
     * Start WiFi connection attempt
     */
    void TryWifiConnect();

    /** Register WifiManager -> OnNetworkEvent forwarding (safe to call repeatedly). */
    void RegisterWifiManagerEventCallback();

    /** Hotspot provisioning finished: reboot after credentials are saved. */
    void HandleHotspotProvisioningComplete();

    /**
     * Enter WiFi configuration mode
     */
    void StartWifiConfigMode(bool clear_wifi_list = true);

    /**
     * WiFi connection timeout callback
     */
    static void OnWifiConnectTimeout(void* arg);

public:
    WifiBoard();
    virtual ~WifiBoard();
    
    virtual std::string GetBoardType() override;
    
    /**
     * Start network connection asynchronously
     * This function returns immediately. Network events are notified through the callback set by SetNetworkEventCallback().
     */
    virtual void StartNetwork() override;
    
    virtual NetworkInterface* GetNetwork() override;
    virtual void SetNetworkEventCallback(NetworkEventCallback callback) override;
    virtual const char* GetNetworkStateIcon() override;
    virtual void SetPowerSaveLevel(PowerSaveLevel level) override;
    virtual AudioCodec* GetAudioCodec() override { return nullptr; }
    virtual std::string GetDeviceStatusJson() override;
    
    /**
     * Enter WiFi configuration mode (thread-safe, can be called from any task)
     */
    void EnterWifiConfigMode(bool clear_wifi_list = true);

    /**
     * Reboot into BLUFI provisioning (required when already running — frees BT/display RAM).
     */
    void ResetWifiConfiguration(bool clear_wifi_list = true);
    
    /**
     * Check if in WiFi config mode
     */
    bool IsInWifiConfigMode() const;

    bool IsNetworkAssociated() const override;
    void NotifyMqttTransportFailure(int err) override;
    void NotifyMqttTransportSuccess() override;

private:
    void SoftRecoverWifiStation();
    void RefreshNetworkIconSoon();

    int mqtt_unreachable_streak_ = 0;
    bool network_link_degraded_ = false;
    int64_t last_wifi_soft_recover_us_ = 0;
    bool wifi_soft_recover_pending_ = false;
};

#endif // WIFI_BOARD_H
