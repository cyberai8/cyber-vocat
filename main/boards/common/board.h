#ifndef BOARD_H
#define BOARD_H

#include <http.h>
#include <web_socket.h>
#include <mqtt.h>
#include <udp.h>
#include <string>
#include <functional>
#include <network_interface.h>
#include <sdkconfig.h>

#include "led/led.h"
#include "backlight.h"
#include "camera.h"
#include "assets.h"
#include "music.h"
#if CONFIG_BOARD_TYPE_CYBER_VOCAT
#include "boards/cyber-vocat/vocat_doa_types.h"
#include "boards/cyber-vocat/base_control.h"
#elif CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
#include "boards/esp-vocat-v1_2/vocat_doa_types.h"
#include "boards/esp-vocat-v1_2/base_control.h"
#else
#include "boards/esp-vocat/vocat_doa_types.h"
#include "boards/esp-vocat/base_control.h"
#endif
/**
 * Network events for unified callback
 */
enum class NetworkEvent {
    Scanning,              // Network is scanning (WiFi scanning, etc.)
    Connecting,            // Network is connecting (data: SSID/network name)
    Connected,             // Network connected successfully (data: SSID/network name)
    Disconnected,          // Network disconnected
    WifiConfigModeEnter,   // Entered WiFi configuration mode
    WifiConfigModeExit,    // Exited WiFi configuration mode
    // Cellular modem specific events
    ModemDetecting,        // Detecting modem (baud rate, module type)
    ModemErrorNoSim,       // No SIM card detected
    ModemErrorRegDenied,   // Network registration denied
    ModemErrorInitFailed,  // Modem initialization failed
    ModemErrorTimeout      // Operation timeout
};

// Power save level enumeration
enum class PowerSaveLevel {
    LOW_POWER,    // Maximum power saving (lowest power consumption)
    BALANCED,     // Medium power saving (balanced)
    PERFORMANCE,  // No power saving (maximum power consumption / full performance)
};

// Network event callback type (event, data)
// data contains additional info like SSID for Connecting/Connected events
using NetworkEventCallback = std::function<void(NetworkEvent event, const std::string& data)>;

void* create_board();
class AudioCodec;
class Display;
class Board {
private:
    Board(const Board&) = delete; // 禁用拷贝构造函数
    Board& operator=(const Board&) = delete; // 禁用赋值操作

protected:
    Board();
    std::string GenerateUuid();

    // 软件生成的设备唯一标识
    std::string uuid_;
    // 音乐播放器实例
    Music *music_;
public:
    static Board& GetInstance() {
        static Board* instance = static_cast<Board*>(create_board());
        return *instance;
    }

    virtual ~Board();
    virtual std::string GetBoardType() = 0;
    virtual std::string GetUuid() { return uuid_; }
    virtual Backlight* GetBacklight() { return nullptr; }
    virtual Led* GetLed();
    virtual AudioCodec* GetAudioCodec() = 0;
    virtual bool GetTemperature(float& esp32temp);
    virtual Display* GetDisplay();
    virtual Camera* GetCamera();
    virtual NetworkInterface* GetNetwork() = 0;
    virtual void StartNetwork() = 0;
    virtual void SetNetworkEventCallback(NetworkEventCallback callback) { (void)callback; }
    virtual const char* GetNetworkStateIcon() = 0;
    /** True when the active link is associated (WiFi STA joined, etc.). Default true. */
    virtual bool IsNetworkAssociated() const { return true; }
    /** MQTT/TCP transport failed; WiFi boards may soft-recover after repeated unreachables. */
    virtual void NotifyMqttTransportFailure(int err) { (void)err; }
    /** MQTT connected again — clear degraded link UI / failure streak. */
    virtual void NotifyMqttTransportSuccess() {}
    virtual bool GetBatteryLevel(int &level, bool& charging, bool& discharging);
    virtual std::string GetSystemInfoJson();
    virtual void SetPowerSaveLevel(PowerSaveLevel level) = 0;
    virtual std::string GetBoardJson() = 0;
    virtual std::string GetBaseStationJson() { return ""; }
    virtual std::string GetDeviceStatusJson() = 0;

    virtual Music *GetMusic();

    virtual void SetAfeDataProcessCallback(std::function<void(const int16_t *audio_data, size_t total_bytes)> callback) { (void)callback; }
    virtual void SetVadStateChangeCallback(std::function<void(bool speaking)> callback) { (void)callback; }
    virtual void SetAudioDataProcessedCallback(std::function<void(const int16_t *audio_data, size_t bytes_per_channel, size_t channels)> callback) { (void)callback; }
    virtual void SetAudioAnalysisMode(AudioAnalysisMode mode) { (void)mode; }
    virtual AudioAnalysisMode GetAudioAnalysisMode() const { return AudioAnalysisMode::DISABLED; }
    /** Allocate optional audio-analysis resources without starting analysis. */
    virtual void PrepareAudioAnalysis() {}
    /** Stop analysis, clear callbacks, and release optional algorithm resources. */
    virtual void ReleaseAudioAnalysisResources() {
        SetAudioAnalysisMode(AudioAnalysisMode::DISABLED);
        SetVadStateChangeCallback(nullptr);
        SetAudioDataProcessedCallback(nullptr);
    }
    /** Free DOA task/buffers before BLUFI when internal SRAM is tight. */
    virtual void ReleaseDoaForBlufiProvisioning() {}
    virtual BaseControl* GetBaseControl() { return nullptr; }
    virtual void OnEnterIdleFromConversation() {}
    virtual void RequestPowerOff(const char* message = nullptr) { (void)message; }
    /** True once hardware/UI shutdown has started; skip audio reopen/wake-word. */
    virtual bool IsPowerOffInProgress() const { return false; }
    /** Optional hook after network is up. */
    virtual void OnNetworkConnected() {}
    /** Optional hook after activation completes (e.g. deferred ML307 presence probe). */
    virtual void OnActivationComplete() {}
};

#define DECLARE_BOARD(BOARD_CLASS_NAME) \
void* create_board() { \
    return new BOARD_CLASS_NAME(); \
}

#endif // BOARD_H
