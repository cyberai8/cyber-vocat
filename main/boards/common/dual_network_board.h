#ifndef DUAL_NETWORK_BOARD_H
#define DUAL_NETWORK_BOARD_H

#include "board.h"
#include "wifi_board.h"
#include "ml307_board.h"
#include <memory>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

//enum NetworkType
enum class NetworkType {
    WIFI,
    ML307
};

// 双网络板卡类，可以在WiFi和ML307之间切换
class DualNetworkBoard : public Board {
private:
    // 使用基类指针存储当前活动的板卡
    std::unique_ptr<Board> current_board_;
    NetworkType network_type_ = NetworkType::ML307;  // Default to ML307

    // ML307的引脚配置
    gpio_num_t ml307_tx_pin_;
    gpio_num_t ml307_rx_pin_;
    gpio_num_t ml307_dtr_pin_;
    gpio_num_t ml307_power_en_pin_;
    uart_port_t ml307_uart_num_;
    TaskHandle_t ml307_probe_task_handle_ = nullptr;
    bool auto_select_done_ = false;
    NetworkEventCallback network_event_callback_;
    
    // 从Settings加载网络类型
    NetworkType LoadNetworkTypeFromSettings(int32_t default_net_type);
    
    // 保存网络类型到Settings
    void SaveNetworkTypeToSettings(NetworkType type);

    // 初始化当前网络类型对应的板卡
    void InitializeCurrentBoard();
    void ConfigureMl307PowerPin();
    void SetMl307Power(bool enabled);
    void StartMl307AvailabilityProbe();
    bool WaitForIdleMl307ProbeWindow();
    void Ml307AvailabilityProbeTask();
    void WaitForMl307ProbeIdle();
    bool ProbeMl307Presence(int delay_ms, int timeout_ms);
    void SelectInitialNetworkIfNeeded();
    void ApplyNetworkEventCallback();
    void SaveMl307InfoToSettings(const std::string& revision, const std::string& imei, const std::string& iccid);
    void SaveMl307InfoFromJson(const std::string& json);
    std::string LoadCachedMl307InfoJson() const;
 
public:
    DualNetworkBoard(gpio_num_t ml307_tx_pin, gpio_num_t ml307_rx_pin, gpio_num_t ml307_dtr_pin = GPIO_NUM_NC,
                     int32_t default_net_type = 1, gpio_num_t ml307_power_en_pin = GPIO_NUM_NC,
                     uart_port_t ml307_uart_num = UART_NUM_1);
    virtual ~DualNetworkBoard() = default;
 
    // 切换网络类型
    void SwitchNetworkType();
    void SetNetworkType(NetworkType type);
    void EnterWifiConfigMode();
    
    // 获取当前网络类型
    NetworkType GetNetworkType() const { return network_type_; }
    bool IsMl307Available() const { return ml307_available_; }
    std::string GetMl307InfoJson();
    
    // 获取当前活动的板卡引用
    Board& GetCurrentBoard() const { return *current_board_; }
    
    // 重写Board接口
    virtual std::string GetBoardType() override;
    virtual void StartNetwork() override;
    virtual void SetNetworkEventCallback(NetworkEventCallback callback) override;
    virtual NetworkInterface* GetNetwork() override;
    virtual const char* GetNetworkStateIcon() override;
    virtual bool IsNetworkAssociated() const override;
    virtual void NotifyMqttTransportFailure(int err) override;
    virtual void NotifyMqttTransportSuccess() override;
    virtual void SetPowerSaveLevel(PowerSaveLevel level) override;
    virtual std::string GetBoardJson() override;
    virtual std::string GetBaseStationJson() override;
    virtual std::string GetDeviceStatusJson() override;
    virtual void OnNetworkConnected() override;
    virtual void OnActivationComplete() override;

private:
    bool ml307_available_ = false;
};

#endif // DUAL_NETWORK_BOARD_H 
