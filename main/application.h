#ifndef _APPLICATION_H_
#define _APPLICATION_H_

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <esp_timer.h>
#include <sdkconfig.h>

#include <string>
#include <mutex>
#include <deque>
#include <memory>
#include <functional>
#include <atomic>

#include "protocol.h"
#include "ota.h"
#include "audio_service.h"
#include "device_state.h"
#include "device_state_machine.h"

#include <cJSON.h>

// Main event bits
#define MAIN_EVENT_SCHEDULE             (1 << 0)
#define MAIN_EVENT_SEND_AUDIO           (1 << 1)
#define MAIN_EVENT_WAKE_WORD_DETECTED   (1 << 2)
#define MAIN_EVENT_VAD_CHANGE           (1 << 3)
#define MAIN_EVENT_ERROR                (1 << 4)
#define MAIN_EVENT_ACTIVATION_DONE      (1 << 5)
#define MAIN_EVENT_CLOCK_TICK           (1 << 6)
#define MAIN_EVENT_NETWORK_CONNECTED    (1 << 7)
#define MAIN_EVENT_NETWORK_DISCONNECTED (1 << 8)
#define MAIN_EVENT_TOGGLE_CHAT          (1 << 9)
#define MAIN_EVENT_START_LISTENING      (1 << 10)
#define MAIN_EVENT_STOP_LISTENING       (1 << 11)
#define MAIN_EVENT_STATE_CHANGED        (1 << 12)


enum AecMode {
    kAecOff,
    kAecOnDeviceSide,
    kAecOnServerSide,
};

class Application {
public:
    static Application& GetInstance() {
        static Application instance;
        return instance;
    }
    // Delete copy constructor and assignment operator
    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    /**
     * Initialize the application
     * This sets up display, audio, network callbacks, etc.
     * Network connection starts asynchronously.
     */
    void EarlyPrepareActivation();
    void Initialize();

    /**
     * Run the main event loop
     * This function runs in the main task and never returns.
     * It handles all events including network, state changes, and user interactions.
     */
    void Run();

    DeviceState GetDeviceState() const { return state_machine_.GetState(); }
    bool IsVoiceDetected() const { return audio_service_.IsVoiceDetected(); }
    
    /**
     * Request state transition
     * Returns true if transition was successful
     */
    bool SetDeviceState(DeviceState state);

    /**
     * Schedule a callback to be executed in the main task
     */
    void Schedule(std::function<void()>&& callback);

    /**
     * Alert with status, message, emotion and optional sound
     */
    void Alert(const char* status, const char* message, const char* emotion = "", const std::string_view& sound = "");
    void DismissAlert();

    void AbortSpeaking(AbortReason reason);

    /**
     * Toggle chat state (event-based, thread-safe)
     * Sends MAIN_EVENT_TOGGLE_CHAT to be handled in Run()
     */
    void ToggleChatState();

    /**
     * Start listening (event-based, thread-safe)
     * Sends MAIN_EVENT_START_LISTENING to be handled in Run()
     */
    void StartListening();

    /**
     * Stop listening (event-based, thread-safe)
     * Sends MAIN_EVENT_STOP_LISTENING to be handled in Run()
     */
    void StopListening();

    /** Telnet 听写页：开始拾音并转发 STT。 */
    void BeginDictationHold();
    /** 结束拾音；clear_connector 为 true 时清空 Connector 合并文本。 */
    void EndDictationHold(bool clear_connector = true);
    void ClearDictationConnectorState();
    void ToggleDictationHold();

    void Reboot();
    void WakeWordInvoke(const std::string& wake_word);
    bool UpgradeFirmware(const std::string& url, const std::string& version = "");
    bool CanEnterSleepMode();
    void SendMcpMessage(const std::string& payload);
    void SetAecMode(AecMode mode);
    AecMode GetAecMode() const { return aec_mode_; }
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
    /** 按 NVS 中的声源定位 / 实时聊天偏好重建音频采集与 AFE（互斥）。 */
    void ApplyVocatAudioExperienceFromSettings();
    void EnsureVocatAudioForListening(bool enable_aec_now = true);
    void EnsureVocatAudioForIdle();
    void SetVocatDoaEnabled(bool enabled);
    void SetVocatRealtimeChatEnabled(bool enabled);
#endif
    void PlaySound(const std::string_view& sound);
    void PlaySound(const std::string_view& sound, int transient_volume);
    AudioService& GetAudioService() { return audio_service_; }
    
    /**
     * Reset protocol resources (thread-safe)
     * Can be called from any task to release resources allocated after network connected
     * This includes closing audio channel, resetting protocol and ota objects
     */
    void ResetProtocol();
    void TriggerWakeWord(const std::string& wake_word);

    // 新增：接收外部音频数据（如音乐播放）
    void AddAudioData(AudioStreamPacket&& packet);
    /** Before local MP3 playback, stop/flush conversation audio so the song intro is not clipped or mixed with TTS. */
    void PrepareForLocalMusicPlayback(const char* reason = nullptr);
    void SwitchToIdle();
    /** Home chat is visible now; re-arm idle capture/wake word even if state was already idle. */
    void ArmHomeChatIdle();

    /** Raw JSON on protocol (must run on main loop or via Schedule). */
    void SendProtocolJson(const std::string& json);
    /** Route label sent in session.update: "xiaozhi" | "openclaw" | "dictation". */
    void SetChatRouteMode(const std::string& route);
    void SendChatRouteUpdate();
    const std::string& GetChatRouteMode() const { return chat_route_mode_; }
    bool IsChatRouteNone() const { return chat_route_mode_ == "none"; }
    /** 与圆环界面绑定的 ASR 策略，供商家云分流（见 asr_strategy 字段）。 */
    static std::string AsrStrategyForRoute(const std::string& route);
    std::string AsrStrategyForCurrentRoute() const { return AsrStrategyForRoute(chat_route_mode_); }
    ListeningMode GetListeningModeForRoute(const std::string& route) const;
    ListeningMode GetListeningModeForCurrentRoute() const { return GetListeningModeForRoute(chat_route_mode_); }

    /** 听写经云转发时：把电脑端显示模式同步给 Connector（subtitle | inject）。 */
    void SendDictationConnectorPcMode(const std::string& mode);
    /** 注入模式下：向前台焦点发送 Enter（提交上一段已注入文字）。 */
    void SendDictationConnectorEnter();
    /** 听写页/开始传输：通知 Connector 悬浮字幕；start_transmit 为 true 时重置缓冲并记录注入目标。 */
    void SendDictationConnectorSubtitleSession(bool active, bool start_transmit = false);
    /** 本段拾音结束（点聆听波纹）：触发 Connector 再注入一次，不清已显示文字。 */
    void SendDictationConnectorSegmentEnd();

private:
    Application();
    ~Application();

    std::mutex mutex_;
    std::deque<std::function<void()>> main_tasks_;
    std::unique_ptr<Protocol> protocol_;
    EventGroupHandle_t event_group_ = nullptr;
    esp_timer_handle_t clock_timer_handle_ = nullptr;
    DeviceStateMachine state_machine_;
    ListeningMode listening_mode_ = kListeningModeAutoStop;
    AecMode aec_mode_ = kAecOff;
    std::string last_error_message_;
    AudioService audio_service_;
    std::unique_ptr<Ota> ota_;

    bool has_server_time_ = false;
    bool aborted_ = false;
    bool assets_version_checked_ = false;
    bool play_popup_on_listening_ = false;  // Flag to play popup sound after state changes to listening
    bool wake_popup_audio_queued_ = false;
    bool start_listening_pending_ = false;  // Re-try listening request after transient state transitions.
    int clock_ticks_ = 0;
    bool activation_in_progress_ = false;
    TaskHandle_t activation_worker_handle_ = nullptr;
    TaskHandle_t pet_metrics_task_handle_ = nullptr;
    TaskHandle_t main_loop_task_handle_ = nullptr;
    DeviceState last_state_ = kDeviceStateUnknown;
    esp_timer_handle_t tts_watchdog_timer_ = nullptr;
    /** "none" until user picks Home / OpenClaw / 听写 from the ring menu (avoids stray server chat). */
    std::string chat_route_mode_ = "none";
    /** Last successfully queued session.update fields (dedupe duplicate publishes). */
    std::string last_sent_chat_route_;
    std::string last_sent_asr_strategy_;
    bool dictation_hold_active_ = false;
    bool rebind_flow_running_ = false;
    int64_t speaking_entered_time_us_ = 0;
    bool preserve_tts_audio_queue_ = false;
    /** Set synchronously on TTS start so early UDP is accepted before speaking state. */
    bool tts_expecting_audio_ = false;
    /** Incremented on every tts/start so an old tts/stop drain cannot end a newer turn. */
    std::atomic<uint32_t> tts_turn_id_{0};
    uint32_t tts_audio_packets_ = 0;
    std::atomic<uint32_t> incoming_audio_drop_count_{0};
    int64_t last_tts_audio_packet_time_us_ = 0;
    int64_t tts_turn_started_time_us_ = 0;
    bool tts_sentence_text_seen_ = false;
    /** Deduplicate identical sentence_start within the same TTS turn. */
    uint32_t last_tts_sentence_turn_id_ = 0;
    std::string last_tts_sentence_text_;
    bool pending_long_tts_request_ = false;
    bool tts_long_response_mode_ = false;
    /** Server goodbye / session teardown: TTS must drain to idle, not re-listen. */
    bool end_chat_session_pending_ = false;
    /** Listening health: dialog activity (STT/TTS) vs mic uplink. */
    int64_t listening_entered_us_ = 0;
    int64_t last_listening_dialog_activity_us_ = 0;
    int64_t last_audio_uplink_us_ = 0;
    int listening_encode_busy_ticks_ = 0;
    bool listening_processor_recover_attempted_ = false;
    int udp_audio_send_failures_ = 0;
    int64_t last_udp_audio_send_failure_us_ = 0;
    bool IsDictationListenOnlySession() const;

    void StartTtsPlaybackDrainTo(DeviceState target_after_playback, uint32_t turn_id);
    void RecoverTtsWatchdogTo(DeviceState target_after_recovery);
    uint64_t TtsWatchdogTimeoutUs() const;
    void ArmTtsWatchdog(uint64_t timeout_us = 30000000ULL);
    void DisarmTtsWatchdog();
    void NoteListeningDialogActivity();
    void CheckListeningHealthOnClockTick();
    void RecoverStuckListening(const char* reason);
    /** Stop listen + close UDP; match manual idle so server silence nudges stop. */
    void EndChatAudioSession(bool send_goodbye);
    void SwitchToIdleOnMainLoop();
    void ArmHomeChatIdleOnMainLoop();

    // Event handlers
    void HandleStateChangedEvent();
    void HandleToggleChatEvent();
    void HandleStartListeningEvent();
    void HandleStopListeningEvent();
    void HandleNetworkConnectedEvent();
    void HandleNetworkDisconnectedEvent();
    void HandleActivationDoneEvent();
    void HandleWakeWordDetectedEvent();
    void ContinueOpenAudioChannel(ListeningMode mode);
    void ContinueWakeWordInvoke(const std::string& wake_word);

    // Activation task (runs in background)
    void ActivationTask();
    void EnsureActivationWorker();
    void EnsureSrModelsLoaded();
    void StartActivationTask();
    void RunOnMainLoop(std::function<void()> fn);
    /** Run on main task (internal stack); block caller until done. Required before flash/NVS from PSRAM-stack workers. */
    void RunOnMainLoopBlocking(std::function<void()> fn);
    /** OTA flash/cache operations must not run on PSRAM task stacks. */
    bool UpgradeFirmwareOnMainLoop(const std::string& url, const std::string& version);
    void PetMetricsTask();

    // Helper methods
    void CheckAssetsVersion();
    void CheckNewVersion();
    void InitializeProtocol();
    void EnterRebindFlow(const std::string& reason);
    void ShowActivationCode(const std::string& code, const std::string& message);
    void SetListeningMode(ListeningMode mode);
    ListeningMode GetDefaultListeningMode() const;

    void HandleNotifyTaskEvent(const cJSON* root);
    void EmitNotifyAck(const std::string& notify_id, const std::string& task_id, const std::string& device_id);
    void EmitNotifyPlayed(const std::string& notify_id, const std::string& task_id, const std::string& device_id,
                          int play_duration_ms);
    void ClearBridgePlayedPending();
    bool BridgeNotifyRecentlySeen(const std::string& id);
    void BridgeMarkNotifySeen(const std::string& id);

    static constexpr size_t kBridgeNotifyDedupe = 24;
    std::string bridge_recent_notify_ids_[kBridgeNotifyDedupe];
    size_t bridge_notify_dedupe_idx_ = 0;
    bool bridge_awaiting_played_ = false;
    int bridge_played_deadline_clock_ = 0;
    std::string bridge_pending_notify_id_;
    std::string bridge_pending_task_id_;
    
    // State change handler called by state machine
    void OnStateChanged(DeviceState old_state, DeviceState new_state);
};


class TaskPriorityReset {
public:
    TaskPriorityReset(BaseType_t priority) {
        original_priority_ = uxTaskPriorityGet(NULL);
        vTaskPrioritySet(NULL, priority);
    }
    ~TaskPriorityReset() {
        vTaskPrioritySet(NULL, original_priority_);
    }

private:
    BaseType_t original_priority_;
};

#endif // _APPLICATION_H_
