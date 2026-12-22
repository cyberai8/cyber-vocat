#ifndef BASE_CONTROL_H
#define BASE_CONTROL_H

#include "sdkconfig.h"
#include "vocat_doa_types.h"
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <atomic>
#include <functional>
#include <cstdint>

class Display;

class BaseControl {
public:
    using SetModeFn = std::function<void(AudioAnalysisMode)>;
    using GetModeFn = std::function<AudioAnalysisMode()>;
    using GetDisplayFn = std::function<Display*()>;

    BaseControl(SetModeFn set_mode, GetModeFn get_mode, GetDisplayFn get_display);
    ~BaseControl();

    void Initialize(uint8_t pcb_version);
    bool IsOnline() const;
    void HandleCommand(uint8_t cmd, uint8_t *data, int data_len);
    bool WaitForCalibrationComplete(int timeout_ms = 30000);

private:
    SetModeFn set_mode_;
    GetModeFn get_mode_;
    GetDisplayFn get_display_;
    std::atomic<int64_t> last_heartbeat_time_;
    esp_timer_handle_t heartbeat_check_timer_;
    SemaphoreHandle_t calibrate_semaphore_;
    static constexpr int64_t HEARTBEAT_TIMEOUT_MS = 2000;
    static constexpr int64_t HEARTBEAT_REINSERT_GAP_MS = 1200;

    void ScheduleAudioProfileRefresh();
    void MarkOffline(const char* reason);
    static void HeartbeatCheckTimerCallback(void* arg);
    static void CmdCallback(uint8_t cmd, uint8_t *data, int data_len, void *user_ctx);
};

#endif // BASE_CONTROL_H
