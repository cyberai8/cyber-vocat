#include "application.h"
#include "board.h"
#include "display.h"
#include "vocat_ui_display.h"
#if CONFIG_USE_EMOTE_MESSAGE_STYLE
#include "emote_display.h"
#endif
#include "system_info.h"
#include "audio_codec.h"
#include "mqtt_protocol.h"
#include "websocket_protocol.h"
#include "assets/lang_config.h"
#include "mcp_server.h"
#include "assets.h"
#include "settings.h"
#include "dictation_forward.h"
#include "system_info.h"
#include "system_time.h"
#include "wifi_manager.h"
#include "psram_task.h"

#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
#include "boards/common/dual_network_board.h"
#include "boards/esp-vocat/esp_vocat_settings.h"
#include "boards/esp-vocat/vocat_doa_types.h"
#endif

#include <sdkconfig.h>
#include <cstring>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_err.h>
#include <esp_heap_caps.h>
#include <freertos/idf_additions.h>
#include <freertos/semphr.h>
#include <cJSON.h>
#include <driver/gpio.h>
#include <arpa/inet.h>
#include <font_awesome.h>
#include <cmath>

#define TAG "Application"

namespace {

constexpr int64_t kTtsWatchdogRecentAudioUs = 8000000;
constexpr uint64_t kTtsWatchdogDefaultUs = 30000000ULL;
/** OpenClaw 桥接：云端先等 Connector/OpenClaw，再 TTS；默认超时易误判。 */
constexpr uint64_t kTtsWatchdogOpenClawUs = 90000000ULL;
constexpr uint64_t kTtsWatchdogExtendUs = 5000000ULL;
constexpr uint64_t kTtsLongWatchdogExtendUs = 10000000ULL;
constexpr int64_t kTtsLongWatchdogMaxUs = 180LL * 1000000LL;
constexpr int64_t kTtsDrainFastRecentAudioUs = 250000;
constexpr int64_t kTtsDrainRecentAudioUs = 1500000;
constexpr int64_t kTtsLongDrainRecentAudioUs = 3500000;
constexpr uint32_t kTtsDrainStepMs = 250;
constexpr uint32_t kTtsDrainMaxMs = 12000;
constexpr uint32_t kTtsLongDrainMaxMs = 60000;
/** No STT/TTS while Listening → return to idle (Realtime never ended otherwise). */
constexpr int64_t kListeningDialogIdleUs = 90LL * 1000000LL;
/** Entered listening but never got STT/TTS — local UDP send may still "succeed" on 4G. */
constexpr int64_t kListeningNoSttUs = 45LL * 1000000LL;
/** No successful UDP/audio uplink after entering Listening → mic path dead. */
constexpr int64_t kListeningUplinkDeadUs = 20LL * 1000000LL;
/** Had uplink before, but no successful SendAudio for this long → mic path stalled. */
constexpr int64_t kListeningUplinkStallUs = 20LL * 1000000LL;
constexpr int64_t kRealtimeListeningNoSttUs = 20LL * 1000000LL;
constexpr int64_t kRealtimeListeningUplinkDeadUs = 8000000LL;
constexpr int64_t kRealtimeListeningUplinkStallUs = 10000000LL;
constexpr size_t kRealtimeLowInternalLargestBlockBytes = 4096;
constexpr size_t kRealtimeAecMinInternalLargestBlockBytes = 12288;
constexpr int64_t kUdpSendStartupGraceUs = 2500000;
constexpr int kUdpSendRecoverFailures = 6;
constexpr int kMl307UdpSendRecoverFailures = 4;
/** Consecutive 1 Hz ticks with encode/send congestion. */
constexpr int kListeningEncodeBusyTicksLimit = 8;

bool IsServerSilenceTimeoutStt(const std::string& text)
{
    return text.find("[SILENCE_TIMEOUT]") != std::string::npos;
}

bool MacAddressEquals(const char* a, const char* b)
{
    if (a == nullptr || b == nullptr) {
        return a == b;
    }
    while (*a != '\0' && *b != '\0') {
        char ca = *a;
        char cb = *b;
        if (ca >= 'A' && ca <= 'Z') {
            ca = static_cast<char>(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = static_cast<char>(cb - 'A' + 'a');
        }
        if (ca != cb) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == *b;
}

bool PauseMusicOnWakeWordIfVisible(Display* display)
{
    auto* ui = vocat::GetVocatUiDisplay(display);
    if (ui == nullptr || !ui->IsMusicPageVisible()) {
        return false;
    }

    auto* music = Board::GetInstance().GetMusic();
    if (music != nullptr && music->MusicPlaying() && !music->IsPaused()) {
        const std::string song_name = music->Get_song_name();
        if (music->Pause()) {
            ui->SyncMusicPlayback(song_name, -1, false);
            ESP_LOGI(TAG, "Wake word paused music playback");
        } else {
            ESP_LOGW(TAG, "Wake word failed to pause music playback");
        }
    } else {
        ESP_LOGI(TAG, "Wake word consumed on music page: music already paused or inactive");
    }
    return true;
}

bool IsToolStatusStt(const std::string& text)
{
    static constexpr const char* kPrefixes[] = {
        "正在调用工具",
        "Calling tool",
    };
    for (const char* prefix : kPrefixes) {
        const size_t prefix_len = std::strlen(prefix);
        if (text.size() >= prefix_len && text.compare(0, prefix_len, prefix) == 0) {
            return true;
        }
    }
    return false;
}

bool IsLongTtsRequestText(const std::string& text)
{
    static constexpr const char* kHearingProblemWords[] = {
        "听不到",
        "听不见",
        "没听到",
        "能听到",
        "听得见",
        "听清",
    };
    for (const char* word : kHearingProblemWords) {
        if (text.find(word) != std::string::npos) {
            return false;
        }
    }

    static constexpr const char* kLongRequestWords[] = {
        "唱",
        "唱歌",
        "来一首",
        "播放",
        "放一首",
        "歌曲",
        "音乐",
    };
    for (const char* word : kLongRequestWords) {
        if (text.find(word) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool IsLongTtsAssistantText(const std::string& text)
{
    static constexpr const char* kLongAssistantWords[] = {
        "演唱中",
        "我试试",
        "开始唱",
        "给你唱",
        "播放",
        "歌曲",
        "音乐",
    };
    for (const char* word : kLongAssistantWords) {
        if (text.find(word) != std::string::npos) {
            return true;
        }
    }
    return false;
}


bool IsExplicitTtsStopCommand(const std::string& text)
{
    static constexpr const char* kStopWords[] = {
        "停止",
        "停一下",
        "停停",
        "别说",
        "不要说",
        "别唱",
        "不要唱",
        "暂停",
        "闭嘴",
        "取消",
    };
    for (const char* word : kStopWords) {
        if (text.find(word) != std::string::npos) {
            return true;
        }
    }
    return false;
}


#if CONFIG_BOARD_TYPE_CYBER_VOCAT
/** Cloud LLM often says「正在关机」without tools/call — intercept STT locally. */
bool HandleCyberVocatLocalPowerOffCommand(const std::string& text)
{
    if (text.empty()) {
        return false;
    }

    static int64_t last_command_us = 0;
    const int64_t now_us = esp_timer_get_time();
    if (now_us - last_command_us < 1500000) {
        return false;
    }

    const bool match =
        text.find("关机") != std::string::npos ||
        text.find("关掉机器") != std::string::npos ||
        text.find("关闭设备") != std::string::npos ||
        text.find("关掉设备") != std::string::npos ||
        text.find("关闭电源") != std::string::npos ||
        text.find("断电") != std::string::npos;
    if (!match) {
        return false;
    }

    last_command_us = now_us;
    ESP_LOGW(TAG, "Cyber-VoCat local voice power-off from STT: %s", text.c_str());

    /* Dedicated task: RequestPowerOff blocks forever after PG2 pulse. */
    BaseType_t ok = xTaskCreate(
        [](void*) {
            vTaskDelay(pdMS_TO_TICKS(400));
            Board::GetInstance().RequestPowerOff(Lang::Strings::DEVICE_SHUTDOWN);
            vTaskDelete(nullptr);
        },
        "voice_power_off", 4096, nullptr, 5, nullptr);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to create voice_power_off task");
        return false;
    }
    return true;
}
#endif

std::string ToolStatusToastText(const std::string& text)
{
    if (text.find("self_music_search_music") != std::string::npos ||
        text.find("self.music.search_music") != std::string::npos) {
        return Lang::Strings::TOOL_SEARCHING_MUSIC;
    }
    return Lang::Strings::TOOL_EXECUTING;
}

std::vector<int16_t> ResampleMonoLinear(const std::vector<int16_t>& input, int src_rate, int dst_rate)
{
    if (input.empty() || src_rate <= 0 || dst_rate <= 0 || src_rate == dst_rate) {
        return input;
    }

    const double ratio = static_cast<double>(dst_rate) / static_cast<double>(src_rate);
    const size_t out_size = std::max<size_t>(1, static_cast<size_t>(std::llround(input.size() * ratio)));
    std::vector<int16_t> output(out_size);
    const double step = static_cast<double>(src_rate) / static_cast<double>(dst_rate);
    for (size_t i = 0; i < out_size; ++i) {
        const double src_pos = static_cast<double>(i) * step;
        const size_t idx = std::min(static_cast<size_t>(src_pos), input.size() - 1);
        const size_t next_idx = std::min(idx + 1, input.size() - 1);
        const double frac = src_pos - static_cast<double>(idx);
        const double sample = static_cast<double>(input[idx]) +
                              (static_cast<double>(input[next_idx]) - static_cast<double>(input[idx])) * frac;
        output[i] = static_cast<int16_t>(std::max(-32768.0, std::min(32767.0, sample)));
    }
    return output;
}

void ApplyMusicPcmGain(std::vector<int16_t>& pcm)
{
    constexpr int kMusicGainPercent = 82;
    for (auto& sample : pcm) {
        const int scaled = static_cast<int>(sample) * kMusicGainPercent / 100;
        sample = static_cast<int16_t>(std::max(-32768, std::min(32767, scaled)));
    }
}

bool ShouldSkipStatusBarUpdateForMusicPage(Display* display)
{
    if (display == nullptr) {
        return false;
    }
    auto* ui = vocat::GetVocatUiDisplay(display);
    if (ui == nullptr) {
        return false;
    }
    return ui->IsMusicPageVisible() || ui->IsIntimacyPageVisible();
}

bool IsNonEmotePageVisible(Display* display)
{
    // 当前“非表情页”按音乐/图片/闹钟/设置等全屏子页处理；圆环主菜单单独走唤醒进 Home。
    if (display == nullptr) {
        return false;
    }
    auto* ui = vocat::GetVocatUiDisplay(display);
    if (ui == nullptr) {
        return false;
    }
    // Home 对话页可见时，允许在表情页上对话/切换状态（即使 settings 等 flag 未及时清掉）。
    if (ui->IsHomeChatVisible()) {
        return false;
    }
    return ui->IsMusicPageVisible() ||
           ui->IsPicturePageVisible() ||
           ui->IsClockPageVisible() ||
           ui->IsSettingsPageVisible() ||
           ui->IsIntimacyPageVisible() ||
           ui->IsTelnetDictationPageVisible() ||
           ui->IsOpenClawPageVisible() ||
           ui->IsHourglassPageVisible();
}

/** 圆环主菜单下唤醒：先切回小智 Home 表情页并设路由，返回 true。 */
bool EnterHomeChatFromRingMenuIfVisible(Display* display)
{
    auto* ui = vocat::GetVocatUiDisplay(display);
    if (ui == nullptr || !ui->IsRingMenuVisible()) {
        return false;
    }
    ui->EnterHomeChatFromRing();
    return true;
}

bool IsTelnetDictationPageOnScreen(Display* display)
{
    if (display == nullptr) {
        return false;
    }
    auto* ui = vocat::GetVocatUiDisplay(display);
    return ui != nullptr && ui->IsTelnetDictationPageVisible();
}

bool IsOpenClawChatPageVisible(Display* display)
{
    if (display == nullptr) {
        return false;
    }
    auto* ui = vocat::GetVocatUiDisplay(display);
    return ui != nullptr && ui->IsOpenClawPageVisible();
}

/** 非表情页拦截手动开麦，但 OpenClaw / 听写转发页有独立按钮开麦。 */
bool IsNonEmotePageBlockingManualChat(Display* display)
{
    return IsNonEmotePageVisible(display) &&
           !IsOpenClawChatPageVisible(display) &&
           !IsTelnetDictationPageOnScreen(display);
}

/** Matches anime-ai-chat-server bridge.OpenClawCapability.reason after session.update → openclaw.status */
static const char* OpenClawStatusToast(const char* reason)
{
    if (reason == nullptr || reason[0] == '\0') {
        return Lang::Strings::OPENCLAW_STATUS_UNKNOWN;
    }
    if (strcmp(reason, "ready") == 0) {
        return Lang::Strings::OPENCLAW_STATUS_READY;
    }
    if (strcmp(reason, "bridge_disabled") == 0) {
        return Lang::Strings::OPENCLAW_STATUS_BRIDGE_OFF;
    }
    if (strcmp(reason, "not_bound") == 0) {
        return Lang::Strings::OPENCLAW_STATUS_NOT_BOUND;
    }
    if (strcmp(reason, "no_agent") == 0) {
        return Lang::Strings::OPENCLAW_STATUS_NO_AGENT;
    }
    if (strcmp(reason, "connector_offline") == 0) {
        return Lang::Strings::OPENCLAW_STATUS_CONNECTOR_OFF;
    }
    return Lang::Strings::OPENCLAW_STATUS_UNAVAILABLE;
}

bool IsMl307Network()
{
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
    auto* dual_board = dynamic_cast<DualNetworkBoard*>(&Board::GetInstance());
    return dual_board != nullptr && dual_board->GetNetworkType() == NetworkType::ML307;
#else
    return false;
#endif
}

#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
bool IsVocatBaseOnline(Board& board)
{
    BaseControl* base = board.GetBaseControl();
    return base != nullptr && base->IsOnline();
}

bool IsVocatDoaAvailable(Board& board)
{
    return EspVocatDoaEnabled() && IsVocatBaseOnline(board);
}

void DisableVocatDoaRuntime(Board& board, bool release_resources)
{
    if (release_resources) {
        board.ReleaseAudioAnalysisResources();
        return;
    }
    board.SetAudioAnalysisMode(AudioAnalysisMode::DISABLED);
    board.SetVadStateChangeCallback(nullptr);
    board.SetAudioDataProcessedCallback(nullptr);
}
#endif

std::string BuildNetworkConnectedMessage(const std::string& data)
{
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
    auto* dual_board = dynamic_cast<DualNetworkBoard*>(&Board::GetInstance());
    if (dual_board != nullptr) {
        return dual_board->GetNetworkType() == NetworkType::ML307
            ? Lang::Strings::MOBILE_NETWORK_CONNECTED
            : Lang::Strings::WIFI_CONNECTED;
    }
#endif

    std::string msg = Lang::Strings::CONNECTED_TO;
    msg += data;
    return msg;
}
} // namespace


Application::Application() {
    event_group_ = xEventGroupCreate();

#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
    EspVocatSettingsWarmup();
#endif

#if CONFIG_USE_DEVICE_AEC && CONFIG_USE_SERVER_AEC
#error "CONFIG_USE_DEVICE_AEC and CONFIG_USE_SERVER_AEC cannot be enabled at the same time"
#elif CONFIG_USE_DEVICE_AEC
    aec_mode_ = kAecOnDeviceSide;
#elif CONFIG_USE_SERVER_AEC
    aec_mode_ = kAecOnServerSide;
#else
    aec_mode_ = kAecOff;
#endif
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
    aec_mode_ = (EspVocatRealtimeChatEnabled() && !EspVocatDoaEnabled()) ? kAecOnDeviceSide : kAecOff;
#endif

    esp_timer_create_args_t clock_timer_args = {
        .callback = [](void* arg) {
            Application* app = (Application*)arg;
            xEventGroupSetBits(app->event_group_, MAIN_EVENT_CLOCK_TICK);
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "clock_timer",
        .skip_unhandled_events = true
    };
    esp_timer_create(&clock_timer_args, &clock_timer_handle_);

    esp_timer_create_args_t tts_watchdog_args = {
        .callback = [](void* arg) {
            auto* app = static_cast<Application*>(arg);
            app->Schedule([app]() {
                if (app->GetDeviceState() != kDeviceStateSpeaking) {
                    return;
                }
                const int64_t now_us = esp_timer_get_time();
                const bool recently_received_tts =
                    app->last_tts_audio_packet_time_us_ > 0 &&
                    now_us - app->last_tts_audio_packet_time_us_ < kTtsWatchdogRecentAudioUs;
                if (recently_received_tts || !app->audio_service_.WaitForPlaybackQueueEmpty(0)) {
                    ESP_LOGW(TAG, "TTS watchdog deferred: audio still active, packets=%lu",
                             static_cast<unsigned long>(app->tts_audio_packets_));
                    app->ArmTtsWatchdog(kTtsWatchdogExtendUs);
                    return;
                }
                if (app->tts_long_response_mode_ &&
                    app->tts_turn_started_time_us_ > 0 &&
                    now_us - app->tts_turn_started_time_us_ < kTtsLongWatchdogMaxUs) {
                    const int64_t elapsed_ms = (now_us - app->tts_turn_started_time_us_) / 1000;
                    ESP_LOGW(TAG, "TTS watchdog deferred: long response grace, packets=%lu elapsed=%ld ms",
                             static_cast<unsigned long>(app->tts_audio_packets_),
                             static_cast<long>(elapsed_ms));
                    app->ArmTtsWatchdog(kTtsLongWatchdogExtendUs);
                    return;
                }
                ESP_LOGW(TAG, "TTS watchdog: no stop/audio completion, packets=%lu",
                         static_cast<unsigned long>(app->tts_audio_packets_));
                if (app->listening_mode_ == kListeningModeManualStop) {
                    app->RecoverTtsWatchdogTo(kDeviceStateIdle);
                } else {
                    app->RecoverTtsWatchdogTo(kDeviceStateListening);
                }
            });
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "tts_watchdog",
        .skip_unhandled_events = true
    };
    esp_timer_create(&tts_watchdog_args, &tts_watchdog_timer_);

}

Application::~Application() {
    if (tts_watchdog_timer_ != nullptr) {
        esp_timer_stop(tts_watchdog_timer_);
        esp_timer_delete(tts_watchdog_timer_);
    }
    if (clock_timer_handle_ != nullptr) {
        esp_timer_stop(clock_timer_handle_);
        esp_timer_delete(clock_timer_handle_);
    }
    vEventGroupDelete(event_group_);
}

bool Application::SetDeviceState(DeviceState state) {
    if (state == kDeviceStateSpeaking) {
        speaking_entered_time_us_ = esp_timer_get_time();
    }
    return state_machine_.TransitionTo(state);
}

void Application::EarlyPrepareActivation() {
    Ota::CacheCheckVersionUrl();
}

void Application::Initialize() {
    Lang::InitFromStorage();
    SystemTime::InitTimezone();
    auto& board = Board::GetInstance();
    SetDeviceState(kDeviceStateStarting);

    // Setup the display
    auto display = board.GetDisplay();
    display->SetupUI();
    // Do not push User-Agent / board string onto emote UI — it maps to the toast/default strip and
    // overlaps the clock; version is already shown via activation notification when applicable.

    // Setup the audio service
    auto codec = board.GetAudioCodec();
    audio_service_.Initialize(codec);
    audio_service_.Start();
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
    if (auto* ui = vocat::GetVocatUiDisplay(display)) {
        ui->ShowBootAnimation();
    }
    PlaySound(Lang::Sounds::OGG_BOOT(), 20);
#endif

    AudioServiceCallbacks callbacks;
    callbacks.on_send_queue_available = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_SEND_AUDIO);
    };
    callbacks.on_wake_word_detected = [this](const std::string& wake_word) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_WAKE_WORD_DETECTED);
    };
    callbacks.on_vad_change = [this](bool speaking) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_VAD_CHANGE);
    };
    audio_service_.SetCallbacks(callbacks);

    DictationForwardInit();

    // Add state change listeners
    state_machine_.AddStateChangeListener([this](DeviceState old_state, DeviceState new_state) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_STATE_CHANGED);
    });

    // Start the clock timer to update the status bar
    esp_timer_start_periodic(clock_timer_handle_, 1000000);

    // Add MCP common tools (only once during initialization)
    auto& mcp_server = McpServer::GetInstance();
    mcp_server.AddCommonTools();
    mcp_server.AddUserOnlyTools();

    // Set network event callback for UI updates and network state handling
    board.SetNetworkEventCallback([this](NetworkEvent event, const std::string& data) {
        auto display = Board::GetInstance().GetDisplay();
        auto* ui = vocat::GetVocatUiDisplay(display);
        const bool suppress_network_toast = ui != nullptr && ui->IsModuleSubPageVisible();
        const auto state = GetDeviceState();
        const bool startup_phase =
            state == kDeviceStateStarting || state == kDeviceStateActivating ||
            state == kDeviceStateWifiConfiguring || state == kDeviceStateUnknown;
        auto show_modem_error = [this](const char* message, const std::string_view& sound) {
            Alert(Lang::Strings::ERROR, message, "triangle_exclamation", sound);
            RunOnMainLoop([message = std::string(message ? message : "")]() {
                auto display = Board::GetInstance().GetDisplay();
                display->SetStatus(message.c_str());
                display->ShowNotification(message.c_str(), 0);
            });
        };
        
        switch (event) {
            case NetworkEvent::Scanning:
                if (!suppress_network_toast) {
                    if (startup_phase) {
                        display->SetStatus(Lang::Strings::SCANNING_WIFI);
                    } else {
                        display->ShowNotification(Lang::Strings::SCANNING_WIFI, 30000);
                    }
                }
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::Connecting: {
                if (!suppress_network_toast) {
                    if (data.empty()) {
                        // Cellular network - registering without carrier info yet
                        display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                    } else {
                        // WiFi or cellular with carrier info
                        std::string msg = Lang::Strings::CONNECT_TO;
                        msg += data;
                        msg += "...";
                        if (startup_phase) {
                            display->SetStatus(msg.c_str());
                        } else {
                            display->ShowNotification(msg.c_str(), 30000);
                        }
                    }
                }
                break;
            }
            case NetworkEvent::Connected: {
                if (!suppress_network_toast) {
                    std::string msg = BuildNetworkConnectedMessage(data);
                    if (startup_phase) {
                        display->SetStatus(msg.c_str());
                    } else {
                        display->ShowNotification(msg.c_str(), 2000);
                    }
                }
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_CONNECTED);
                break;
            }
            case NetworkEvent::Disconnected:
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::WifiConfigModeEnter:
                // WiFi config mode enter is handled by WifiBoard internally
                break;
            case NetworkEvent::WifiConfigModeExit:
                // WiFi config mode exit is handled by WifiBoard internally
                break;
            // Cellular modem specific events
            case NetworkEvent::ModemDetecting:
                display->SetStatus(Lang::Strings::DETECTING_MODULE);
                break;
            case NetworkEvent::ModemErrorNoSim:
                show_modem_error(Lang::Strings::PIN_ERROR, Lang::Sounds::OGG_ERR_PIN());
                break;
            case NetworkEvent::ModemErrorRegDenied:
                show_modem_error(Lang::Strings::REG_ERROR, Lang::Sounds::OGG_ERR_REG());
                break;
            case NetworkEvent::ModemErrorInitFailed:
                show_modem_error(Lang::Strings::MODEM_INIT_ERROR, Lang::Sounds::OGG_EXCLAMATION());
                break;
            case NetworkEvent::ModemErrorTimeout:
                display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                break;
        }
    });

    EnsureSrModelsLoaded();
    EnsureActivationWorker();

    // Start network asynchronously
    board.StartNetwork();

    // Update the status bar immediately to show the network state
    display->UpdateStatusBar(true);
}

void Application::Run() {
    // Set the priority of the main task to 10
    vTaskPrioritySet(nullptr, 10);
    main_loop_task_handle_ = xTaskGetCurrentTaskHandle();

    const EventBits_t ALL_EVENTS = 
        MAIN_EVENT_SCHEDULE |
        MAIN_EVENT_SEND_AUDIO |
        MAIN_EVENT_WAKE_WORD_DETECTED |
        MAIN_EVENT_VAD_CHANGE |
        MAIN_EVENT_CLOCK_TICK |
        MAIN_EVENT_ERROR |
        MAIN_EVENT_NETWORK_CONNECTED |
        MAIN_EVENT_NETWORK_DISCONNECTED |
        MAIN_EVENT_TOGGLE_CHAT |
        MAIN_EVENT_START_LISTENING |
        MAIN_EVENT_STOP_LISTENING |
        MAIN_EVENT_ACTIVATION_DONE |
        MAIN_EVENT_STATE_CHANGED;

    while (true) {
        auto bits = xEventGroupWaitBits(event_group_, ALL_EVENTS, pdTRUE, pdFALSE, portMAX_DELAY);

        if (bits & MAIN_EVENT_ERROR) {
            /* MQTT/socket failure must stop uplink immediately — otherwise encode queue
             * backs up and AFE(FEED) overflows while UI shows "无法连接服务". */
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.ClearUplinkQueues();
            SetDeviceState(kDeviceStateIdle);
            Alert(Lang::Strings::ERROR, last_error_message_.c_str(), "circle_xmark", Lang::Sounds::OGG_EXCLAMATION());
            RunOnMainLoop([message = last_error_message_]() {
                if (message.empty()) {
                    return;
                }
                auto display = Board::GetInstance().GetDisplay();
                display->SetStatus(message.c_str());
            });
        }

        if (bits & MAIN_EVENT_NETWORK_CONNECTED) {
            HandleNetworkConnectedEvent();
        }

        if (bits & MAIN_EVENT_NETWORK_DISCONNECTED) {
            HandleNetworkDisconnectedEvent();
        }

        if (bits & MAIN_EVENT_ACTIVATION_DONE) {
            HandleActivationDoneEvent();
        }

        if (bits & MAIN_EVENT_STATE_CHANGED) {
            HandleStateChangedEvent();
        }

        if (bits & MAIN_EVENT_TOGGLE_CHAT) {
            HandleToggleChatEvent();
        }

        if (bits & MAIN_EVENT_START_LISTENING) {
            HandleStartListeningEvent();
        }

        if (bits & MAIN_EVENT_STOP_LISTENING) {
            HandleStopListeningEvent();
        }

        if (bits & MAIN_EVENT_SEND_AUDIO) {
            const bool on_ml307 = IsMl307Network();
            while (auto packet = audio_service_.PopPacketFromSendQueue()) {
                if (protocol_ && protocol_->SendAudio(std::move(packet))) {
                    last_audio_uplink_us_ = esp_timer_get_time();
                    udp_audio_send_failures_ = 0;
                } else {
                    const int64_t now_us = esp_timer_get_time();
                    if (now_us - last_udp_audio_send_failure_us_ > 2000000) {
                        udp_audio_send_failures_ = 0;
                    }
                    last_udp_audio_send_failure_us_ = now_us;
                    ++udp_audio_send_failures_;
                    ESP_LOGW(TAG, "UDP audio send failed, clear uplink queue (failures=%d%s)",
                             udp_audio_send_failures_, on_ml307 ? ", ml307" : "");
                    while (audio_service_.PopPacketFromSendQueue()) {
                    }
                    break;
                }
            }
        }

        if (bits & MAIN_EVENT_WAKE_WORD_DETECTED) {
            HandleWakeWordDetectedEvent();
        }

        if (bits & MAIN_EVENT_VAD_CHANGE) {
            if (GetDeviceState() == kDeviceStateListening) {
                /* Do not refresh dialog activity on bare VAD — ambient noise would
                 * keep Realtime listening alive forever. STT/TTS note activity. */
                auto led = Board::GetInstance().GetLed();
                led->OnStateChanged();
            }
        }

        if (bits & MAIN_EVENT_SCHEDULE) {
            std::unique_lock<std::mutex> lock(mutex_);
            auto tasks = std::move(main_tasks_);
            lock.unlock();
            for (auto& task : tasks) {
                task();
            }
        }

        if (bits & MAIN_EVENT_CLOCK_TICK) {
            clock_ticks_++;
            if (bridge_awaiting_played_ && bridge_played_deadline_clock_ > 0 &&
                clock_ticks_ >= bridge_played_deadline_clock_) {
                ESP_LOGW(TAG, "bridge notify.played timeout notify_id=%s task_id=%s",
                         bridge_pending_notify_id_.c_str(), bridge_pending_task_id_.c_str());
                EmitNotifyPlayed(bridge_pending_notify_id_, bridge_pending_task_id_,
                                 SystemInfo::GetMacAddress(), 0);
                ClearBridgePlayedPending();
            }
            auto display = Board::GetInstance().GetDisplay();
            if (!ShouldSkipStatusBarUpdateForMusicPage(display)) {
                display->UpdateStatusBar();
            }
            CheckListeningHealthOnClockTick();

            // Print debug info every 10 seconds
            if (clock_ticks_ % 10 == 0) {
                SystemInfo::PrintHeapStats();
            }
        }
    }
}

void Application::HandleNetworkConnectedEvent() {
    ESP_LOGI(TAG, "Network connected");
    Board::GetInstance().OnNetworkConnected();
    SystemTime::StartSync();
    auto state = GetDeviceState();

    if (state == kDeviceStateStarting || state == kDeviceStateWifiConfiguring) {
        SetDeviceState(kDeviceStateActivating);
        StartActivationTask();
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    if (!ShouldSkipStatusBarUpdateForMusicPage(display)) {
        display->UpdateStatusBar(true);
    }

    // Fetch pet metrics (intimacy, etc.) in background after network is ready.
    if (pet_metrics_task_handle_ == nullptr) {
        auto* music = Board::GetInstance().GetMusic();
        if (music != nullptr && (music->MusicPlaying() || music->IsDownloading() || music->IsRequestingMusic())) {
            ESP_LOGI(TAG, "Skip PetMetrics while music is active");
            return;
        }
        CreatePsramStackTask([](void* arg) {
            Application* app = static_cast<Application*>(arg);
            app->PetMetricsTask();
            app->pet_metrics_task_handle_ = nullptr;
            vTaskDelete(NULL);
        }, "pet_metrics", 4096 * 2, this, 2, &pet_metrics_task_handle_);
    }
}

void Application::PetMetricsTask()
{
    if (Board::GetInstance().GetBoardType() == "ml307") {
        ESP_LOGI(TAG, "Skip PetMetrics on ML307 to keep AT UART free for realtime audio");
        return;
    }

    /* Keep this best-effort request away from active voice sessions. */
    {
        const auto state = GetDeviceState();
        if (state == kDeviceStateConnecting || state == kDeviceStateListening ||
            state == kDeviceStateSpeaking) {
            ESP_LOGI(TAG, "Skip PetMetrics while conversation active (state=%s)",
                     DeviceStateMachine::GetStateName(state));
            return;
        }
    }

    /* Idle HTTPS competes with MQTT for internal SRAM / sockets — skip when tight. */
    {
        const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        if (largest < 40960) {
            ESP_LOGI(TAG, "Skip PetMetrics: largest_internal=%u < 40KB", (unsigned)largest);
            return;
        }
    }

    // Build request URL: {base}/public/device/pet-metrics/{mac}
    Settings settings("ui", false);
    std::string base = settings.GetString("pet_metrics_url", "https://xiaozhi.cyberai.top/api");
    if (!base.empty() && base.back() == '/') {
        base.pop_back();
    }
    const std::string mac = SystemInfo::GetMacAddress();
    const std::string url = base + "/public/device/pet-metrics/" + mac;

    auto network = Board::GetInstance().GetNetwork();
    auto http = network->CreateHttp(0);
    http->SetHeader("User-Agent", SystemInfo::GetUserAgent());
    http->SetHeader("Accept-Language", Lang::CODE);
    http->SetHeader("Content-Type", "application/json");

    ESP_LOGI(TAG, "PetMetrics GET: %s", url.c_str());
    {
        const auto state = GetDeviceState();
        if (state == kDeviceStateConnecting || state == kDeviceStateListening ||
            state == kDeviceStateSpeaking) {
            ESP_LOGI(TAG, "Skip PetMetrics HTTP open while conversation active");
            return;
        }
    }
    if (!http->Open("GET", url)) {
        ESP_LOGW(TAG, "PetMetrics: failed to open http, err=0x%x", http->GetLastError());
        return;
    }
    /* Wake/listen can start after Open; abort before blocking ReadAll so ML307
     * UART is not held during UDP audio uplink. */
    {
        const auto state = GetDeviceState();
        if (state == kDeviceStateConnecting || state == kDeviceStateListening ||
            state == kDeviceStateSpeaking) {
            ESP_LOGI(TAG, "Abort PetMetrics after open: conversation became active");
            http->Close();
            return;
        }
    }
    const int status = http->GetStatusCode();
    std::string body = http->ReadAll();
    http->Close();

    if (status != 200) {
        ESP_LOGW(TAG, "PetMetrics: http status=%d body=%s", status, body.c_str());
        return;
    }

    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        ESP_LOGW(TAG, "PetMetrics: invalid JSON");
        return;
    }
    const cJSON* code = cJSON_GetObjectItem(root, "code");
    const cJSON* data = cJSON_GetObjectItem(root, "data");
    if (!cJSON_IsNumber(code) || code->valueint != 200 || !cJSON_IsObject(data)) {
        ESP_LOGW(TAG, "PetMetrics: unexpected payload: %s", body.c_str());
        cJSON_Delete(root);
        return;
    }

    int intimacy_show = -1;
    std::string intimacy_tier;
    std::string updated_at;
    bool have_emotion = false;
    int emotion_show = -1;
    std::string emotion_tier;
    bool have_vitality = false;
    int vitality_value = -1;
    bool have_device = false;
    std::string device_id;

    const cJSON* intimacy = cJSON_GetObjectItem(data, "intimacy");
    if (cJSON_IsObject(intimacy)) {
        const cJSON* show = cJSON_GetObjectItem(intimacy, "show");
        const cJSON* tier = cJSON_GetObjectItem(intimacy, "tier");
        if (cJSON_IsNumber(show)) {
            intimacy_show = show->valueint;
        }
        if (cJSON_IsString(tier)) {
            intimacy_tier = tier->valuestring;
        }
    }
    const cJSON* emotion = cJSON_GetObjectItem(data, "emotion");
    if (cJSON_IsObject(emotion)) {
        const cJSON* es = cJSON_GetObjectItem(emotion, "show");
        const cJSON* et = cJSON_GetObjectItem(emotion, "tier");
        if (cJSON_IsNumber(es)) {
            emotion_show = es->valueint;
            have_emotion = true;
        }
        if (cJSON_IsString(et)) {
            emotion_tier = et->valuestring;
        }
    }
    const cJSON* vitality = cJSON_GetObjectItem(data, "vitality");
    if (cJSON_IsObject(vitality)) {
        const cJSON* vv = cJSON_GetObjectItem(vitality, "value");
        if (cJSON_IsNumber(vv)) {
            vitality_value = vv->valueint;
            have_vitality = true;
        }
    }
    const cJSON* deviceId = cJSON_GetObjectItem(data, "deviceId");
    if (cJSON_IsString(deviceId) && deviceId->valuestring != nullptr && deviceId->valuestring[0] != '\0') {
        device_id = deviceId->valuestring;
        have_device = true;
    }

    const cJSON* updatedAt = cJSON_GetObjectItem(data, "updatedAt");
    if (cJSON_IsString(updatedAt) && updatedAt->valuestring != nullptr) {
        updated_at = updatedAt->valuestring;
    }
    cJSON_Delete(root);

    if (intimacy_show > 100) intimacy_show = 100;
    if (emotion_show > 100) emotion_show = 100;
    if (vitality_value > 100) vitality_value = 100;

    Schedule([intimacy_show, intimacy_tier, updated_at, have_emotion, emotion_show, emotion_tier, have_vitality,
              vitality_value, have_device, device_id]() {
        auto* display = vocat::GetVocatUiDisplay(Board::GetInstance().GetDisplay());
        if (display == nullptr) {
            return;
        }
        if (intimacy_show >= 0) {
            display->SetIntimacy(intimacy_show);
            display->SetIntimacyTier(intimacy_tier.c_str());
        }
        display->SetIntimacyUpdatedAt(updated_at.c_str());
        if (have_emotion) {
            display->SetPetEmotion(emotion_show, emotion_tier.c_str());
        }
        if (have_vitality) {
            display->SetPetVitality(vitality_value);
        }
        if (have_device) {
            display->SetPetDeviceId(device_id.c_str());
        }
    });
}

void Application::HandleNetworkDisconnectedEvent() {
    // Close current conversation when network disconnected
    auto state = GetDeviceState();
    if (state == kDeviceStateConnecting || state == kDeviceStateListening || state == kDeviceStateSpeaking) {
        ESP_LOGI(TAG, "Closing audio channel due to network disconnection");
        protocol_->CloseAudioChannel();
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    if (!ShouldSkipStatusBarUpdateForMusicPage(display)) {
        display->UpdateStatusBar(true);
    }
}

void Application::HandleActivationDoneEvent() {
    ESP_LOGI(TAG, "Activation done");

    SystemInfo::PrintHeapStats();
    SetDeviceState(kDeviceStateIdle);

    has_server_time_ = ota_->HasServerTime();

    auto display = Board::GetInstance().GetDisplay();
    display->SetChatMessage("system", "");
    display->SetStatus(Lang::Strings::STANDBY);

    Board::GetInstance().OnActivationComplete();

    // Release OTA object after activation is complete
    ota_.reset();
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);

    Schedule([this]() {
        audio_service_.PlaySound(Lang::Sounds::OGG_SUCCESS());
    });
}

void Application::EnsureSrModelsLoaded() {
    auto& assets = Assets::GetInstance();
    if (!assets.partition_valid() || assets.ModelsLoaded()) {
        return;
    }

    struct LoadContext {
        Assets* assets;
        SemaphoreHandle_t done;
        bool ok;
    } ctx{&assets, xSemaphoreCreateBinary(), false};
    if (ctx.done == nullptr) {
        ESP_LOGE(TAG, "SR model load: failed to create semaphore");
        return;
    }

    auto load_task = [](void* arg) {
        auto* c = static_cast<LoadContext*>(arg);
        c->ok = Assets::GetInstance().EnsureSpeechModelsLoaded();
        xSemaphoreGive(c->done);
        vTaskDelete(nullptr);
    };

    constexpr configSTACK_DEPTH_TYPE kSrLoadStack = 49152;
    BaseType_t ret = xTaskCreateWithCaps(load_task, "sr_load", kSrLoadStack, &ctx, 5, nullptr,
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ret != pdPASS) {
        /* Never fall back to a 32KB internal stack — that is the #1 SRAM fragmentation spike. */
        ESP_LOGE(TAG, "Failed to create sr_load task (SPIRAM stack required)");
        vSemaphoreDelete(ctx.done);
        return;
    }

    if (xSemaphoreTake(ctx.done, pdMS_TO_TICKS(60000)) != pdTRUE) {
        ESP_LOGE(TAG, "SR model load timed out");
    } else if (!ctx.ok) {
        ESP_LOGW(TAG, "SR model load finished without models");
    } else {
        ESP_LOGI(TAG, "SR models loaded before network start");
    }
    vSemaphoreDelete(ctx.done);
}

void Application::RunOnMainLoop(std::function<void()> fn) {
    if (main_loop_task_handle_ != nullptr &&
        xTaskGetCurrentTaskHandle() == main_loop_task_handle_) {
        fn();
        return;
    }
    Schedule(std::move(fn));
}

void Application::RunOnMainLoopBlocking(std::function<void()> fn) {
    if (main_loop_task_handle_ != nullptr &&
        xTaskGetCurrentTaskHandle() == main_loop_task_handle_) {
        fn();
        return;
    }

    struct Ctx {
        std::function<void()> fn;
        SemaphoreHandle_t done = nullptr;
    } ctx;
    ctx.fn = std::move(fn);
    ctx.done = xSemaphoreCreateBinary();
    if (ctx.done == nullptr) {
        ESP_LOGE(TAG, "RunOnMainLoopBlocking: semaphore alloc failed");
        return;
    }

    Schedule([&ctx]() {
        ctx.fn();
        xSemaphoreGive(ctx.done);
    });

    if (xSemaphoreTake(ctx.done, pdMS_TO_TICKS(120000)) != pdTRUE) {
        ESP_LOGE(TAG, "RunOnMainLoopBlocking: timed out waiting for main loop");
    }
    vSemaphoreDelete(ctx.done);
}

bool Application::UpgradeFirmwareOnMainLoop(const std::string& url, const std::string& version) {
    if (main_loop_task_handle_ != nullptr &&
        xTaskGetCurrentTaskHandle() == main_loop_task_handle_) {
        return UpgradeFirmware(url, version);
    }

    struct Ctx {
        bool result = false;
        SemaphoreHandle_t done = nullptr;
    } ctx;
    ctx.done = xSemaphoreCreateBinary();
    if (ctx.done == nullptr) {
        ESP_LOGE(TAG, "UpgradeFirmwareOnMainLoop: semaphore alloc failed");
        return false;
    }

    ESP_LOGI(TAG, "Scheduling firmware upgrade on main loop internal stack");
    Schedule([this, &ctx, url, version]() {
        ctx.result = UpgradeFirmware(url, version);
        xSemaphoreGive(ctx.done);
    });

    xSemaphoreTake(ctx.done, portMAX_DELAY);
    vSemaphoreDelete(ctx.done);
    return ctx.result;
}

void Application::EnsureActivationWorker() {
    if (activation_worker_handle_ != nullptr) {
        return;
    }

    auto worker_entry = [](void* arg) {
        auto* app = static_cast<Application*>(arg);
        for (;;) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            if (!app->activation_in_progress_) {
                continue;
            }
            ESP_LOGI(TAG, "Activation worker started, stack hwm=%u",
                     static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
            app->ActivationTask();
            ESP_LOGI(TAG, "Activation worker finished, stack hwm=%u",
                     static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
            xEventGroupSetBits(app->event_group_, MAIN_EVENT_ACTIVATION_DONE);
            app->activation_in_progress_ = false;
        }
    };

    // Keep internal SRAM for LVGL DMA buffers; activation uses PSRAM stack with cached OTA URL.
    constexpr configSTACK_DEPTH_TYPE kPsramStack = 262144;
    BaseType_t ret = xTaskCreateWithCaps(
        worker_entry, "activation", kPsramStack, this, 2, &activation_worker_handle_,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ret == pdPASS) {
        ESP_LOGI(TAG, "Activation worker ready (PSRAM stack=%u, int free=%u)",
                 static_cast<unsigned>(kPsramStack),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
        return;
    }

    ESP_LOGE(TAG,
             "Failed to create activation worker (psram free=%u largest=%u, int free=%u)",
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
}

void Application::StartActivationTask() {
    if (activation_in_progress_) {
        ESP_LOGW(TAG, "Activation already in progress");
        return;
    }
    if (activation_worker_handle_ == nullptr) {
        EnsureActivationWorker();
    }
    if (activation_worker_handle_ == nullptr) {
        ESP_LOGE(TAG, "Activation worker unavailable");
        return;
    }

    activation_in_progress_ = true;
    xTaskNotifyGive(activation_worker_handle_);
    ESP_LOGI(TAG, "Activation scheduled on pre-created worker");
}

void Application::ActivationTask() {
    auto log_stack = [](const char* step) {
        ESP_LOGI(TAG, "Activation [%s] stack hwm=%u", step,
                 static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
    };

    // Create OTA object for activation process
    ota_ = std::make_unique<Ota>();

    if (Board::GetInstance().GetBoardType() == "ml307") {
        ESP_LOGI(TAG, "ML307 network warm-up before activation requests");
        vTaskDelay(pdMS_TO_TICKS(5000));
    }

    log_stack("start");
    if (GetDeviceState() == kDeviceStateActivating) {
        vTaskDelay(pdMS_TO_TICKS(1200));
    }
    CheckAssetsVersion();
    log_stack("after assets");

    CheckNewVersion();
    log_stack("after version check");

    if (ota_->NeedsUpgradeServerCheck()) {
        ota_->RunDeferredUpgradeServerCheck();
        log_stack("after upgrade server");
        if (ota_->HasNewVersion()) {
            if (UpgradeFirmwareOnMainLoop(ota_->GetFirmwareUrl(), ota_->GetFirmwareVersion())) {
                return; // This line will never be reached after reboot
            }
            ESP_LOGW(TAG, "Deferred upgrade server found new version, but upgrade failed; continue startup");
        }
    }

    RunOnMainLoopBlocking([this]() { InitializeProtocol(); });
    log_stack("after protocol");
}

void Application::CheckAssetsVersion() {
    // Only allow CheckAssetsVersion to be called once
    if (assets_version_checked_) {
        return;
    }
    assets_version_checked_ = true;

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto& assets = Assets::GetInstance();

    if (!assets.partition_valid()) {
        ESP_LOGW(TAG, "Assets partition is disabled for board %s", BOARD_NAME);
        return;
    }
    
    // Check if there is a new assets need to be downloaded
    Settings settings("assets", false);
    std::string download_url = settings.GetString("download_url");

    if (!download_url.empty()) {
        // NVS erase/commit writes flash; activation runs on a PSRAM stack, so
        // perform the write on the main task's internal stack.
        RunOnMainLoopBlocking([]() {
            Settings settings("assets", true);
            settings.EraseKey("download_url");
        });

        char message[256];
        snprintf(message, sizeof(message), Lang::Strings::FOUND_NEW_ASSETS, download_url.c_str());
        Alert(Lang::Strings::LOADING_ASSETS, message, "cloud_arrow_down", Lang::Sounds::OGG_UPGRADE());
        
        // Wait for the audio service to be idle for 3 seconds
        vTaskDelay(pdMS_TO_TICKS(3000));
        SetDeviceState(kDeviceStateUpgrading);
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        RunOnMainLoop([display]() {
            display->SetChatMessage("system", Lang::Strings::PLEASE_WAIT);
        });

        bool success = false;
        RunOnMainLoopBlocking([&assets, &download_url, &success, display]() {
            success = assets.Download(download_url, [display](int progress, size_t speed) -> void {
                char buffer[32];
                snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
                display->SetChatMessage("system", buffer);
            });
        });

        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        vTaskDelay(pdMS_TO_TICKS(1000));

        if (!success) {
            Alert(Lang::Strings::ERROR, Lang::Strings::DOWNLOAD_ASSETS_FAILED, "circle_xmark", Lang::Sounds::OGG_EXCLAMATION());
            vTaskDelay(pdMS_TO_TICKS(2000));
            SetDeviceState(kDeviceStateActivating);
            return;
        }
    }

    // Apply assets (skip heavy SR reload if already loaded before WiFi init)
#if CONFIG_USE_BROOKESIA_UI
    if (assets.ModelsLoaded()) {
        ESP_LOGI(TAG, "SR models already loaded, skip assets.Apply()");
        Schedule([this]() { ApplyVocatAudioExperienceFromSettings(); });
    } else {
        assets.Apply();
    }
#else
    assets.Apply();
#endif
    RunOnMainLoop([display]() {
        display->SetChatMessage("system", "");
        display->SetEmotion("microchip_ai");
    });
}

void Application::CheckNewVersion() {
    const int MAX_RETRY = 5;
    int retry_count = 0;
    int retry_delay = 5; // Initial retry delay in seconds

    auto& board = Board::GetInstance();
    while (true) {
        auto display = board.GetDisplay();
        RunOnMainLoop([display]() {
            display->SetStatus(Lang::Strings::CHECKING_NEW_VERSION);
        });

        esp_err_t err = ota_->CheckVersion();
        if (err != ESP_OK) {
            retry_count++;
            if (retry_count >= MAX_RETRY) {
                ESP_LOGE(TAG, "Too many retries, exit version check");
                return;
            }

            char error_message[64];
            snprintf(error_message, sizeof(error_message), "code=%d", err);
            char buffer[256];
            snprintf(buffer, sizeof(buffer), Lang::Strings::CHECK_NEW_VERSION_FAILED, retry_delay, error_message);
            Alert(Lang::Strings::ERROR, buffer, "cloud_slash", Lang::Sounds::OGG_EXCLAMATION());

            ESP_LOGW(TAG, "Check new version failed, retry in %d seconds (%d/%d)", retry_delay, retry_count, MAX_RETRY);
            for (int i = 0; i < retry_delay; i++) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                if (GetDeviceState() == kDeviceStateIdle) {
                    break;
                }
            }
            retry_delay *= 2; // Double the retry delay
            continue;
        }
        retry_count = 0;
        retry_delay = 10; // Reset retry delay

        if (ota_->HasNewVersion()) {
            if (UpgradeFirmwareOnMainLoop(ota_->GetFirmwareUrl(), ota_->GetFirmwareVersion())) {
                return; // This line will never be reached after reboot
            }
            // If upgrade failed, continue to normal operation
        }

        // No new version, mark the current version as valid (flash/OTA ops must run on main stack).
        RunOnMainLoopBlocking([this]() { ota_->MarkCurrentVersionValid(); });
        if (!ota_->HasActivationCode() && !ota_->HasActivationChallenge()) {
            // Exit the loop if done checking new version
            break;
        }

        #ifndef CONFIG_USE_BLUFI_NET_CONFIGURING
        RunOnMainLoop([display]() {
            display->SetStatus(Lang::Strings::ACTIVATION);
        });
        #endif
        // Activation code is shown to the user and waiting for the user to input
        if (ota_->HasActivationCode()) {
            #ifdef CONFIG_USE_BLUFI_NET_CONFIGURING
            uint8_t mac[6];
            esp_read_mac(mac, ESP_MAC_WIFI_STA);
            char qr_url[256];

            std::string board_type = board.GetBoardType();
            if (board_type == "ml307") {
                snprintf(qr_url, sizeof(qr_url),
                        "https://xiaozhi.cyberai.top/deviceBind/?m=%02X%02X%02X%02X%02X%02X&p=%s&n=%s",
                        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], BOARD_NAME, board_type.c_str());
            } else {
                snprintf(qr_url, sizeof(qr_url),
                         "https://xiaozhi.cyberai.top/deviceBind/?m=%02X%02X%02X%02X%02X%02X&p=%s&n=%s&c=y",
                         mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], BOARD_NAME, board_type.c_str());
            }

            ESP_LOGI(TAG, "QR Code URL: %s", qr_url);
            RunOnMainLoop([display, url = std::string(qr_url)]() {
                display->ShowQRCode(url.c_str(), nullptr);
            });
            #endif
            ShowActivationCode(ota_->GetActivationCode(), ota_->GetActivationMessage());
        }

        // This will block the loop until the activation is done or timeout
        for (int i = 0; i < 10; ++i) {
            ESP_LOGI(TAG, "Activating... %d/%d", i + 1, 10);
            esp_err_t err = ota_->Activate();
            if (err == ESP_OK) {
                RunOnMainLoop([display]() {
                    display->HideQRCode();
                });
                break;
            } else if (err == ESP_ERR_TIMEOUT) {
                vTaskDelay(pdMS_TO_TICKS(3000));
            } else {
                vTaskDelay(pdMS_TO_TICKS(10000));
            }
            if (GetDeviceState() == kDeviceStateIdle) {
                break;
            }
        }
    }
}

void Application::InitializeProtocol() {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto codec = board.GetAudioCodec();

    RunOnMainLoop([display]() {
        display->SetStatus(Lang::Strings::LOADING_PROTOCOL);
    });

    if (ota_->HasMqttConfig()) {
        protocol_ = std::make_unique<MqttProtocol>();
    } else if (ota_->HasWebsocketConfig()) {
        protocol_ = std::make_unique<WebsocketProtocol>();
    } else {
        ESP_LOGW(TAG, "No protocol specified in the OTA config, using MQTT");
        protocol_ = std::make_unique<MqttProtocol>();
    }

    protocol_->OnConnected([this]() {
        DismissAlert();
        SendChatRouteUpdate();
        /* If listen/start was lost to a transient MQTT write failure, re-arm. */
        if (GetDeviceState() == kDeviceStateListening && protocol_) {
            const bool route_ext = chat_route_mode_ != "xiaozhi";
            protocol_->SendStartListening(GetListeningModeForCurrentRoute(),
                                         IsDictationListenOnlySession(),
                                         route_ext ? AsrStrategyForCurrentRoute().c_str() : nullptr);
        }
    });

    protocol_->OnNetworkError([this](const std::string& message) {
        last_error_message_ = message;
        xEventGroupSetBits(event_group_, MAIN_EVENT_ERROR);
    });
    
    protocol_->OnIncomingAudio([this](std::unique_ptr<AudioStreamPacket> packet) {
        const auto state = GetDeviceState();
        /* Server often sends UDP immediately after tts/start, before the main loop
         * has switched listening→speaking. Dropping those packets silences the
         * first reply after wake (especially the detect→greeting turn). */
        const bool accept_early =
            tts_expecting_audio_ &&
            (state == kDeviceStateListening || state == kDeviceStateConnecting);
        const char* drop_reason = nullptr;
        if (IsDictationListenOnlySession()) {
            drop_reason = "dictation";
        } else if (aborted_) {
            drop_reason = "aborted";
        } else if (state != kDeviceStateSpeaking && !accept_early) {
            drop_reason = "not_expecting_tts";
        }
        if (drop_reason != nullptr) {
            const uint32_t drops = incoming_audio_drop_count_.fetch_add(1) + 1;
            if (drops <= 3 || (drops % 50) == 0) {
                ESP_LOGW(TAG, "ServerAudio dropped: reason=%s state=%s expecting=%d seq=%lu bytes=%u count=%lu",
                         drop_reason, DeviceStateMachine::GetStateName(state),
                         tts_expecting_audio_ ? 1 : 0,
                         static_cast<unsigned long>(packet->sequence),
                         static_cast<unsigned>(packet->payload.size()),
                         static_cast<unsigned long>(drops));
            }
            return;
        }
        if (state == kDeviceStateSpeaking || accept_early) {
            const int64_t now_us = esp_timer_get_time();
            tts_audio_packets_++;
            last_tts_audio_packet_time_us_ = now_us;
            preserve_tts_audio_queue_ = true;
            if (tts_audio_packets_ <= 5 || (tts_audio_packets_ % 25) == 0) {
                ESP_LOGI(TAG, "ServerAudio: turn=%lu pkt=%lu bytes=%u state=%s early=%d",
                         static_cast<unsigned long>(tts_turn_id_.load()),
                         static_cast<unsigned long>(tts_audio_packets_),
                         static_cast<unsigned>(packet->payload.size()),
                         DeviceStateMachine::GetStateName(state),
                         accept_early ? 1 : 0);
            }
            if (!audio_service_.PushPacketToDecodeQueue(std::move(packet))) {
                ESP_LOGW(TAG, "ServerAudio decode enqueue failed turn=%lu",
                         static_cast<unsigned long>(tts_turn_id_.load()));
            }
        }
    });
    
    protocol_->OnAudioChannelOpened([this, codec, &board]() {
        incoming_audio_drop_count_ = 0;
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        if (protocol_->server_sample_rate() != codec->output_sample_rate()) {
            ESP_LOGW(TAG, "Server sample rate %d does not match device output sample rate %d, resampling may cause distortion",
                protocol_->server_sample_rate(), codec->output_sample_rate());
        }
    });
    
    protocol_->OnAudioChannelClosed([this, &board]() {
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        Schedule([this]() {
            auto display = Board::GetInstance().GetDisplay();
            // 听写「开始传输」期间：服务端不应因一句 ASR 就关 UDP；若仍断开则自动重连拾音
            if (dictation_hold_active_ && IsTelnetDictationPageOnScreen(display)) {
                ESP_LOGI(TAG, "Dictation hold: audio channel closed, reopening for continuous inject");
                if (protocol_ && !protocol_->IsAudioChannelOpened()) {
                    SetDeviceState(kDeviceStateConnecting);
                    Schedule([this]() {
                        if (!dictation_hold_active_ || GetDeviceState() != kDeviceStateConnecting) {
                            return;
                        }
                        if (!protocol_) {
                            dictation_hold_active_ = false;
                            SetDeviceState(kDeviceStateIdle);
                            return;
                        }
                        if (!protocol_->OpenAudioChannel()) {
                            dictation_hold_active_ = false;
                            SetDeviceState(kDeviceStateIdle);
                            audio_service_.EnableWakeWordDetection(true);
                            return;
                        }
                        if (!dictation_hold_active_) {
                            protocol_->CloseAudioChannel(false);
                            SetDeviceState(kDeviceStateIdle);
                            return;
                        }
                        SetListeningMode(kListeningModeManualStop);
                    });
                } else {
                    SetListeningMode(kListeningModeManualStop);
                }
                return;
            }
            display->SetChatMessage("system", "");
            SetDeviceState(kDeviceStateIdle);
        });
    });
    
    protocol_->OnIncomingJson([this, display](const cJSON* root) {
        // Parse JSON data
        auto type = cJSON_GetObjectItem(root, "type");
        if (!cJSON_IsString(type)) {
            ESP_LOGW(TAG, "ServerJson missing string type");
            return;
        }
        const char* ts = type->valuestring;

        if (strcmp(ts, "notify.task_event") == 0) {
            HandleNotifyTaskEvent(root);
            return;
        }
        if (strcmp(ts, "bridge.accepted") == 0) {
            auto rid = cJSON_GetObjectItem(root, "request_id");
            auto tid = cJSON_GetObjectItem(root, "task_id");
            if (cJSON_IsString(rid) && cJSON_IsString(tid)) {
                ESP_LOGI(TAG, "bridge.accepted request_id=%s task_id=%s", rid->valuestring, tid->valuestring);
            }
            return;
        }
        if (strcmp(ts, "bridge.error") == 0) {
            auto msg = cJSON_GetObjectItem(root, "message");
            ESP_LOGW(TAG, "bridge.error: %s", cJSON_IsString(msg) ? msg->valuestring : "(no message)");
            return;
        }

        if (strcmp(ts, "tts") == 0) {
            auto state = cJSON_GetObjectItem(root, "state");
            if (strcmp(state->valuestring, "start") == 0) {
                /* Leftover silence-nudge TTS after idle/goodbye must not reopen speaking. */
                if (GetDeviceState() == kDeviceStateIdle || end_chat_session_pending_) {
                    ESP_LOGW(TAG, "Ignore TTS start in idle/ending session");
                    return;
                }
                ESP_LOGI(TAG, "TTS state: start");
                const uint32_t turn_id = tts_turn_id_.fetch_add(1) + 1;
                tts_turn_started_time_us_ = esp_timer_get_time();
                tts_long_response_mode_ = pending_long_tts_request_;
                tts_sentence_text_seen_ = false;
                last_tts_sentence_turn_id_ = 0;
                last_tts_sentence_text_.clear();
                audio_service_.BeginTtsStream();
                if (IsDictationListenOnlySession()) {
                    // Keep device in listen-only path: no speaking state, no TTS decode (see OnIncomingAudio).
                    tts_expecting_audio_ = false;
                    Schedule([this]() {
                        aborted_ = false;
                        if (GetDeviceState() == kDeviceStateSpeaking) {
                            SetDeviceState(kDeviceStateListening);
                        }
                    });
                } else {
                    /* New turn: always zero the packet counter. Leaving
                     * preserve_tts_audio_queue_ true from the previous turn made
                     * later replies skip the reset, so drain thought audio existed
                     * while the queue was empty → instant listen and silence
                     * (only the first "嗨" had real UDP). */
                    tts_audio_packets_ = 0;
                    last_tts_audio_packet_time_us_ = 0;
                    preserve_tts_audio_queue_ = false;
                    /* Arm before Schedule so UDP that races ahead of speaking is kept. */
                    tts_expecting_audio_ = true;
                    Schedule([this, turn_id]() {
                        if (turn_id != tts_turn_id_.load()) {
                            ESP_LOGI(TAG, "Skip stale TTS start turn=%lu current=%lu",
                                     static_cast<unsigned long>(turn_id),
                                     static_cast<unsigned long>(tts_turn_id_.load()));
                            return;
                        }
                        NoteListeningDialogActivity();
                        aborted_ = false;
                        SetDeviceState(kDeviceStateSpeaking);
                    });
                }
            } else if (strcmp(state->valuestring, "stop") == 0) {
                ESP_LOGI(TAG, "TTS state: stop");
                /* Keep expecting through drain so late UDP still plays while speaking. */
                pending_long_tts_request_ = false;
                const uint32_t turn_id = tts_turn_id_.load();
                Schedule([this, turn_id]() {
                    if (bridge_awaiting_played_) {
                        EmitNotifyPlayed(bridge_pending_notify_id_, bridge_pending_task_id_,
                                         SystemInfo::GetMacAddress(), 0);
                        ClearBridgePlayedPending();
                    }
                    if (IsDictationListenOnlySession()) {
                        tts_expecting_audio_ = false;
                        if (GetDeviceState() == kDeviceStateSpeaking) {
                            SetDeviceState(kDeviceStateListening);
                        }
                        return;
                    }
                    if (GetDeviceState() != kDeviceStateSpeaking) {
                        tts_expecting_audio_ = false;
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
                        if (listening_mode_ == kListeningModeRealtime && tts_audio_packets_ == 0) {
                            ESP_LOGW(TAG, "Empty realtime TTS turn ignored while still listening");
                        }
#endif
                        return;
                    }
                    const bool channel_open =
                        protocol_ != nullptr && protocol_->IsAudioChannelOpened();
                    const bool end_session =
                        end_chat_session_pending_ || !channel_open ||
                        listening_mode_ == kListeningModeManualStop;
                    StartTtsPlaybackDrainTo(
                        end_session ? kDeviceStateIdle : kDeviceStateListening, turn_id);
                });
            } else if (strcmp(state->valuestring, "sentence_start") == 0) {
                if (IsDictationListenOnlySession()) {
                    // No assistant subtitle in dictation-only UI.
                } else {
                    auto text = cJSON_GetObjectItem(root, "text");
                    if (cJSON_IsString(text)) {
                        const uint32_t turn_id = tts_turn_id_.load();
                        const char* sentence = text->valuestring;
                        if (turn_id != 0 &&
                            turn_id == last_tts_sentence_turn_id_ &&
                            last_tts_sentence_text_ == sentence) {
                            /* Server/link may repeat the same sentence_start; ignore spam. */
                            return;
                        }
                        last_tts_sentence_turn_id_ = turn_id;
                        last_tts_sentence_text_ = sentence;
                        ESP_LOGI(TAG, "<< %s", sentence);
                        tts_sentence_text_seen_ = true;
                        if (IsLongTtsAssistantText(sentence)) {
                            tts_long_response_mode_ = true;
                        }
                        Schedule([this, display, message = std::string(sentence)]() {
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
                            if (listening_mode_ == kListeningModeRealtime &&
                                !aborted_ &&
                                GetDeviceState() != kDeviceStateSpeaking) {
                                SetDeviceState(kDeviceStateSpeaking);
                            }
#endif
                            display->SetChatMessage("assistant", message.c_str());
                        });
                    }
                }
            }
        } else if (strcmp(type->valuestring, "stt") == 0) {
            auto text = cJSON_GetObjectItem(root, "text");
            if (cJSON_IsString(text)) {
                ESP_LOGI(TAG, ">> %s", text->valuestring);
                const std::string stt_message(text->valuestring);
                const bool is_silence_timeout = IsServerSilenceTimeoutStt(stt_message);
                if (is_silence_timeout) {
                    ESP_LOGW(TAG, "Server reported listening silence timeout");
                    if (GetDeviceState() == kDeviceStateIdle || end_chat_session_pending_) {
                        ESP_LOGW(TAG, "Ignore silence-timeout STT in idle/ending session");
                        return;
                    }
                    NoteListeningDialogActivity();
                    return;
                }
                pending_long_tts_request_ = IsLongTtsRequestText(stt_message);
                bool is_final = false;
                const cJSON* fin = cJSON_GetObjectItem(root, "final");
                if (cJSON_IsBool(fin)) {
                    is_final = cJSON_IsTrue(fin);
                }
                const bool is_tool_status = IsToolStatusStt(stt_message);
                Schedule([this, display, message = stt_message, is_tool_status]() {
                    NoteListeningDialogActivity();
                    if (!IsDictationListenOnlySession()) {
                        if (is_tool_status) {
                            display->ShowNotification(ToolStatusToastText(message), 1500);
                        } else {
#if CONFIG_BOARD_TYPE_CYBER_VOCAT
                            HandleCyberVocatLocalPowerOffCommand(message);
#endif
                            display->SetChatMessage("user", message.c_str());
                        }
                    }
                });
                DictationForwardEnqueueStt(stt_message, is_final);
            }
        } else if (strcmp(type->valuestring, "listen") == 0) {
            auto state = cJSON_GetObjectItem(root, "state");
            auto mode = cJSON_GetObjectItem(root, "mode");
            const char* state_str = cJSON_IsString(state) ? state->valuestring : "";
            const char* mode_str = cJSON_IsString(mode) ? mode->valuestring : "";
            ESP_LOGI(TAG, "Server listen state: %s mode=%s", state_str, mode_str);
            if (strcmp(state_str, "start") == 0) {
                NoteListeningDialogActivity();
            } else if (strcmp(state_str, "stop") == 0) {
                Schedule([this]() {
                    if (GetDeviceState() == kDeviceStateListening) {
                        audio_service_.EnableVoiceProcessing(false);
                    }
                });
            }
        } else if (strcmp(type->valuestring, "llm") == 0) {
            if (!IsDictationListenOnlySession()) {
                auto emotion = cJSON_GetObjectItem(root, "emotion");
                if (cJSON_IsString(emotion)) {
                    Schedule([display, emotion_str = std::string(emotion->valuestring)]() {
                        display->SetEmotion(emotion_str.c_str());
                    });
                }
            }
        } else if (strcmp(type->valuestring, "mcp") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            if (cJSON_IsObject(payload)) {
                McpServer::GetInstance().ParseMessage(payload);
            }
        } else if (strcmp(type->valuestring, "system") == 0) {
            auto command = cJSON_GetObjectItem(root, "command");
            if (cJSON_IsString(command)) {
                ESP_LOGI(TAG, "System command: %s", command->valuestring);
                if (strcmp(command->valuestring, "reboot") == 0) {
                    // Do a reboot if user requests a OTA update
                    Schedule([this]() {
                        Reboot();
                    });
                } else {
                    ESP_LOGW(TAG, "Unknown system command: %s", command->valuestring);
                }
            }
        } else if (strcmp(type->valuestring, "unbind") == 0) {
            Schedule([this]() {
                EnterRebindFlow("unbind");
            });
        } else if (strcmp(type->valuestring, "goodbye") == 0) {
            auto reason = cJSON_GetObjectItem(root, "reason");
            if (cJSON_IsString(reason) &&
                (strcmp(reason->valuestring, "unbind") == 0 ||
                 strcmp(reason->valuestring, "unbinddevice") == 0 ||
                 strcmp(reason->valuestring, "bind_required") == 0 ||
                 strcmp(reason->valuestring, "activation_required") == 0)) {
                Schedule([this, reason_str = std::string(reason->valuestring)]() {
                    EnterRebindFlow(reason_str);
                });
            } else {
                /* Normal chat goodbye: end like manual idle so silence nudges stop. */
                if (!cJSON_IsString(reason)) {
                    ESP_LOGI(TAG, "Received goodbye without reason, end chat session");
                } else {
                    ESP_LOGI(TAG, "Received goodbye reason=%s, end chat session", reason->valuestring);
                }
                end_chat_session_pending_ = true;
                Schedule([this]() {
                    EndChatAudioSession(false);
                });
            }
        } else if (strcmp(type->valuestring, "alert") == 0) {
            auto status = cJSON_GetObjectItem(root, "status");
            auto message = cJSON_GetObjectItem(root, "message");
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(status) && cJSON_IsString(message) && cJSON_IsString(emotion)) {
                Alert(status->valuestring, message->valuestring, emotion->valuestring, Lang::Sounds::OGG_VIBRATION());
            } else {
                ESP_LOGW(TAG, "Alert command requires status, message and emotion");
            }
        } else if (cJSON_IsString(type) && strcmp(type->valuestring, "openclaw.status") == 0) {
            auto reason = cJSON_GetObjectItem(root, "reason");
            auto connector_online = cJSON_GetObjectItem(root, "connector_online");
            auto pair_code = cJSON_GetObjectItem(root, "pair_code");
            const char* reason_str = cJSON_IsString(reason) ? reason->valuestring : "";
            const bool online = cJSON_IsBool(connector_online) && cJSON_IsTrue(connector_online);
            const char* pair_str = (cJSON_IsString(pair_code) && !online) ? pair_code->valuestring : "";
            ESP_LOGI(TAG, "openclaw.status reason=%s connector_online=%d pair=%s",
                     reason_str ? reason_str : "", online, pair_str ? pair_str : "");
            Schedule([this, display, rs = std::string(reason_str ? reason_str : ""), online,
                      ps = std::string(pair_str ? pair_str : "")]() {
                auto* ui = vocat::GetVocatUiDisplay(display);
                if (ui == nullptr) {
                    return;
                }
                ui->SetOpenClawBridgeStatus(online, ps.empty() ? nullptr : ps.c_str());
                const bool on_openclaw = ui->IsOpenClawPageVisible();
                const bool on_telnet = ui->IsTelnetDictationPageVisible();
                if (!on_openclaw && !on_telnet) {
                    return;
                }
                if (!on_openclaw) {
                    return;
                }
                static bool last_online = false;
                static std::string last_reason;
                const bool state_changed = (online != last_online) || (rs != last_reason);
                last_online = online;
                last_reason = rs;
                if (state_changed) {
                    const char* toast = OpenClawStatusToast(rs.c_str());
                    const uint32_t ms = (rs == "ready") ? 2200 : 4200;
                    ui->ShowNotification(toast, ms);
                }
            });
#if CONFIG_RECEIVE_CUSTOM_MESSAGE
        } else if (strcmp(type->valuestring, "custom") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            ESP_LOGI(TAG, "Received custom message: %s", cJSON_PrintUnformatted(root));
            if (cJSON_IsObject(payload)) {
                Schedule([this, display, payload_str = std::string(cJSON_PrintUnformatted(payload))]() {
                    display->SetChatMessage("system", payload_str.c_str());
                });
            } else {
                ESP_LOGW(TAG, "Invalid custom message format: missing payload");
            }
#endif
        } else {
            ESP_LOGW(TAG, "Unknown message type: %s", type->valuestring);
        }
    });
    
    protocol_->Start();
}

void Application::EnterRebindFlow(const std::string& reason) {
    if (rebind_flow_running_) {
        ESP_LOGW(TAG, "Rebind flow already running, ignore reason=%s", reason.c_str());
        return;
    }
    rebind_flow_running_ = true;
    ESP_LOGW(TAG, "Entering bind UI, reason=%s", reason.c_str());

    // Stop the old conversation before entering activation. listening ->
    // activating is intentionally not a valid state transition, and pending
    // wake/start events could reopen the old session while the QR is shown.
    start_listening_pending_ = false;
    xEventGroupClearBits(event_group_,
                         MAIN_EVENT_START_LISTENING |
                         MAIN_EVENT_STOP_LISTENING |
                         MAIN_EVENT_TOGGLE_CHAT |
                         MAIN_EVENT_WAKE_WORD_DETECTED);
    const DeviceState old_state = GetDeviceState();
    if (old_state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
    }
    audio_service_.EnableVoiceProcessing(false);
    audio_service_.EnableWakeWordDetection(false);
    audio_service_.ResetDecoder();
    audio_service_.ClearUplinkQueues();

    {
        Settings ws_settings("websocket", true);
        ws_settings.EraseKey("token");
    }
    {
        Settings mqtt_settings("mqtt", true);
        mqtt_settings.EraseKey("username");
        mqtt_settings.EraseKey("password");
    }

    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        if (old_state == kDeviceStateListening) {
            protocol_->SendStopListening();
        }
        protocol_->CloseAudioChannel(false);
    }
    protocol_.reset();

    auto display = Board::GetInstance().GetDisplay();
    display->SetChatMessage("system", Lang::Strings::DEVICE_UNBOUND_REBIND);
    if (GetDeviceState() == kDeviceStateListening ||
        GetDeviceState() == kDeviceStateSpeaking ||
        GetDeviceState() == kDeviceStateConnecting) {
        SetDeviceState(kDeviceStateIdle);
    }
    if (GetDeviceState() == kDeviceStateStarting ||
        GetDeviceState() == kDeviceStateWifiConfiguring ||
        GetDeviceState() == kDeviceStateIdle ||
        GetDeviceState() == kDeviceStateUpgrading) {
        SetDeviceState(kDeviceStateActivating);
    }

    CreatePsramStackTask([](void* arg) {
        auto* app = static_cast<Application*>(arg);
        app->ota_ = std::make_unique<Ota>();
        app->CheckNewVersion();

        app->Schedule([app]() {
            app->InitializeProtocol();
            if (!app->protocol_) {
                ESP_LOGE(TAG, "Protocol missing after rebind CheckNewVersion");
                app->rebind_flow_running_ = false;
                app->SetDeviceState(kDeviceStateIdle);
                return;
            }
            const bool protocol_started = app->protocol_->Start();
            if (!protocol_started) {
                ESP_LOGE(TAG, "Failed to restart protocol after rebind");
                xEventGroupSetBits(app->event_group_, MAIN_EVENT_ERROR);
            } else {
                app->audio_service_.PlaySound(Lang::Sounds::OGG_SUCCESS());
            }
            app->start_listening_pending_ = false;
            xEventGroupClearBits(app->event_group_,
                                 MAIN_EVENT_START_LISTENING |
                                 MAIN_EVENT_TOGGLE_CHAT |
                                 MAIN_EVENT_WAKE_WORD_DETECTED);
            app->SetDeviceState(kDeviceStateIdle);
            app->rebind_flow_running_ = false;
        });
        vTaskDelete(nullptr);
    }, "rebind_flow", 4096 * 2, this, 3, nullptr);
}

void Application::ShowActivationCode(const std::string& code, const std::string& message) {
    struct digit_sound {
        char digit;
        const std::string_view& sound;
    };
    static const std::array<digit_sound, 10> digit_sounds{{
        digit_sound{'0', Lang::Sounds::OGG_0()},
        digit_sound{'1', Lang::Sounds::OGG_1()},
        digit_sound{'2', Lang::Sounds::OGG_2()},
        digit_sound{'3', Lang::Sounds::OGG_3()},
        digit_sound{'4', Lang::Sounds::OGG_4()},
        digit_sound{'5', Lang::Sounds::OGG_5()},
        digit_sound{'6', Lang::Sounds::OGG_6()},
        digit_sound{'7', Lang::Sounds::OGG_7()},
        digit_sound{'8', Lang::Sounds::OGG_8()},
        digit_sound{'9', Lang::Sounds::OGG_9()}
    }};

    std::string activation_message = Lang::Strings::ACTIVATION;
    if (!message.empty()) {
        activation_message += "\n";
        activation_message += message;
    }

    auto display = Board::GetInstance().GetDisplay();

    #ifdef CONFIG_USE_BLUFI_NET_CONFIGURING
    // Keep the binding QR on screen; Alert text is suppressed while QR is visible.
    Alert(Lang::Strings::ACTIVATION, activation_message.c_str(), "link", Lang::Sounds::OGG_NET_OK_BIND_CYBERPET());
    #else
    // Some servers return instructions without embedding the activation code.
    // Always include the digits on screen, while avoiding a duplicate code.
    if (!code.empty() && message.find(code) == std::string::npos) {
        activation_message += "\n";
        activation_message += code;
    }
    if (display != nullptr) {
        RunOnMainLoop([display]() {
            display->HideQRCode();
        });
    }
    Alert(Lang::Strings::ACTIVATION, activation_message.c_str(), "link", Lang::Sounds::OGG_ACTIVATION());
    for (const auto& digit : code) {
        auto it = std::find_if(digit_sounds.begin(), digit_sounds.end(),
            [digit](const digit_sound& ds) { return ds.digit == digit; });
        if (it != digit_sounds.end()) {
            audio_service_.PlaySound(it->sound);
        }
    }
    #endif
}

void Application::Alert(const char* status, const char* message, const char* emotion, const std::string_view& sound) {
    ESP_LOGW(TAG, "Alert [%s] %s: %s", emotion, status, message);
    RunOnMainLoop([status = std::string(status ? status : ""),
                   message = std::string(message ? message : ""),
                   emotion = std::string(emotion ? emotion : "")]() {
        auto display = Board::GetInstance().GetDisplay();
        display->SetStatus(status.c_str());
        display->SetEmotion(emotion.c_str());
        display->SetChatMessage("system", message.c_str());
    });
    if (!sound.empty()) {
        audio_service_.PlaySound(sound);
    }
}

void Application::DismissAlert() {
    if (GetDeviceState() == kDeviceStateIdle) {
        auto display = Board::GetInstance().GetDisplay();
        display->SetStatus(Lang::Strings::STANDBY);
        display->SetEmotion("neutral");
        display->SetChatMessage("system", "");
    }
}

void Application::SendProtocolJson(const std::string& json) {
    if (protocol_ == nullptr) {
        return;
    }
    if (xTaskGetCurrentTaskHandle() == main_loop_task_handle_) {
        protocol_->SendJsonPayload(json);
    } else {
        Schedule([this, json]() { protocol_->SendJsonPayload(json); });
    }
}

void Application::PrepareForLocalMusicPlayback(const char* reason)
{
    const std::string reason_str = reason != nullptr ? reason : "local music";
    RunOnMainLoopBlocking([this, reason_str]() {
        ESP_LOGI(TAG, "Prepare for local music playback: %s", reason_str.c_str());
        const DeviceState state = GetDeviceState();

        DisarmTtsWatchdog();
        tts_turn_id_.fetch_add(1);
        tts_expecting_audio_ = false;
        preserve_tts_audio_queue_ = false;
        wake_popup_audio_queued_ = false;
        tts_audio_packets_ = 0;
        last_tts_audio_packet_time_us_ = 0;
        tts_turn_started_time_us_ = 0;
        tts_sentence_text_seen_ = false;
        pending_long_tts_request_ = false;
        tts_long_response_mode_ = false;
        aborted_ = true;

        audio_service_.EnableVoiceProcessing(false);
        audio_service_.ResetDecoder();
        audio_service_.ClearUplinkQueues();

        if (protocol_ != nullptr && protocol_->IsAudioChannelOpened()) {
            if (state == kDeviceStateListening || state == kDeviceStateConnecting) {
                protocol_->SendStopListening();
            }
            if (state == kDeviceStateSpeaking || state == kDeviceStateListening || state == kDeviceStateConnecting) {
                protocol_->SendAbortSpeaking(kAbortReasonNone);
            }
            protocol_->CloseAudioChannel();
        }

        SetDeviceState(kDeviceStateIdle);
        audio_service_.EnableWakeWordDetection(false);
        aborted_ = false;
    });
}

void Application::SetChatRouteMode(const std::string& route) {
    if (route == "openclaw" || route == "open_claw" || route == "lobster") {
        chat_route_mode_ = "openclaw";
    } else if (route == "dictation" || route == "telnet" || route == "pc_dictation") {
        chat_route_mode_ = "dictation";
    } else if (route == "none" || route == "inactive" || route == "off") {
        chat_route_mode_ = "none";
    } else {
        chat_route_mode_ = "xiaozhi";
    }
}

void Application::SendDictationConnectorPcMode(const std::string& mode)
{
#if defined(CONFIG_DICTATION_RELAY_VIA_CLOUD) && CONFIG_DICTATION_RELAY_VIA_CLOUD
    if (!protocol_) {
        return;
    }
    std::string m = "subtitle";
    if (mode == "inject" || mode == "both") {
        m = mode;
    }
    std::string j = std::string("{\"type\":\"dictation.control\",\"event\":\"settings\",\"pc_mode\":\"") + m +
                    "\",\"session_id\":\"" + protocol_->session_id() + "\"}";
    SendProtocolJson(j);
#else
    (void)mode;
#endif
}

void Application::SendDictationConnectorEnter()
{
#if defined(CONFIG_DICTATION_RELAY_VIA_CLOUD) && CONFIG_DICTATION_RELAY_VIA_CLOUD
    if (!protocol_) {
        return;
    }
    std::string j = std::string("{\"type\":\"dictation.control\",\"event\":\"enter\",\"session_id\":\"") +
                    protocol_->session_id() + "\"}";
    SendProtocolJson(j);
#endif
}

void Application::SendDictationConnectorSubtitleSession(bool active, bool start_transmit)
{
#if defined(CONFIG_DICTATION_RELAY_VIA_CLOUD) && CONFIG_DICTATION_RELAY_VIA_CLOUD
    if (!protocol_) {
        return;
    }
    const char* av = active ? "true" : "false";
    std::string j = std::string("{\"type\":\"dictation.control\",\"event\":\"subtitle_session\",\"active\":") + av +
                    ",\"session_id\":\"" + protocol_->session_id() + "\"";
    if (active && start_transmit) {
        j += ",\"transmit\":true";
    }
    j += "}";
    SendProtocolJson(j);
#else
    (void)active;
    (void)start_transmit;
#endif
}

void Application::SendDictationConnectorSegmentEnd()
{
#if defined(CONFIG_DICTATION_RELAY_VIA_CLOUD) && CONFIG_DICTATION_RELAY_VIA_CLOUD
    if (!protocol_) {
        return;
    }
    std::string j = std::string("{\"type\":\"dictation.control\",\"event\":\"segment_end\",\"session_id\":\"") +
                    protocol_->session_id() + "\"}";
    SendProtocolJson(j);
#endif
}

std::string Application::AsrStrategyForRoute(const std::string& route) {
    if (route == "openclaw" || route == "open_claw" || route == "lobster") {
        return "openclaw_bridge";
    }
    if (route == "dictation" || route == "telnet" || route == "pc_dictation") {
        return "dictation_relay";
    }
    if (route == "none" || route == "inactive" || route == "off") {
        return "inactive";
    }
    return "xiaozhi_chat";
}

ListeningMode Application::GetListeningModeForRoute(const std::string& route) const {
    if (route == "dictation" || route == "telnet" || route == "pc_dictation") {
        return kListeningModeManualStop;
    }
    return GetDefaultListeningMode();
}

void Application::SendChatRouteUpdate() {
    if (protocol_ == nullptr) {
        return;
    }
    // 退出 OpenClaw/听写等子页时本地会切到 none，但勿下发 session.update：
    // 云端会把 "none" 当成 xiaozhi 并启动空闲提醒（[SILENCE_TIMEOUT]→莫名 TTS）。
    if (chat_route_mode_ == "none" || chat_route_mode_ == "inactive" || chat_route_mode_ == "off") {
        ESP_LOGI(TAG, "Skip session.update for inactive route (avoid server silence-timeout TTS)");
        return;
    }
    // 注意：xiaozhi 路由也必须下发 session.update（asr_strategy=xiaozhi_chat），
    // 否则云端只做 STT、不跑 LLM→TTS，设备收不到 <<（tts），永远卡在“聆听中”。
    // 参考 esp-vocat-ui 工程：xiaozhi 路由同样发送 session.update。
    const std::string route = chat_route_mode_;
    const std::string strategy = AsrStrategyForRoute(route);
    if (route == last_sent_chat_route_ && strategy == last_sent_asr_strategy_) {
        ESP_LOGI(TAG, "Skip session.update (unchanged route=%s)", route.c_str());
        return;
    }
    const std::string session_id = protocol_->session_id();
    std::string json = "{\"type\":\"session.update\",\"chat_route\":\"" + route +
                       "\",\"asr_strategy\":\"" + strategy +
                       "\",\"session_id\":\"" + session_id + "\"}";
    Schedule([this, payload = std::move(json), route, strategy]() {
        if (protocol_ != nullptr) {
            protocol_->SendJsonPayload(payload);
            last_sent_chat_route_ = route;
            last_sent_asr_strategy_ = strategy;
            ESP_LOGI(TAG, "session.update chat_route=%s asr_strategy=%s", route.c_str(), strategy.c_str());
        }
    });
}

bool Application::IsDictationListenOnlySession() const
{
    return DictationForwardIsEnabled() && chat_route_mode_ == "dictation";
}

void Application::BeginDictationHold() {
    if (!DictationForwardIsEnabled()) {
        return;
    }
    auto* display = Board::GetInstance().GetDisplay();
    auto* em = vocat::GetVocatUiDisplay(display);
    if (em == nullptr || !em->IsTelnetDictationPageVisible()) {
        return;
    }
    if (!protocol_) {
        return;
    }

    dictation_hold_active_ = true;
    // 离开听写页再进入时 chat_route 可能仍是 none；必须先标 dictation 否则 listen 不带 skip_llm。
    SetChatRouteMode("dictation");

    auto state = GetDeviceState();
    if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
    }

    // 已在 listening 且 UDP 仍开着：只重发 listen/start，避免 return 后不再拾音、无 STT
    if (state == kDeviceStateListening && protocol_->IsAudioChannelOpened()) {
#if defined(CONFIG_DICTATION_RELAY_VIA_CLOUD) && CONFIG_DICTATION_RELAY_VIA_CLOUD
        SendChatRouteUpdate();
        SendDictationConnectorPcMode("inject");
        SendDictationConnectorSubtitleSession(true, true);
#endif
        protocol_->SendStartListening(GetListeningModeForCurrentRoute(),
                                      true,
                                      AsrStrategyForCurrentRoute().c_str());
        audio_service_.EnableVoiceProcessing(true);
        return;
    }

    if (!protocol_->IsAudioChannelOpened()) {
        SetDeviceState(kDeviceStateConnecting);
        Schedule([this]() {
            if (GetDeviceState() != kDeviceStateConnecting) {
                return;
            }
            if (!protocol_) {
                dictation_hold_active_ = false;
                SetDeviceState(kDeviceStateIdle);
                return;
            }
            if (!protocol_->OpenAudioChannel()) {
                dictation_hold_active_ = false;
                SetDeviceState(kDeviceStateIdle);
                audio_service_.EnableWakeWordDetection(true);
                return;
            }
            if (!dictation_hold_active_) {
                // 用户已在「连接中」结束本轮听写：只关 UDP/音频态，勿发 goodbye（否则会拆掉整条 MQTT+UDP，Connector 长时间收不到 stt）
                protocol_->CloseAudioChannel(false);
                SetDeviceState(kDeviceStateIdle);
                return;
            }
#if defined(CONFIG_DICTATION_RELAY_VIA_CLOUD) && CONFIG_DICTATION_RELAY_VIA_CLOUD
            // 须在 hello 建立 handler 之后再发，否则 session.update 落在已关闭的旧会话上。
            SendChatRouteUpdate();
            SendDictationConnectorPcMode("inject");
            SendDictationConnectorSubtitleSession(true, true);
#endif
            // 听写页由用户点波纹结束拾音，须 manual，避免 VAD 自动停录后 idle 重开导致叠字。
            SetListeningMode(GetListeningModeForCurrentRoute());
        });
    } else {
#if defined(CONFIG_DICTATION_RELAY_VIA_CLOUD) && CONFIG_DICTATION_RELAY_VIA_CLOUD
        SendChatRouteUpdate();
        SendDictationConnectorPcMode("inject");
        SendDictationConnectorSubtitleSession(true, true);
#endif
        SetListeningMode(GetListeningModeForCurrentRoute());
    }
}

void Application::ClearDictationConnectorState() {
    if (!DictationForwardIsEnabled()) {
        return;
    }
#if defined(CONFIG_DICTATION_RELAY_VIA_CLOUD) && CONFIG_DICTATION_RELAY_VIA_CLOUD
    if (protocol_) {
        std::string j = std::string("{\"type\":\"dictation.control\",\"event\":\"clear\",\"session_id\":\"") +
                        protocol_->session_id() + "\"}";
        SendProtocolJson(j);
    }
#else
    DictationForwardEnqueueControl("clear");
#endif
}

void Application::EndDictationHold(bool clear_connector) {
    // 点波纹仅结束本段拾音时勿清 hold，否则无法自动重连 UDP/拾音，且下一段「开始传输」会异常
    if (clear_connector) {
        dictation_hold_active_ = false;
    }
    if (!DictationForwardIsEnabled()) {
        return;
    }
#if defined(CONFIG_DICTATION_RELAY_VIA_CLOUD) && CONFIG_DICTATION_RELAY_VIA_CLOUD
    // 点聆听波纹结束本段：不清屏，通知 Connector 把当前合并文字注入输入框
    if (!clear_connector && protocol_) {
        SendDictationConnectorSegmentEnd();
    }
#endif
    if (clear_connector) {
        ClearDictationConnectorState();
    }
    auto state = GetDeviceState();
    if (state == kDeviceStateListening) {
        StopListening();
    } else if (state == kDeviceStateConnecting) {
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
        SetDeviceState(kDeviceStateIdle);
        audio_service_.EnableWakeWordDetection(true);
    }
}

void Application::ToggleDictationHold() {
    if (dictation_hold_active_) {
        EndDictationHold(true);
    } else {
        BeginDictationHold();
    }
}

void Application::ToggleChatState() {
    xEventGroupSetBits(event_group_, MAIN_EVENT_TOGGLE_CHAT);
}

void Application::StartListening() {
    start_listening_pending_ = true;
    xEventGroupSetBits(event_group_, MAIN_EVENT_START_LISTENING);
}

void Application::StopListening() {
    xEventGroupSetBits(event_group_, MAIN_EVENT_STOP_LISTENING);
}

void Application::HandleToggleChatEvent() {
    if (rebind_flow_running_) {
        ESP_LOGI(TAG, "Ignore ToggleChatState while rebind flow is running");
        return;
    }
    auto display = Board::GetInstance().GetDisplay();
    if (IsTelnetDictationPageOnScreen(display)) {
        ESP_LOGI(TAG, "Ignore ToggleChatState on Telnet dictation page (hold-to-talk)");
        return;
    }
    if (IsNonEmotePageBlockingManualChat(display)) {
        auto* emote_d = vocat::GetVocatUiDisplay(display);
        if (emote_d != nullptr && emote_d->IsIntimacyPageVisible()) {
            ESP_LOGI(TAG, "Tap dismiss intimacy page");
            emote_d->ReturnToMainMenu();
            return;
        }
        ESP_LOGI(TAG, "Ignore ToggleChatState while non-emote page visible");
        SwitchToIdle();
        return;
    }

    auto* emote_d = vocat::GetVocatUiDisplay(display);
    if (IsChatRouteNone() && (emote_d == nullptr || !emote_d->IsOpenClawPageVisible())) {
        ESP_LOGW(TAG, "Toggle chat ignored: no chat_route (open Home / OpenClaw / 听写 from ring first)");
        return;
    }

    auto state = GetDeviceState();
    
    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (state == kDeviceStateConnecting) {
        // Second tap while websocket is still opening: previously no branch matched, UI looked "listening" but state was connecting.
        protocol_->CloseAudioChannel();
        SetDeviceState(kDeviceStateIdle);
        return;
    }

    if (state == kDeviceStateIdle) {
        ListeningMode mode = GetDefaultListeningMode();
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this, mode]() {
                ContinueOpenAudioChannel(mode);
            });
            return;
        }
        SetListeningMode(mode);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
        SetListeningMode(GetDefaultListeningMode());
    } else if (state == kDeviceStateListening) {
        // Closing the websocket alone may not run OnDisconnected synchronously; mirror StopListening so
        // state reliably returns to idle and another tap can start a new session.
        if (protocol_) {
            protocol_->SendStopListening();
            protocol_->CloseAudioChannel();
        }
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::ContinueOpenAudioChannel(ListeningMode mode) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            ESP_LOGW(TAG, "OpenAudioChannel failed, return idle and clear uplink");
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.ClearUplinkQueues();
            SetDeviceState(kDeviceStateIdle);
            audio_service_.EnableWakeWordDetection(true);
            return;
        }
    }

    SetListeningMode(mode);
}

void Application::HandleStartListeningEvent() {
    if (rebind_flow_running_) {
        ESP_LOGI(TAG, "Ignore StartListening while rebind flow is running");
        start_listening_pending_ = false;
        return;
    }
    auto display = Board::GetInstance().GetDisplay();
    if (IsTelnetDictationPageOnScreen(display)) {
        ESP_LOGI(TAG, "Ignore StartListening on Telnet dictation page");
        start_listening_pending_ = false;
        return;
    }
    if (IsNonEmotePageBlockingManualChat(display)) {
        ESP_LOGI(TAG, "Ignore StartListening while non-emote page visible");
        start_listening_pending_ = false;
        SwitchToIdle();
        return;
    }

    auto state = GetDeviceState();
    
    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }
    
    if (state == kDeviceStateIdle) {
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this]() {
                ContinueOpenAudioChannel(kListeningModeManualStop);
            });
            return;
        }
        SetListeningMode(kListeningModeManualStop);
        start_listening_pending_ = false;
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
        SetListeningMode(kListeningModeManualStop);
        start_listening_pending_ = false;
    } else if (state == kDeviceStateListening) {
        start_listening_pending_ = false;
    }
}

void Application::HandleStopListeningEvent() {
    auto state = GetDeviceState();
    
    if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    } else if (state == kDeviceStateListening) {
        if (protocol_) {
            protocol_->SendStopListening();
        }
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleWakeWordDetectedEvent() {
    if (rebind_flow_running_) {
        ESP_LOGI(TAG, "Ignore wake word while rebind flow is running");
        audio_service_.ClearUplinkQueues();
        return;
    }
    if (!protocol_) {
        return;
    }
    auto display = Board::GetInstance().GetDisplay();
    if (EnterHomeChatFromRingMenuIfVisible(display)) {
        /* Only switch UI/route — do NOT ArmHomeChatIdle here. That would re-enable
         * wake-word AFE mid-invoke (before connecting) and race the listen path. */
        ESP_LOGI(TAG, "Wake word on ring menu -> Home chat");
        SetChatRouteMode("xiaozhi");
        SendChatRouteUpdate();
    } else if (PauseMusicOnWakeWordIfVisible(display)) {
        audio_service_.EnableWakeWordDetection(false);
        SwitchToIdle();
        return;
    }

    // 听写转发页独占 UDP 会话，语音唤醒词不打断（须在 IsNonEmotePageVisible 之前判断，
    // 因为该函数也把听写页算作非 emote 页，否则会误关会话）。
    if (IsTelnetDictationPageOnScreen(display)) {
        ESP_LOGI(TAG, "Ignore wake word on Telnet dictation page (keep UDP session)");
        audio_service_.EnableWakeWordDetection(false);
        SwitchToIdle();
        return;
    }
    // 全局唤醒：其他非 emote 页面（含 OpenClaw）关闭并切回小智对话
    if (IsNonEmotePageVisible(display)) {
        ESP_LOGI(TAG, "Wake word on non-emote page: closing page, entering home chat");
        auto* ui = vocat::GetVocatUiDisplay(display);
        if (ui != nullptr) {
            ui->ShowMusicPage(false);
            ui->ShowPicturePage(false);
            ui->ShowClockPage(false);
            ui->ShowSettingsPage(false);
            ui->ShowIntimacyPage(false);
            ui->ShowHourglassPage(false);
            ui->ShowOpenClawPage(false, true);
            ui->EnterHomeChatFromRing();
        }
        SetChatRouteMode("xiaozhi");
        SendChatRouteUpdate();
        // 关闭页面后立即进入唤醒流程，避免走后面的正常分支（会被 Schedule 延迟导致 UI 状态判断不同步）
        audio_service_.EnableWakeWordDetection(false);
#if CONFIG_SEND_WAKE_WORD_DATA
        audio_service_.EncodeWakeWord();
#endif
        auto wake_word = audio_service_.GetLastWakeWord();
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            Schedule([this, wake_word]() {
                ContinueWakeWordInvoke(wake_word);
            });
        } else {
            ContinueWakeWordInvoke(wake_word);
        }
        return;
    }
    auto* emote_w = vocat::GetVocatUiDisplay(display);
    if (IsChatRouteNone() && (emote_w == nullptr || !emote_w->IsOpenClawPageVisible())) {
        ESP_LOGW(TAG, "Wake word ignored: no chat_route (pick a ring menu chat mode first)");
        return;
    }

    auto state = GetDeviceState();
    auto wake_word = audio_service_.GetLastWakeWord();
    ESP_LOGI(TAG, "Wake word detected: %s (state: %d)", wake_word.c_str(), (int)state);

    if (state == kDeviceStateIdle) {
        audio_service_.EnableWakeWordDetection(false);
#if CONFIG_SEND_WAKE_WORD_DATA
        /* Only encode when we will upload wake-word audio; otherwise this burns
         * internal RAM during MQTT reconnect and causes listen-start ENOMEM. */
        audio_service_.EncodeWakeWord();
#endif
        auto wake_word = audio_service_.GetLastWakeWord();

        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update),
            // then continue with OpenAudioChannel which may block for ~1 second
            Schedule([this, wake_word]() {
                ContinueWakeWordInvoke(wake_word);
            });
            return;
        }
        // Channel already opened, continue directly
        ContinueWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateSpeaking || state == kDeviceStateListening) {
        AbortSpeaking(kAbortReasonWakeWordDetected);
        // Clear send queue to avoid sending residues to server
        while (audio_service_.PopPacketFromSendQueue()) {
        }

        if (state == kDeviceStateListening) {
            SendChatRouteUpdate();
            const bool route_ext = chat_route_mode_ != "xiaozhi";
            protocol_->SendStartListening(GetListeningModeForCurrentRoute(),
                                         IsDictationListenOnlySession(),
                                         route_ext ? AsrStrategyForCurrentRoute().c_str() : nullptr);
            audio_service_.ResetDecoder();
            audio_service_.PlaySound(Lang::Sounds::OGG_POPUP());
            wake_popup_audio_queued_ = true;
            // Re-enable wake word detection as it was stopped by the detection itself
            audio_service_.EnableWakeWordDetection(true);
        } else {
            // Play popup sound and start listening again
            play_popup_on_listening_ = true;
            SetListeningMode(GetDefaultListeningMode());
        }
    } else if (state == kDeviceStateActivating) {
        // Restart the activation check if the wake word is detected during activation
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::ContinueWakeWordInvoke(const std::string& wake_word) {
    auto* disp = Board::GetInstance().GetDisplay();
    if (EnterHomeChatFromRingMenuIfVisible(disp)) {
        SetChatRouteMode("xiaozhi");
        SendChatRouteUpdate();
        /* Connecting path owns mic/AFE; do not ArmHomeChatIdle. */
    } else if (IsNonEmotePageVisible(disp) || IsTelnetDictationPageOnScreen(disp)) {
        ESP_LOGI(TAG, "ContinueWakeWordInvoke canceled: non-emote page visible");
        audio_service_.EnableWakeWordDetection(false);
        SwitchToIdle();
        return;
    }
    auto* emote_c = vocat::GetVocatUiDisplay(disp);
    if (IsChatRouteNone() && (emote_c == nullptr || !emote_c->IsOpenClawPageVisible())) {
        ESP_LOGW(TAG, "ContinueWakeWordInvoke canceled: no chat_route");
        audio_service_.EnableWakeWordDetection(true);
        SetDeviceState(kDeviceStateIdle);
        return;
    }

    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }

    audio_service_.ResetDecoder();
    audio_service_.ClearUplinkQueues();
    udp_audio_send_failures_ = 0;
    last_udp_audio_send_failure_us_ = 0;

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            ESP_LOGW(TAG, "ContinueWakeWordInvoke: OpenAudioChannel failed");
            audio_service_.EnableWakeWordDetection(true);
            SetDeviceState(kDeviceStateIdle);
            return;
        }
    }

    ESP_LOGI(TAG, "Wake word detected: %s", wake_word.c_str());
#if CONFIG_SEND_WAKE_WORD_DATA
    // Encode and send the wake word data to the server
    while (auto packet = audio_service_.PopWakeWordPacket()) {
        protocol_->SendAudio(std::move(packet));
    }
#else
    // PlaySound here would be cleared by ResetDecoder in EnableVoiceProcessing
    play_popup_on_listening_ = true;
#endif
    /* Always notify server of wake-word detect (independent of PCM upload). */
    protocol_->SendWakeWordDetected(wake_word);
    SetListeningMode(GetDefaultListeningMode());
}

void Application::HandleStateChangedEvent() {
    DeviceState new_state = state_machine_.GetState();
    const DeviceState old_state = last_state_;
    last_state_ = new_state;
    clock_ticks_ = 0;

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto led = board.GetLed();
    led->OnStateChanged();

#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
    if (old_state == kDeviceStateListening && new_state != kDeviceStateListening) {
        // Finalize one direction while the base is still available, then stop all
        // DOA work before voice processing is torn down for the new state.
        DisableVocatDoaRuntime(board, !IsVocatDoaAvailable(board));
    }
#endif

    if (IsNonEmotePageBlockingManualChat(display) &&
        (new_state == kDeviceStateConnecting ||
         new_state == kDeviceStateListening ||
         new_state == kDeviceStateSpeaking)) {
        ESP_LOGI(TAG, "Force idle while non-emote page visible (state=%s)",
                 DeviceStateMachine::GetStateName(new_state));
        SetDeviceState(kDeviceStateIdle);
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
        audio_service_.EnableVoiceProcessing(false);
        audio_service_.EnableWakeWordDetection(false);
        return;
    }

    // 真正离开配网相关状态(wifi_configuring/audio_testing 互相切换不算)时清掉
    // 配网持续提示;之后默认 UI / chat message 不再被强制保留。
    if (auto* emote_hint = vocat::GetVocatUiDisplay(display);
        emote_hint != nullptr && emote_hint->IsWifiConfigHintActive() &&
        new_state != kDeviceStateWifiConfiguring &&
        new_state != kDeviceStateAudioTesting) {
        emote_hint->ClearWifiConfigHint();
    }

    switch (new_state) {
        case kDeviceStateUnknown:
        case kDeviceStateIdle:
            DisarmTtsWatchdog();
            end_chat_session_pending_ = false;
            tts_expecting_audio_ = false;
            preserve_tts_audio_queue_ = false;
            wake_popup_audio_queued_ = false;
            tts_audio_packets_ = 0;
            last_tts_audio_packet_time_us_ = 0;
            tts_turn_started_time_us_ = 0;
            tts_sentence_text_seen_ = false;
            pending_long_tts_request_ = false;
            tts_long_response_mode_ = false;
            audio_service_.ResetDecoder();
            // 先恢复主页可见，再 SetStatus「待命」，否则 home 隐藏时顶部状态栏会被继续隐藏。
            if (old_state == kDeviceStateActivating) {
                // 激活完成默认进入语音 AI 聊天页；底部上滑仍可打开圆环 UI 菜单。
                if (auto* emote = vocat::GetVocatUiDisplay(display)) {
                    emote->EnterHomeChatFromRing();
                }
            }
            display->SetStatus(Lang::Strings::STANDBY);
            display->ClearChatMessages();  // Clear messages first
            audio_service_.EnableVoiceProcessing(false);
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
            EnsureVocatAudioForIdle();
#endif
            if (old_state == kDeviceStateActivating) {
                SetChatRouteMode("xiaozhi");
                SendChatRouteUpdate();
                display->SetEmotion("neutral");
                // 全局唤醒：除 Telnet 听写页（独占 UDP 会话）外，任何子页面都保持唤醒词检测
                audio_service_.EnableWakeWordDetection(!IsTelnetDictationPageOnScreen(display));
            } else {
                display->SetEmotion("neutral");
                audio_service_.EnableWakeWordDetection(!IsTelnetDictationPageOnScreen(display));
            }
            if (start_listening_pending_) {
                // Recover from race: listening request may arrive while state is transient.
                xEventGroupSetBits(event_group_, MAIN_EVENT_START_LISTENING);
            }

            // Refresh pet metrics after a conversation ends (best-effort).
            if (old_state == kDeviceStateSpeaking || old_state == kDeviceStateListening) {
                Board::GetInstance().OnEnterIdleFromConversation();
                auto* music = Board::GetInstance().GetMusic();
                if (music != nullptr && (music->MusicPlaying() || music->IsDownloading() || music->IsRequestingMusic())) {
                    ESP_LOGI(TAG, "Skip PetMetrics while music is active");
                    break;
                }
                if (pet_metrics_task_handle_ == nullptr) {
                    CreatePsramStackTask([](void* arg) {
                        Application* app = static_cast<Application*>(arg);
                        app->PetMetricsTask();
                        app->pet_metrics_task_handle_ = nullptr;
                        vTaskDelete(NULL);
                    }, "pet_metrics", 4096 * 2, this, 2, &pet_metrics_task_handle_);
                }
            }

            break;
        case kDeviceStateConnecting:
            display->SetStatus(Lang::Strings::CONNECTING);
            display->SetEmotion("neutral");
            // 不要用空 system 消息：会清空默认/提示条，且历史上 SetStatus 未处理「连接中」时整屏会看起来没反应
            break;
        case kDeviceStateListening: {
            DisarmTtsWatchdog();
            display->SetStatus(Lang::Strings::LISTENING);
            display->SetEmotion("neutral");
            listening_entered_us_ = esp_timer_get_time();
            last_listening_dialog_activity_us_ = listening_entered_us_;
            last_audio_uplink_us_ = 0;
            listening_encode_busy_ticks_ = 0;
            listening_processor_recover_attempted_ = false;
            udp_audio_send_failures_ = 0;
            last_udp_audio_send_failure_us_ = 0;

            // Stop wake word before starting voice processor to avoid two AFE instances
            // competing for the same mic feed and racing on Deinitialize().
#ifndef CONFIG_WAKE_WORD_DETECTION_IN_LISTENING
            audio_service_.EnableWakeWordDetection(false);
#endif

            // Make sure the audio processor is running
            const bool dictation_mic_rearm =
                dictation_hold_active_ && IsTelnetDictationPageOnScreen(display);
            const bool entering_listen =
                old_state != kDeviceStateListening;
            const bool realtime_continue_after_tts =
                listening_mode_ == kListeningModeRealtime &&
                old_state == kDeviceStateSpeaking &&
                audio_service_.IsAudioProcessorRunning();
            if (end_chat_session_pending_ ||
                (protocol_ != nullptr && !protocol_->IsAudioChannelOpened() &&
                 old_state == kDeviceStateSpeaking)) {
                ESP_LOGW(TAG, "Skip listen start: session ending or audio channel closed");
                Schedule([this]() { EndChatAudioSession(true); });
                break;
            }
            if ((!realtime_continue_after_tts && entering_listen) || play_popup_on_listening_ ||
                !audio_service_.IsAudioProcessorRunning() || dictation_mic_rearm) {
                if (listening_mode_ == kListeningModeAutoStop) {
                    if (!audio_service_.WaitForPlaybackQueueEmpty(300)) {
                        ESP_LOGW(TAG, "Playback queue not empty before listening; continue to keep main loop responsive");
                    }
                }

                /* Publish listen/start BEFORE heavy AFE+AEC re-init. Otherwise the
                 * memory spike from AEC init causes MQTT write ENOMEM and aborts
                 * an otherwise successful wake-word session. */
                SendChatRouteUpdate();
                const bool route_ext = chat_route_mode_ != "xiaozhi";
                protocol_->SendStartListening(GetListeningModeForCurrentRoute(),
                                             IsDictationListenOnlySession(),
                                             route_ext ? AsrStrategyForCurrentRoute().c_str() : nullptr);

#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
                /* Start mic path without AEC first; enable AEC after MQTT flush. */
                EnsureVocatAudioForListening(false);
#endif
                audio_service_.EnableVoiceProcessing(true);
                if (!audio_service_.IsAudioProcessorRunning()) {
                    ESP_LOGE(TAG, "EnableVoiceProcessing failed after listen start");
                    RecoverStuckListening("voice processing failed to start");
                    break;
                }
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
                Schedule([this]() {
                    if (GetDeviceState() != kDeviceStateListening &&
                        GetDeviceState() != kDeviceStateSpeaking) {
                        return;
                    }
                    EnsureVocatAudioForListening(true);
                    if (GetDeviceState() == kDeviceStateListening &&
                        !audio_service_.IsAudioProcessorRunning()) {
                        RecoverStuckListening("AEC reinit lost voice processor");
                    }
                });
#endif
            } else {
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
                /* Still apply profile when continuing realtime after TTS. */
                EnsureVocatAudioForListening(true);
#endif
            }

#ifdef CONFIG_WAKE_WORD_DETECTION_IN_LISTENING
            // Enable wake word detection in listening mode (configured via Kconfig)
            audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
#else
            // Disable wake word detection in listening mode
            audio_service_.EnableWakeWordDetection(false);
#endif
            
            // Play popup sound after ResetDecoder (in EnableVoiceProcessing) has been called
            if (play_popup_on_listening_) {
                play_popup_on_listening_ = false;
                audio_service_.PlaySound(Lang::Sounds::OGG_POPUP());
                wake_popup_audio_queued_ = true;
            }
            break;
        }
        case kDeviceStateSpeaking:
            speaking_entered_time_us_ = esp_timer_get_time();
            ArmTtsWatchdog(TtsWatchdogTimeoutUs());
            display->SetStatus(Lang::Strings::SPEAKING);

            if (IsMl307Network()) {
                if (listening_mode_ != kListeningModeRealtime) {
                    audio_service_.EnableVoiceProcessing(false);
                    audio_service_.ClearUplinkQueues();
                }
                audio_service_.EnableWakeWordDetection(false);
            } else {
            /* Realtime (device AEC / barge-in) must keep uplink while speaking —
             * same as yoocar B board. EnableVoiceProcessing(true) no longer
             * FadeOut/ResetDecoder, so capture can stay on safely. */
            if (listening_mode_ != kListeningModeRealtime) {
                audio_service_.EnableVoiceProcessing(false);
                /* Do NOT reload WakeNet on every TTS turn — that reprints the full
                 * wakenet init log and stalls the main loop (~1s), often right when
                 * the first greeting UDP arrives. Re-arm wake word only on idle. */
                audio_service_.EnableWakeWordDetection(false);
            }
            }
            if (preserve_tts_audio_queue_ || tts_audio_packets_ > 0 || wake_popup_audio_queued_) {
                if (wake_popup_audio_queued_ && tts_audio_packets_ == 0) {
                    ESP_LOGI(TAG, "Preserve wake popup audio when TTS starts");
                }
                preserve_tts_audio_queue_ = false;
                wake_popup_audio_queued_ = false;
            } else {
                audio_service_.ResetDecoder();
            }
            break;
        case kDeviceStateWifiConfiguring: {
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(false);
            // 配网 UI 由 WifiBoard::StartWifiConfigMode 展示：
            // BLUFI 使用二维码页，热点配网使用持续文字提示；这里只收起圆环菜单。
            if (auto* emote_qr = vocat::GetVocatUiDisplay(display);
                emote_qr != nullptr) {
                emote_qr->HideRingMenuImmediate();
            }
            break;
        }
        default:
            // Do nothing
            break;
    }
    if (auto* emote_refresh = vocat::GetVocatUiDisplay(display)) {
        emote_refresh->RefreshOpenClawConversationUi(new_state);
        emote_refresh->RefreshTelnetDictationTransmissionUi(new_state);
    }
}

void Application::Schedule(std::function<void()>&& callback) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        main_tasks_.push_back(std::move(callback));
    }
    xEventGroupSetBits(event_group_, MAIN_EVENT_SCHEDULE);
}

uint64_t Application::TtsWatchdogTimeoutUs() const
{
    if (chat_route_mode_ == "openclaw") {
        return kTtsWatchdogOpenClawUs;
    }
    return kTtsWatchdogDefaultUs;
}

void Application::ArmTtsWatchdog(uint64_t timeout_us)
{
    if (tts_watchdog_timer_ == nullptr) {
        return;
    }
    esp_timer_stop(tts_watchdog_timer_);
    esp_timer_start_once(tts_watchdog_timer_, timeout_us);
}

void Application::DisarmTtsWatchdog()
{
    if (tts_watchdog_timer_ != nullptr) {
        esp_timer_stop(tts_watchdog_timer_);
    }
}

void Application::NoteListeningDialogActivity()
{
    last_listening_dialog_activity_us_ = esp_timer_get_time();
}

void Application::RecoverStuckListening(const char* reason)
{
    if (GetDeviceState() != kDeviceStateListening) {
        return;
    }
    ESP_LOGW(TAG, "Recover stuck listening: %s", reason != nullptr ? reason : "unknown");
    EndChatAudioSession(true);
}

void Application::EndChatAudioSession(bool send_goodbye)
{
    end_chat_session_pending_ = true;
    const auto state = GetDeviceState();
    if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
    }
    audio_service_.EnableVoiceProcessing(false);
    audio_service_.ClearUplinkQueues();
    tts_expecting_audio_ = false;
    if (protocol_) {
        if (state == kDeviceStateListening || state == kDeviceStateSpeaking ||
            state == kDeviceStateConnecting) {
            protocol_->SendStopListening();
        }
        if (protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel(send_goodbye);
        }
    }
    if (GetDeviceState() != kDeviceStateIdle) {
        SetDeviceState(kDeviceStateIdle);
    }
    end_chat_session_pending_ = false;
    ESP_LOGI(TAG, "Chat audio session ended (send_goodbye=%d)", (int)send_goodbye);
}

void Application::CheckListeningHealthOnClockTick()
{
    if (GetDeviceState() != kDeviceStateListening) {
        listening_encode_busy_ticks_ = 0;
        return;
    }

#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
    if (IsMl307Network() &&
        listening_mode_ == kListeningModeRealtime &&
        tts_expecting_audio_) {
        listening_encode_busy_ticks_ = 0;
        return;
    }
#endif

    const int64_t now = esp_timer_get_time();

#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
    if (listening_mode_ == kListeningModeRealtime) {
        const uint32_t internal_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        const uint32_t internal_largest =
            heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        if (internal_largest < kRealtimeLowInternalLargestBlockBytes) {
            ESP_LOGW(TAG, "Realtime listening internal heap too low: free=%u largest=%u",
                     (unsigned)internal_free, (unsigned)internal_largest);
            RecoverStuckListening("low internal heap in realtime listening");
            return;
        }
    }
#endif

    if (protocol_ == nullptr || !protocol_->IsAudioChannelOpened()) {
        RecoverStuckListening("audio channel closed or timed out");
        return;
    }

    if (!audio_service_.IsAudioProcessorRunning()) {
        if (!listening_processor_recover_attempted_) {
            listening_processor_recover_attempted_ = true;
            ESP_LOGW(TAG, "Listening: voice processor stopped, attempting restart");
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
            EnsureVocatAudioForListening(false);
#endif
            audio_service_.EnableVoiceProcessing(true);
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
            EnsureVocatAudioForListening(true);
#endif
            if (!audio_service_.IsAudioProcessorRunning()) {
                RecoverStuckListening("voice processor restart failed");
            }
            return;
        }
        RecoverStuckListening("voice processor dead");
        return;
    }

    if (audio_service_.IsEncodePathBusy()) {
        ++listening_encode_busy_ticks_;
        if (listening_encode_busy_ticks_ >= kListeningEncodeBusyTicksLimit) {
            RecoverStuckListening("encode/send path congested (uplink stalled)");
            return;
        }
    } else {
        listening_encode_busy_ticks_ = 0;
    }

    const int64_t uplink_dead_us =
        listening_mode_ == kListeningModeRealtime ? kRealtimeListeningUplinkDeadUs : kListeningUplinkDeadUs;
    const int64_t uplink_stall_us =
        listening_mode_ == kListeningModeRealtime ? kRealtimeListeningUplinkStallUs : kListeningUplinkStallUs;
    if (last_audio_uplink_us_ == 0 &&
        listening_entered_us_ > 0 &&
        now - listening_entered_us_ > uplink_dead_us) {
        RecoverStuckListening("no uplink audio after listen start");
        return;
    }

    if (last_audio_uplink_us_ > 0 &&
        now - last_audio_uplink_us_ > uplink_stall_us) {
        RecoverStuckListening("uplink audio stalled");
        return;
    }

    /* Dictation hold is user-driven; do not auto-idle on silence. */
    if (dictation_hold_active_ || listening_mode_ == kListeningModeManualStop) {
        return;
    }

    /* Local UDP Send()>0 on ML307 does not mean the server received speech.
     * If we never got STT/TTS after listen start, bail sooner than the 90s idle. */
    const int64_t no_stt_us =
        listening_mode_ == kListeningModeRealtime ? kRealtimeListeningNoSttUs : kListeningNoSttUs;
    if (listening_entered_us_ > 0 &&
        last_listening_dialog_activity_us_ == listening_entered_us_ &&
        now - listening_entered_us_ > no_stt_us) {
        const int64_t no_stt_ms = (now - listening_entered_us_) / 1000;
        ESP_LOGW(TAG, "Listening health: uplink_ok=%d voice=%d (no STT for %ld ms)",
                 last_audio_uplink_us_ > 0 ? 1 : 0,
                 audio_service_.IsVoiceDetected() ? 1 : 0,
                 static_cast<long>(no_stt_ms));
        RecoverStuckListening("no STT/TTS after listen start");
        return;
    }

    if (last_listening_dialog_activity_us_ > 0 &&
        now - last_listening_dialog_activity_us_ > kListeningDialogIdleUs) {
        RecoverStuckListening("no dialog activity (STT/TTS) for 90s");
    }
}

void Application::StartTtsPlaybackDrainTo(DeviceState target_after_playback, uint32_t turn_id)
{
    if (GetDeviceState() != kDeviceStateSpeaking) {
        return;
    }
    if (turn_id != tts_turn_id_.load()) {
        ESP_LOGI(TAG, "Cancel stale TTS drain before wait turn=%lu current=%lu",
                 static_cast<unsigned long>(turn_id),
                 static_cast<unsigned long>(tts_turn_id_.load()));
        return;
    }
    if (tts_audio_packets_ == 0) {
        ESP_LOGW(TAG, "TTS stop without UDP audio packets, switch state directly");
        if (turn_id != tts_turn_id_.load()) {
            ESP_LOGI(TAG, "Cancel stale empty TTS drain turn=%lu current=%lu",
                     static_cast<unsigned long>(turn_id),
                     static_cast<unsigned long>(tts_turn_id_.load()));
            return;
        }
        if (target_after_playback == kDeviceStateListening) {
            audio_service_.ResetDecoder();
        }
        tts_turn_started_time_us_ = 0;
        tts_sentence_text_seen_ = false;
        tts_long_response_mode_ = false;
        tts_expecting_audio_ = false;
        SetDeviceState(target_after_playback);
        return;
    }

    const bool fast_listening_handoff =
        target_after_playback == kDeviceStateListening &&
        listening_mode_ != kListeningModeRealtime &&
        !tts_long_response_mode_;
    const uint32_t drain_max_ms = tts_long_response_mode_ ? kTtsLongDrainMaxMs : kTtsDrainMaxMs;
    const int64_t drain_recent_audio_us = tts_long_response_mode_
        ? kTtsLongDrainRecentAudioUs
        : (fast_listening_handoff ? kTtsDrainFastRecentAudioUs : kTtsDrainRecentAudioUs);
    uint32_t waited_ms = 0;
    while (waited_ms < drain_max_ms) {
        const bool queue_empty = audio_service_.WaitForPlaybackQueueEmpty(kTtsDrainStepMs);
        waited_ms += kTtsDrainStepMs;

        const int64_t now_us = esp_timer_get_time();
        const bool recently_received_tts =
            last_tts_audio_packet_time_us_ > 0 &&
            now_us - last_tts_audio_packet_time_us_ < drain_recent_audio_us;
        if (turn_id != tts_turn_id_.load()) {
            ESP_LOGI(TAG, "Cancel stale TTS drain during wait turn=%lu current=%lu waited=%lu",
                     static_cast<unsigned long>(turn_id),
                     static_cast<unsigned long>(tts_turn_id_.load()),
                     static_cast<unsigned long>(waited_ms));
            return;
        }
        if (queue_empty && !recently_received_tts) {
            break;
        }
        if (queue_empty && recently_received_tts) {
            vTaskDelay(pdMS_TO_TICKS(kTtsDrainStepMs));
        }
        if ((waited_ms % 1000) == 0) {
            ESP_LOGW(TAG, "TTS drain waiting: queue_empty=%d recent=%d fast=%d waited=%lu",
                     queue_empty,
                     recently_received_tts,
                     fast_listening_handoff ? 1 : 0,
                     static_cast<unsigned long>(waited_ms));
        }
    }

    if (!audio_service_.WaitForPlaybackQueueEmpty(0)) {
        ESP_LOGW(TAG, "TTS drain max wait reached, force state transition (long=%d waited=%lu)",
                 tts_long_response_mode_ ? 1 : 0,
                 static_cast<unsigned long>(waited_ms));
    }
    if (turn_id != tts_turn_id_.load()) {
        ESP_LOGI(TAG, "Cancel stale TTS drain before state turn=%lu current=%lu",
                 static_cast<unsigned long>(turn_id),
                 static_cast<unsigned long>(tts_turn_id_.load()));
        return;
    }
    tts_turn_started_time_us_ = 0;
    tts_sentence_text_seen_ = false;
    tts_long_response_mode_ = false;
    tts_expecting_audio_ = false;
    SetDeviceState(target_after_playback);
}

void Application::RecoverTtsWatchdogTo(DeviceState target_after_recovery)
{
    if (GetDeviceState() != kDeviceStateSpeaking) {
        return;
    }

    ESP_LOGW(TAG, "Recover stuck TTS session, target=%s",
             DeviceStateMachine::GetStateName(target_after_recovery));
    DisarmTtsWatchdog();
    tts_expecting_audio_ = false;
    preserve_tts_audio_queue_ = false;
    wake_popup_audio_queued_ = false;
    tts_audio_packets_ = 0;
    last_tts_audio_packet_time_us_ = 0;
    tts_turn_started_time_us_ = 0;
    tts_sentence_text_seen_ = false;
    pending_long_tts_request_ = false;
    tts_long_response_mode_ = false;
    audio_service_.EnableVoiceProcessing(false);
    audio_service_.ResetDecoder();
    audio_service_.ClearUplinkQueues();
    DeviceState recovery_target = target_after_recovery;
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        protocol_->SendAbortSpeaking(kAbortReasonNone);
        protocol_->CloseAudioChannel();
        recovery_target = kDeviceStateIdle;
    }
    aborted_ = false;
    SetDeviceState(recovery_target);
}

void Application::AbortSpeaking(AbortReason reason) {
    ESP_LOGI(TAG, "Abort speaking reason=%d long=%d packets=%lu",
             static_cast<int>(reason),
             tts_long_response_mode_ ? 1 : 0,
             static_cast<unsigned long>(tts_audio_packets_));
    aborted_ = true;
    tts_expecting_audio_ = false;
    wake_popup_audio_queued_ = false;
    pending_long_tts_request_ = false;
    tts_long_response_mode_ = false;
    tts_turn_started_time_us_ = 0;
    tts_sentence_text_seen_ = false;
    DisarmTtsWatchdog();
    audio_service_.ResetDecoder();
    if (protocol_) {
        protocol_->ResetIncomingAudioStream();
        protocol_->SendAbortSpeaking(reason);
    }
}

void Application::SetListeningMode(ListeningMode mode) {
    listening_mode_ = mode;
    SetDeviceState(kDeviceStateListening);
}

ListeningMode Application::GetDefaultListeningMode() const {
    return aec_mode_ == kAecOff ? kListeningModeAutoStop : kListeningModeRealtime;
}

void Application::Reboot() {
    ESP_LOGI(TAG, "Rebooting...");
    // Disconnect the audio channel
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        protocol_->CloseAudioChannel();
    }
    protocol_.reset();
    audio_service_.EnableWakeWordDetection(false);
    audio_service_.EnableVoiceProcessing(false);
    audio_service_.Stop();
    /* 先关功放再重启，避免重新配网/切网络时喇叭电流噪声。 */
    if (auto* codec = Board::GetInstance().GetAudioCodec()) {
        codec->EnableInput(false);
        codec->EnableOutput(false);
    }
    Board::GetInstance().SetAudioAnalysisMode(AudioAnalysisMode::DISABLED);

    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
}

bool Application::UpgradeFirmware(const std::string& url, const std::string& version) {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    const DeviceState previous_state = GetDeviceState();

    std::string upgrade_url = url;
    std::string version_info = version.empty() ? "(Manual upgrade)" : version;

    // Close audio channel if it's open
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        ESP_LOGI(TAG, "Closing audio channel before firmware upgrade");
        protocol_->CloseAudioChannel();
    }
    ESP_LOGI(TAG, "Starting firmware upgrade from URL: %s", upgrade_url.c_str());

    Alert(Lang::Strings::OTA_UPGRADE, Lang::Strings::UPGRADING, "download", Lang::Sounds::OGG_UPGRADE());
    vTaskDelay(pdMS_TO_TICKS(3000));

    SetDeviceState(kDeviceStateUpgrading);

    std::string message = std::string(Lang::Strings::NEW_VERSION) + version_info;
    display->SetChatMessage("system", message.c_str());
    display->ShowOtaProgress(0, 0, Lang::Strings::OTA_PREPARING_DOWNLOAD);

    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.Stop();
    vTaskDelay(pdMS_TO_TICKS(1000));

    bool upgrade_success = Ota::Upgrade(upgrade_url, [this, display](int progress, size_t speed) {
        auto update_progress = [display, progress, speed]() {
            char buffer[48];
            snprintf(buffer, sizeof(buffer), Lang::Strings::OTA_DOWNLOAD_PROGRESS_FMT,
                     progress, static_cast<unsigned>(speed / 1024));
            display->SetChatMessage("system", buffer);
            display->ShowOtaProgress(progress, speed, Lang::Strings::OTA_DOWNLOADING_FIRMWARE);
        };
        if (main_loop_task_handle_ != nullptr &&
            xTaskGetCurrentTaskHandle() == main_loop_task_handle_) {
            update_progress();
        } else {
            Schedule(std::move(update_progress));
        }
    });

    if (!upgrade_success) {
        // Upgrade failed, restart audio service and continue running
        ESP_LOGE(TAG, "Firmware upgrade failed, restarting audio service and continuing operation...");
        audio_service_.Start(); // Restart audio service
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER); // Restore power save level
        display->ShowOtaProgress(0, 0, Lang::Strings::UPGRADE_FAILED);
        vTaskDelay(pdMS_TO_TICKS(1500));
        display->HideOtaProgress();
        if (previous_state == kDeviceStateStarting || previous_state == kDeviceStateActivating) {
            SetDeviceState(kDeviceStateActivating);
        } else {
            SetDeviceState(kDeviceStateIdle);
        }
        Alert(Lang::Strings::ERROR, Lang::Strings::UPGRADE_FAILED, "circle_xmark", Lang::Sounds::OGG_EXCLAMATION());
        vTaskDelay(pdMS_TO_TICKS(1500));
        return false;
    } else {
        // Upgrade success, reboot immediately
        ESP_LOGI(TAG, "Firmware upgrade successful, rebooting...");
        display->SetChatMessage("system", "Upgrade successful, rebooting...");
        display->ShowOtaProgress(100, 0, Lang::Strings::OTA_UPGRADE_SUCCESS_REBOOT);
        vTaskDelay(pdMS_TO_TICKS(1000)); // Brief pause to show message
        Reboot();
        return true;
    }
}

void Application::WakeWordInvoke(const std::string& wake_word) {
    if (!protocol_) {
        return;
    }
    auto* disp = Board::GetInstance().GetDisplay();
    if (IsTelnetDictationPageOnScreen(disp)) {
        ESP_LOGI(TAG, "WakeWordInvoke ignored on Telnet dictation page (keep UDP session)");
        audio_service_.EnableWakeWordDetection(false);
        return;
    }
    if (EnterHomeChatFromRingMenuIfVisible(disp)) {
        SetChatRouteMode("xiaozhi");
        SendChatRouteUpdate();
        /* About to invoke chat — do not ArmHomeChatIdle (AFE race). */
    } else if (PauseMusicOnWakeWordIfVisible(disp)) {
        audio_service_.EnableWakeWordDetection(false);
        SwitchToIdle();
        return;
    } else if (IsNonEmotePageVisible(disp)) {
        // 全局唤醒：关闭当前子页面，切回 Home 聊天页，继续处理唤醒词
        ESP_LOGI(TAG, "WakeWordInvoke: closing non-emote page, entering home chat");
        auto* ui = vocat::GetVocatUiDisplay(disp);
        if (ui != nullptr) {
            ui->ShowMusicPage(false);
            ui->ShowPicturePage(false);
            ui->ShowClockPage(false);
            ui->ShowSettingsPage(false);
            ui->ShowIntimacyPage(false);
            ui->ShowHourglassPage(false);
            ui->ShowOpenClawPage(false, true);
            ui->EnterHomeChatFromRing();
        }
        SetChatRouteMode("xiaozhi");
        SendChatRouteUpdate();
    }

    auto state = GetDeviceState();
    
    if (state == kDeviceStateIdle) {
#if CONFIG_SEND_WAKE_WORD_DATA
        audio_service_.EncodeWakeWord();
#endif

        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this, wake_word]() {
                ContinueWakeWordInvoke(wake_word);
            });
            return;
        }
        // Channel already opened, continue directly
        ContinueWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateSpeaking) {
        ESP_LOGI(TAG, "WakeWordInvoke while speaking, abort current TTS");
        Schedule([this]() {
            AbortSpeaking(kAbortReasonNone);
        });
    } else if (state == kDeviceStateListening) {   
        Schedule([this]() {
            if (protocol_) {
                protocol_->CloseAudioChannel();
            }
        });
    }
}

bool Application::CanEnterSleepMode() {
    if (GetDeviceState() != kDeviceStateIdle) {
        return false;
    }

    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        return false;
    }

    if (!audio_service_.IsIdle()) {
        return false;
    }

    // Now it is safe to enter sleep mode
    return true;
}

void Application::SendMcpMessage(const std::string& payload) {
    // Always schedule to run in main task for thread safety
    Schedule([this, payload = std::move(payload)]() {
        if (protocol_) {
            protocol_->SendMcpMessage(payload);
        }
    });
}

void Application::SetAecMode(AecMode mode) {
    aec_mode_ = mode;
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
    EspVocatSetRealtimeChatEnabled(mode != kAecOff);
    if (mode != kAecOff) {
        EspVocatSetDoaEnabled(false);
    }
#endif
    Schedule([this]() {
        auto& board = Board::GetInstance();
        auto display = board.GetDisplay();
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
        ApplyVocatAudioExperienceFromSettings();
#else
        switch (aec_mode_) {
        case kAecOff:
            audio_service_.EnableDeviceAec(false);
            display->ShowNotification(Lang::Strings::RTC_MODE_OFF);
            break;
        case kAecOnServerSide:
            audio_service_.EnableDeviceAec(false);
            display->ShowNotification(Lang::Strings::RTC_MODE_ON);
            break;
        case kAecOnDeviceSide:
            audio_service_.EnableDeviceAec(true);
            display->ShowNotification(Lang::Strings::RTC_MODE_ON);
            break;
        }
#endif

        // If the AEC mode is changed, close the audio channel
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
    });
}

#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
void Application::EnsureVocatAudioForListening(bool enable_aec_now) {
    auto& board = Board::GetInstance();
    const bool doa_requested = EspVocatDoaEnabled();
    const bool base_online = IsVocatBaseOnline(board);
    const bool doa_available = IsVocatDoaAvailable(board);
    const bool doa_running = doa_available && GetDeviceState() == kDeviceStateListening;
    const bool realtime_enabled = EspVocatRealtimeChatEnabled() && !doa_requested;

    if (doa_available) {
        audio_service_.ApplyVocatDeviceAec(false);
        audio_service_.SyncVocatCaptureProfile(true);
        board.PrepareAudioAnalysis();
        if (doa_running) {
            board.SetVadStateChangeCallback([](bool) {});
            board.SetAudioDataProcessedCallback([](const int16_t*, size_t, size_t) {});
            board.SetAudioAnalysisMode(AudioAnalysisMode::DOA_FOLLOW);
        } else {
            DisableVocatDoaRuntime(board, false);
        }
        aec_mode_ = kAecOff;
        return;
    }

    DisableVocatDoaRuntime(board, true);
    audio_service_.SyncVocatCaptureProfile(false);
    if (realtime_enabled) {
        aec_mode_ = kAecOnDeviceSide;
        if (enable_aec_now) {
            const uint32_t internal_largest =
                heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
            if (internal_largest < kRealtimeAecMinInternalLargestBlockBytes) {
                ESP_LOGW(TAG, "Skip realtime AEC enable: internal largest=%u < %u",
                         (unsigned)internal_largest,
                         (unsigned)kRealtimeAecMinInternalLargestBlockBytes);
                audio_service_.ApplyVocatDeviceAec(false);
                return;
            }
        }
        audio_service_.ApplyVocatDeviceAec(enable_aec_now);
    } else {
        audio_service_.ApplyVocatDeviceAec(false);
        aec_mode_ = kAecOff;
    }
    (void)base_online;
}

void Application::EnsureVocatAudioForIdle() {
    auto& board = Board::GetInstance();
    const bool doa_available = IsVocatDoaAvailable(board);


    DisableVocatDoaRuntime(board, !doa_available);
    audio_service_.ApplyVocatDeviceAec(false);
    if (doa_available) {
        board.PrepareAudioAnalysis();
    }
    // An absent base always uses the normal microphone + playback-reference path.
    audio_service_.SyncVocatCaptureProfile(doa_available);
}

void Application::ApplyVocatAudioExperienceFromSettings() {
    auto& board = Board::GetInstance();
    const bool doa_requested = EspVocatDoaEnabled();
    const bool base_online = IsVocatBaseOnline(board);
    const bool doa_available = IsVocatDoaAvailable(board);
    const bool listening = GetDeviceState() == kDeviceStateListening;
    const bool doa_running = doa_available && listening;
    const bool realtime_enabled = EspVocatRealtimeChatEnabled() && !doa_requested;

    if (listening) {
        EnsureVocatAudioForListening(true);
    } else {
        EnsureVocatAudioForIdle();
    }

    if (doa_requested) {
        aec_mode_ = kAecOff;
    } else if (realtime_enabled) {
        aec_mode_ = kAecOnDeviceSide;
        if (!listening && GetDeviceState() == kDeviceStateSpeaking) {
            audio_service_.ApplyVocatDeviceAec(true);
        }
    } else {
        aec_mode_ = kAecOff;
    }

    ESP_LOGI(TAG,
             "VoCat audio profile: doa_requested=%d base_online=%d doa_available=%d "
             "doa_running=%d realtime_aec=%d input_ref=%d",
             doa_requested, base_online, doa_available, doa_running, realtime_enabled,
             board.GetAudioCodec()->input_reference());
}

void Application::SetVocatDoaEnabled(bool enabled) {
    EspVocatSetDoaEnabled(enabled);
    if (enabled) {
        EspVocatSetRealtimeChatEnabled(false);
    }
    Schedule([this, enabled]() {
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
        ApplyVocatAudioExperienceFromSettings();
        auto display = Board::GetInstance().GetDisplay();
        if (auto* ui = vocat::GetVocatUiDisplay(display)) {
            ui->RefreshSettingsPageUi();
        }
        display->ShowNotification(enabled ? Lang::Strings::DOA_ENABLED : Lang::Strings::DOA_DISABLED);
    });
}

void Application::SetVocatRealtimeChatEnabled(bool enabled) {
    EspVocatSetRealtimeChatEnabled(enabled);
    if (enabled) {
        EspVocatSetDoaEnabled(false);
    }
    Schedule([this, enabled]() {
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
        ApplyVocatAudioExperienceFromSettings();
        auto display = Board::GetInstance().GetDisplay();
        if (auto* ui = vocat::GetVocatUiDisplay(display)) {
            ui->RefreshSettingsPageUi();
        }
        display->ShowNotification(enabled ? Lang::Strings::RTC_MODE_ON : Lang::Strings::RTC_MODE_OFF);
    });
}
#endif

void Application::PlaySound(const std::string_view& sound) {
    audio_service_.PlaySound(sound);
}

void Application::PlaySound(const std::string_view& sound, int transient_volume) {
    audio_service_.PlaySound(sound, transient_volume);
}

void Application::ResetProtocol() {
    Schedule([this]() {
        // Close audio channel if opened
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
        // Reset protocol
        protocol_.reset();
    });
}

void Application::SwitchToIdle() {
    if (xTaskGetCurrentTaskHandle() == main_loop_task_handle_) {
        SwitchToIdleOnMainLoop();
        return;
    }
    Schedule([this]() {
        SwitchToIdleOnMainLoop();
    });
}

void Application::ArmHomeChatIdle() {
    if (xTaskGetCurrentTaskHandle() == main_loop_task_handle_) {
        ArmHomeChatIdleOnMainLoop();
        return;
    }
    Schedule([this]() {
        ArmHomeChatIdleOnMainLoop();
    });
}

void Application::ArmHomeChatIdleOnMainLoop() {
    auto* display = Board::GetInstance().GetDisplay();
    if (IsTelnetDictationPageOnScreen(display)) {
        ESP_LOGI(TAG, "ArmHomeChatIdle skipped: Telnet dictation page visible");
        audio_service_.EnableWakeWordDetection(false);
        return;
    }
    // 全局唤醒：允许在非 emote 子页面下保持唤醒词检测（Telnet 除外）
    if (IsNonEmotePageVisible(display)) {
        ESP_LOGI(TAG, "ArmHomeChatIdle on non-emote page: keeping wake word detection enabled");
        audio_service_.EnableWakeWordDetection(true);
        return;
    }
    if (chat_route_mode_ != "xiaozhi") {
        ESP_LOGI(TAG, "ArmHomeChatIdle skipped: route=%s", chat_route_mode_.c_str());
        return;
    }

    if (GetDeviceState() != kDeviceStateIdle) {
        ESP_LOGI(TAG, "ArmHomeChatIdle skipped from %s",
                 DeviceStateMachine::GetStateName(GetDeviceState()));
        return;
    }

    audio_service_.EnableVoiceProcessing(false);
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
    EnsureVocatAudioForIdle();
#endif
    audio_service_.EnableWakeWordDetection(true);
    ESP_LOGI(TAG, "Home chat idle wake word armed");
}

void Application::SwitchToIdleOnMainLoop() {
    dictation_hold_active_ = false;
    auto state = GetDeviceState();
    if (state != kDeviceStateListening &&
        state != kDeviceStateSpeaking &&
        state != kDeviceStateConnecting) {
        ESP_LOGI(TAG, "SwitchToIdle ignored from %s",
                 DeviceStateMachine::GetStateName(state));
        return;
    }

    ESP_LOGI(TAG, "Force switching to idle from %s",
             DeviceStateMachine::GetStateName(state));
    EndChatAudioSession(true);
}

void Application::TriggerWakeWord(const std::string &wake_word)
{
    auto* disp = Board::GetInstance().GetDisplay();
    if (IsTelnetDictationPageOnScreen(disp)) {
        ESP_LOGI(TAG, "TriggerWakeWord ignored on Telnet dictation page (keep UDP session)");
        audio_service_.EnableWakeWordDetection(false);
        return;
    }
    if (EnterHomeChatFromRingMenuIfVisible(disp)) {
        SetChatRouteMode("xiaozhi");
        SendChatRouteUpdate();
        /* ToggleChatState below owns the session; skip ArmHomeChatIdle. */
    } else if (IsNonEmotePageVisible(disp)) {
        ESP_LOGI(TAG, "TriggerWakeWord ignored while non-emote page visible");
        audio_service_.EnableWakeWordDetection(false);
        SwitchToIdle();
        return;
    }
    auto* emote = vocat::GetVocatUiDisplay(disp);
    if (emote != nullptr && emote->IsOpenClawPageVisible()) {
        ESP_LOGI(TAG, "TriggerWakeWord ignored on OpenClaw page (system gesture, not user speech)");
        return;
    }
    // 摸头/摇晃等为系统互动，仅在小智 Home 路由下当作用户话术；勿送入 OpenClaw/听写/未选路由。
    if (GetChatRouteMode() != "xiaozhi") {
        ESP_LOGI(TAG, "TriggerWakeWord ignored: system gesture (route=%s, need xiaozhi)",
                 GetChatRouteMode().c_str());
        return;
    }
    if ( GetDeviceState() == kDeviceStateIdle || GetDeviceState() == kDeviceStateSpeaking)
    {
        ToggleChatState();
    }
    vTaskDelay(pdMS_TO_TICKS(300));
    Schedule([this, wake_word]()
             {
        if (GetDeviceState() == kDeviceStateListening) {
            // 在监听状态下直接发送唤醒词
            protocol_->SendWakeWordDetected(wake_word);
            ESP_LOGI(TAG, "Wake word triggered in listening state: %s", wake_word.c_str());
            
        } else if (GetDeviceState() == kDeviceStateSpeaking) {
            // 在说话状态下，先中止说话，然后触发唤醒词
            AbortSpeaking(kAbortReasonWakeWordDetected);
            
            // 等待状态转换完成
            vTaskDelay(pdMS_TO_TICKS(500));

            protocol_->SendWakeWordDetected(wake_word);
            ESP_LOGI(TAG, "Wake word triggered after aborting speech: %s", wake_word.c_str());
            SetListeningMode(aec_mode_ == kAecOff ? kListeningModeAutoStop : kListeningModeRealtime);
            
        } });
}

// 新增：接收外部音频数据（如音乐播放）
void Application::AddAudioData(AudioStreamPacket &&packet)
{
    auto codec = Board::GetInstance().GetAudioCodec();
    if (GetDeviceState() == kDeviceStateIdle && codec->output_enabled())
    {
        // packet.payload包含的是原始PCM数据（int16_t）
        if (packet.payload.size() >= 2)
        {
            size_t num_samples = packet.payload.size() / sizeof(int16_t);
            std::vector<int16_t> pcm_data(num_samples);
            memcpy(pcm_data.data(), packet.payload.data(), packet.payload.size());

            const int output_rate = codec->output_sample_rate();
            if (packet.sample_rate != output_rate) {
                if (packet.sample_rate <= 0 || output_rate <= 0) {
                    ESP_LOGE(TAG, "Invalid sample rates: %d -> %d", packet.sample_rate, output_rate);
                    return;
                }
                const size_t before = pcm_data.size();
                pcm_data = ResampleMonoLinear(pcm_data, packet.sample_rate, output_rate);
                static uint32_t music_resample_log_count = 0;
                music_resample_log_count++;
                if (music_resample_log_count <= 3 || (music_resample_log_count % 500) == 0) {
                    ESP_LOGI(TAG, "Music PCM resampled %d -> %d Hz, samples %u -> %u",
                             packet.sample_rate,
                             output_rate,
                             static_cast<unsigned>(before),
                             static_cast<unsigned>(pcm_data.size()));
                }
            }
            ApplyMusicPcmGain(pcm_data);

            // 确保音频输出已启用
            if (!codec->output_enabled())
            {
                codec->EnableOutput(true);
            }

            // 发送PCM数据到音频编解码器
            codec->OutputData(pcm_data);

            audio_service_.UpdateOutputTimestamp();
        }
    }
}

void Application::ClearBridgePlayedPending()
{
    bridge_awaiting_played_ = false;
    bridge_played_deadline_clock_ = 0;
    bridge_pending_notify_id_.clear();
    bridge_pending_task_id_.clear();
}

bool Application::BridgeNotifyRecentlySeen(const std::string& id)
{
    for (size_t i = 0; i < kBridgeNotifyDedupe; ++i) {
        if (bridge_recent_notify_ids_[i] == id) {
            return true;
        }
    }
    return false;
}

void Application::BridgeMarkNotifySeen(const std::string& id)
{
    bridge_recent_notify_ids_[bridge_notify_dedupe_idx_ % kBridgeNotifyDedupe] = id;
    bridge_notify_dedupe_idx_++;
}

void Application::EmitNotifyAck(const std::string& notify_id, const std::string& task_id, const std::string& device_id)
{
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "type", "notify.ack");
    cJSON_AddNumberToObject(o, "schema_version", 1);
    cJSON_AddStringToObject(o, "notify_id", notify_id.c_str());
    cJSON_AddStringToObject(o, "task_id", task_id.c_str());
    cJSON_AddStringToObject(o, "device_id", device_id.c_str());
    char* printed = cJSON_PrintUnformatted(o);
    std::string json(printed);
    cJSON_free(printed);
    cJSON_Delete(o);
    SendProtocolJson(json);
}

void Application::EmitNotifyPlayed(const std::string& notify_id, const std::string& task_id, const std::string& device_id,
                                   int play_duration_ms)
{
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "type", "notify.played");
    cJSON_AddNumberToObject(o, "schema_version", 1);
    cJSON_AddStringToObject(o, "notify_id", notify_id.c_str());
    cJSON_AddStringToObject(o, "task_id", task_id.c_str());
    cJSON_AddStringToObject(o, "device_id", device_id.c_str());
    if (play_duration_ms > 0) {
        cJSON_AddNumberToObject(o, "play_duration_ms", play_duration_ms);
    }
    char* printed = cJSON_PrintUnformatted(o);
    std::string json(printed);
    cJSON_free(printed);
    cJSON_Delete(o);
    SendProtocolJson(json);
}

void Application::HandleNotifyTaskEvent(const cJSON* root)
{
    auto notify_id = cJSON_GetObjectItem(root, "notify_id");
    auto task_id = cJSON_GetObjectItem(root, "task_id");
    auto device_id_json = cJSON_GetObjectItem(root, "device_id");
    if (!cJSON_IsString(notify_id) || !cJSON_IsString(task_id)) {
        ESP_LOGW(TAG, "notify.task_event: missing notify_id or task_id");
        return;
    }

    std::string nid = notify_id->valuestring;
    std::string tid = task_id->valuestring;
    const std::string my_mac = SystemInfo::GetMacAddress();

    if (cJSON_IsString(device_id_json) && !MacAddressEquals(device_id_json->valuestring, my_mac.c_str())) {
        ESP_LOGW(TAG, "notify.task_event: device_id mismatch (got %s, this %s)",
                 device_id_json->valuestring, my_mac.c_str());
        return;
    }

    if (BridgeNotifyRecentlySeen(nid)) {
        Schedule([this, nid, tid, my_mac]() { EmitNotifyAck(nid, tid, my_mac); });
        return;
    }
    BridgeMarkNotifySeen(nid);

    bool need_speak = false;
    std::string display_text;
    auto payload = cJSON_GetObjectItem(root, "payload");
    if (cJSON_IsObject(payload)) {
        auto ns = cJSON_GetObjectItem(payload, "need_speak");
        if (cJSON_IsBool(ns)) {
            need_speak = cJSON_IsTrue(ns);
        }
        auto dt = cJSON_GetObjectItem(payload, "display_text");
        auto st = cJSON_GetObjectItem(payload, "speak_text");
        if (cJSON_IsString(dt)) {
            display_text = dt->valuestring;
        } else if (cJSON_IsString(st)) {
            display_text = st->valuestring;
        }
    }

    Schedule([this, nid, tid, my_mac, display_text, need_speak]() {
        EmitNotifyAck(nid, tid, my_mac);
        if (!display_text.empty()) {
            auto display = Board::GetInstance().GetDisplay();
            display->SetChatMessage("assistant", display_text.c_str());
        }
        if (!need_speak) {
            EmitNotifyPlayed(nid, tid, my_mac, 0);
        } else {
            bridge_awaiting_played_ = true;
            bridge_pending_notify_id_ = nid;
            bridge_pending_task_id_ = tid;
            bridge_played_deadline_clock_ = clock_ticks_ + 30;
        }
    });
}
