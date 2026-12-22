#include "mqtt_protocol.h"
#include "board.h"
#include "application.h"
#include "settings.h"

#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_wifi.h>
#include <cstring>
#include <arpa/inet.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <algorithm>
#include "assets/lang_config.h"

#define TAG "MQTT"

namespace {
constexpr size_t kUdpAudioNonceSize = 16;
constexpr size_t kUdpAudioMinOpusBytes = 8;
constexpr size_t kUdpAudioMaxOpusBytes = 1500;
constexpr uint32_t kUdpAudioMaxSequenceJump = 200;
/* Music/long TTS often arrives bursty under WiFi; wait a bit longer before
 * skipping holes so late reorders can still fill them. */
constexpr uint64_t kUdpAudioReorderWaitUs = 80000;
constexpr size_t kUdpAudioReorderMaxPackets = 48;
/* Mark gaps this large as "huge" for playback fade. Do NOT hard-resync here —
 * canceling the reorder buffer on gap>=12 caused singing stutter. */
constexpr uint32_t kUdpAudioHugeSequenceGap = 24;
constexpr uint32_t kUdpAudioOldSequenceLogEvery = 50;
/* Rate-limit reorder delay logs during music bursts. */
constexpr uint32_t kUdpAudioReorderLogEvery = 20;
// A standalone 16 kHz mono, 60 ms Opus frame encoded from 960 zero PCM samples.
// Use a real audio payload: a header-only datagram may be ignored by the gateway
// before it records the device's UDP return address.
constexpr uint8_t kUdpPrimingOpusSilence[] = {
    0x58, 0x02, 0xf9, 0x30, 0x4d, 0xbb, 0x0d, 0xe5, 0xe3, 0x92,
    0x09, 0x89, 0x38, 0xeb, 0xca, 0xe1, 0xb1, 0xd1, 0xdd, 0x85,
};
static_assert(OPUS_FRAME_DURATION_MS == 60, "UDP priming Opus frame must match uplink duration");
}

MqttProtocol::MqttProtocol() {
    event_group_handle_ = xEventGroupCreate();

    // Initialize reconnect timer
    esp_timer_create_args_t reconnect_timer_args = {
        .callback = [](void* arg) {
            MqttProtocol* protocol = (MqttProtocol*)arg;
            auto& app = Application::GetInstance();
            const auto state = app.GetDeviceState();
            /* Idle: keep MQTT warm. Listening/Connecting: recover after ENOMEM write drops. */
            if (state == kDeviceStateIdle ||
                state == kDeviceStateListening ||
                state == kDeviceStateConnecting ||
                state == kDeviceStateSpeaking) {
                ESP_LOGI(TAG, "Reconnecting to MQTT server (state=%d)", (int)state);
                auto alive = protocol->alive_;  // Capture alive flag
                app.Schedule([protocol, alive]() {
                    if (*alive) {
                        protocol->StartMqttClient(false);
                    }
                });
            }
        },
        .arg = this,
    };
    esp_timer_create(&reconnect_timer_args, &reconnect_timer_);

    esp_timer_create_args_t audio_reorder_timer_args = {
        .callback = [](void* arg) {
            auto* protocol = static_cast<MqttProtocol*>(arg);
            std::lock_guard<std::mutex> lock(protocol->channel_mutex_);
            protocol->audio_reorder_timer_active_ = false;
            protocol->FlushPendingAudio(true);
            if (!protocol->pending_audio_packets_.empty()) {
                protocol->ArmAudioReorderTimerLocked();
            }
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "udp_audio_reorder",
        .skip_unhandled_events = true,
    };
    esp_timer_create(&audio_reorder_timer_args, &audio_reorder_timer_);
}

MqttProtocol::~MqttProtocol() {
    ESP_LOGI(TAG, "MqttProtocol deinit");
    
    // Mark as dead first to prevent any pending scheduled tasks from executing
    *alive_ = false;
    
    if (reconnect_timer_ != nullptr) {
        esp_timer_stop(reconnect_timer_);
        esp_timer_delete(reconnect_timer_);
    }
    if (audio_reorder_timer_ != nullptr) {
        StopAudioReorderTimerLocked();
        esp_timer_delete(audio_reorder_timer_);
    }

    udp_.reset();
    mqtt_.reset();
    
    if (event_group_handle_ != nullptr) {
        vEventGroupDelete(event_group_handle_);
    }
}

bool MqttProtocol::Start() {
    return StartMqttClient(false);
}

bool MqttProtocol::StartMqttClient(bool report_error) {
    std::lock_guard<std::mutex> lock(mqtt_mutex_);

    if (mqtt_ != nullptr && mqtt_->IsConnected()) {
        esp_timer_stop(reconnect_timer_);
        Board::GetInstance().NotifyMqttTransportSuccess();
        return true;
    }

    /* Stop pending auto-reconnect while we (re)connect manually. */
    esp_timer_stop(reconnect_timer_);

    if (!Board::GetInstance().IsNetworkAssociated()) {
        ESP_LOGW(TAG, "Skip MQTT connect: network not associated");
        esp_timer_start_once(reconnect_timer_, MQTT_RECONNECT_INTERVAL_MS * 1000ULL);
        return false;
    }

    /* Mid-session MQTT reconnect must keep UDP/AES/session — otherwise TTS/uplink dies. */
    bool preserve_udp = false;
    {
        std::lock_guard<std::mutex> channel_lock(channel_mutex_);
        preserve_udp = (udp_ != nullptr && !session_id_.empty());
        if (!preserve_udp) {
            CancelPendingAudio();
            udp_.reset();
        }
    }
    ESP_LOGI(TAG, "MQTT (re)connect preserve_udp=%d session=%s",
             preserve_udp ? 1 : 0,
             session_id_.empty() ? "(none)" : session_id_.c_str());

    /* Light reclaim only — no device restart. Drop stale uplink packets and any
     * leftover WiFi scan list so mqtt_task has a better shot at a contiguous
     * internal block after long idle→reconnect cycles. */
    const size_t free_before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const size_t largest_before = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    Application::GetInstance().GetAudioService().ClearUplinkQueues(false);
    wifi_mode_t wifi_mode;
    if (esp_wifi_get_mode(&wifi_mode) == ESP_OK) {
        esp_wifi_scan_stop();
        esp_wifi_clear_ap_list();
    }
    const size_t free_after = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const size_t largest_after = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if (free_before != free_after || largest_before != largest_after) {
        ESP_LOGI(TAG, "MQTT reclaim: free_int %u->%u largest %u->%u",
                 (unsigned)free_before, (unsigned)free_after,
                 (unsigned)largest_before, (unsigned)largest_after);
    }

    if (mqtt_ != nullptr) {
        ESP_LOGW(TAG, "Recreating MQTT client (was started but not connected)");
        mqtt_.reset();
        /* Allow lwIP/MQTT task teardown to release sockets before next create. */
        vTaskDelay(pdMS_TO_TICKS(150));
    }

    Settings settings("mqtt", false);
    auto endpoint = settings.GetString("endpoint");
    auto client_id = settings.GetString("client_id");
    auto username = settings.GetString("username");
    auto password = settings.GetString("password");
    int keepalive_interval = settings.GetInt("keepalive", MQTT_KEEPALIVE_DEFAULT_SECONDS);
    publish_topic_ = settings.GetString("publish_topic");

    if (endpoint.empty()) {
        ESP_LOGW(TAG, "MQTT endpoint is not specified");
        if (report_error) {
            SetError(Lang::Strings::SERVER_NOT_FOUND);
        }
        return false;
    }

    auto network = Board::GetInstance().GetNetwork();
    mqtt_ = network != nullptr ? network->CreateMqtt(0) : nullptr;
    if (mqtt_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create MQTT client");
        if (report_error) {
            SetError(Lang::Strings::SERVER_NOT_CONNECTED);
        }
        esp_timer_start_once(reconnect_timer_, MQTT_RECONNECT_INTERVAL_MS * 1000ULL);
        return false;
    }
    mqtt_->SetKeepAlive(keepalive_interval);

    mqtt_->OnDisconnected([this]() {
        if (on_disconnected_ != nullptr) {
            on_disconnected_();
        }
        auto& app = Application::GetInstance();
        const auto state = app.GetDeviceState();
        const int delay_ms =
            (state == kDeviceStateListening || state == kDeviceStateConnecting ||
             state == kDeviceStateSpeaking)
                ? MQTT_RECONNECT_FAST_INTERVAL_MS
                : MQTT_RECONNECT_INTERVAL_MS;
        ESP_LOGI(TAG, "MQTT disconnected, schedule reconnect in %d seconds", delay_ms / 1000);
        esp_timer_start_once(reconnect_timer_, delay_ms * 1000ULL);
    });

    mqtt_->OnConnected([this]() {
        esp_timer_stop(reconnect_timer_);
        Board::GetInstance().NotifyMqttTransportSuccess();
        if (on_connected_ != nullptr) {
            on_connected_();
        }
    });

    mqtt_->OnMessage([this](const std::string& topic, const std::string& payload) {
        cJSON* root = cJSON_Parse(payload.c_str());
        if (root == nullptr) {
            ESP_LOGE(TAG, "Failed to parse json message %s", payload.c_str());
            return;
        }
        cJSON* type = cJSON_GetObjectItem(root, "type");
        if (!cJSON_IsString(type)) {
            ESP_LOGE(TAG, "Message type is invalid");
            cJSON_Delete(root);
            return;
        }

        if (strcmp(type->valuestring, "hello") == 0) {
            ParseServerHello(root);
        } else if (strcmp(type->valuestring, "goodbye") == 0) {
            auto session_id = cJSON_GetObjectItem(root, "session_id");
            ESP_LOGI(TAG, "Received goodbye message, session_id: %s", session_id ? session_id->valuestring : "null");
            ESP_LOGI(TAG, "Goodbye payload: %s", payload.c_str());
            // Forward to application layer so it can handle unbind-related goodbye reasons.
            if (on_incoming_json_ != nullptr) {
                on_incoming_json_(root);
            }
            if (session_id == nullptr || session_id_ == session_id->valuestring) {
                auto alive = alive_;  // Capture alive flag
                Application::GetInstance().Schedule([this, alive]() {
                    if (*alive) {
                        // Server initiated goodbye, don't send goodbye back to avoid ping-pong
                        CloseAudioChannel(false);
                    }
                });
            }
        } else if (on_incoming_json_ != nullptr) {
            if (strcmp(type->valuestring, "tts") == 0) {
                auto state = cJSON_GetObjectItem(root, "state");
                if (cJSON_IsString(state) &&
                    (strcmp(state->valuestring, "start") == 0 ||
                     strcmp(state->valuestring, "stop") == 0)) {
                    std::lock_guard<std::mutex> lock(channel_mutex_);
                    ESP_LOGI(TAG, "UDP TTS %s: session=%s raw_rx=%lu delivered_rx=%lu audio_tx=%lu",
                             state->valuestring, session_id_.c_str(),
                             static_cast<unsigned long>(raw_incoming_audio_count_),
                             static_cast<unsigned long>(delivered_incoming_audio_count_),
                             static_cast<unsigned long>(outgoing_audio_count_));
                }
            }
            on_incoming_json_(root);
        }
        cJSON_Delete(root);
        last_incoming_time_ = std::chrono::steady_clock::now();
    });

    ESP_LOGI(TAG, "Connecting to endpoint %s", endpoint.c_str());
    std::string broker_address;
    int broker_port = 8883;
    size_t pos = endpoint.find(':');
    if (pos != std::string::npos) {
        broker_address = endpoint.substr(0, pos);
        broker_port = std::stoi(endpoint.substr(pos + 1));
    } else {
        broker_address = endpoint;
    }
    if (!mqtt_->Connect(broker_address, broker_port, client_id, username, password)) {
        const int err = mqtt_->GetLastError();
        ESP_LOGE(TAG, "Failed to connect to endpoint, code=%d", err);
        Board::GetInstance().NotifyMqttTransportFailure(err);
        mqtt_.reset();
        if (report_error) {
            SetError(Lang::Strings::SERVER_NOT_CONNECTED);
        }
        return false;
    }

    Board::GetInstance().NotifyMqttTransportSuccess();
    ESP_LOGI(TAG, "Connected to endpoint");
    return true;
}

bool MqttProtocol::SendText(const std::string& text) {
    if (publish_topic_.empty()) {
        return false;
    }
    if (mqtt_ == nullptr || !mqtt_->IsConnected()) {
        ESP_LOGW(TAG, "Skip publish (MQTT not connected)");
        return false;
    }
    if (!mqtt_->Publish(publish_topic_, text)) {
        ESP_LOGE(TAG, "Failed to publish message (%u bytes)", (unsigned)text.size());
        {
            std::lock_guard<std::mutex> lock(mqtt_mutex_);
            std::lock_guard<std::mutex> channel_lock(channel_mutex_);
            udp_.reset();
            mqtt_.reset();
        }
        esp_timer_stop(reconnect_timer_);
        esp_timer_start_once(reconnect_timer_, MQTT_RECONNECT_FAST_INTERVAL_MS * 1000ULL);
        return false;
    }
    return true;
}

bool MqttProtocol::SendUdpPayloadLocked(const uint8_t* payload, size_t payload_size, uint32_t timestamp) {
    if (udp_ == nullptr) {
        return false;
    }
    if (aes_nonce_.size() < kUdpAudioNonceSize) {
        ESP_LOGE(TAG, "Invalid AES nonce size: %u", (unsigned)aes_nonce_.size());
        return false;
    }

    std::string nonce(aes_nonce_);
    *(uint16_t*)&nonce[2] = htons(payload_size);
    *(uint32_t*)&nonce[8] = htonl(timestamp);
    *(uint32_t*)&nonce[12] = htonl(++local_sequence_);

    std::string encrypted;
    encrypted.resize(kUdpAudioNonceSize + payload_size);
    memcpy(encrypted.data(), nonce.data(), kUdpAudioNonceSize);

    if (payload_size > 0) {
        size_t nc_off = 0;
        uint8_t stream_block[16] = {0};
        if (mbedtls_aes_crypt_ctr(&aes_ctx_, payload_size, &nc_off, (uint8_t*)nonce.c_str(), stream_block,
            payload, (uint8_t*)&encrypted[kUdpAudioNonceSize]) != 0) {
            ESP_LOGE(TAG, "Failed to encrypt audio data");
            return false;
        }
    }

    return udp_->Send(encrypted) > 0;
}

bool MqttProtocol::SendAudio(std::unique_ptr<AudioStreamPacket> packet) {
    std::lock_guard<std::mutex> lock(channel_mutex_);
    if (!SendUdpPayloadLocked(packet->payload.data(), packet->payload.size(), packet->timestamp)) {
        return false;
    }
    ++outgoing_audio_count_;
    if (outgoing_audio_count_ <= 3) {
        ESP_LOGI(TAG, "UDP audio TX: session=%s pkt=%lu seq=%lu bytes=%u",
                 session_id_.c_str(), static_cast<unsigned long>(outgoing_audio_count_),
                 static_cast<unsigned long>(local_sequence_),
                 static_cast<unsigned>(packet->payload.size()));
    }
    return true;
}

bool MqttProtocol::SendUdpHolePunch() {
    if (!SendUdpPayloadLocked(kUdpPrimingOpusSilence, sizeof(kUdpPrimingOpusSilence), 0)) {
        ESP_LOGW(TAG, "Failed to send UDP Opus priming packet");
        return false;
    }
    ESP_LOGI(TAG, "UDP Opus prime sent: session=%s seq=%lu bytes=%u duration=%d ms",
             session_id_.c_str(), static_cast<unsigned long>(local_sequence_),
             static_cast<unsigned>(sizeof(kUdpPrimingOpusSilence)), OPUS_FRAME_DURATION_MS);
    return true;
}

void MqttProtocol::ResetIncomingAudioStream()
{
    std::lock_guard<std::mutex> lock(channel_mutex_);
    CancelPendingAudio();
    incoming_audio_log_count_ = 0;
    old_sequence_log_count_ = 0;
}

void MqttProtocol::CloseAudioChannel(bool send_goodbye) {
    {
        std::lock_guard<std::mutex> lock(channel_mutex_);
        ++audio_channel_generation_;
        CancelPendingAudio();
        udp_.reset();
    }

    ESP_LOGI(TAG, "Closing audio channel, send_goodbye: %d", send_goodbye);

    // Only send goodbye when client initiates the close
    // Don't send if server already sent goodbye (to avoid ping-pong)
    if (send_goodbye) {
        std::string message = "{";
        message += "\"session_id\":\"" + session_id_ + "\",";
        message += "\"type\":\"goodbye\"";
        message += "}";
        SendText(message);
    }

    if (on_audio_channel_closed_ != nullptr) {
        on_audio_channel_closed_();
    }
}

bool MqttProtocol::OpenAudioChannel() {
    ++audio_channel_generation_;
    /* Cellular MQTT hello is lossy (truncated URC / AT contention). Retry a few
     * times before surfacing SERVER_TIMEOUT to the UI. */
    constexpr int kMaxHelloAttempts = 3;
    constexpr int kHelloWaitMs = 8000;
    constexpr int kRetryDelayMs = 400;
    constexpr int kReconnectWaitMs = 1500;
    bool got_hello = false;

    for (int attempt = 1; attempt <= kMaxHelloAttempts; ++attempt) {
        /* Cancel any pending idle reconnect so we don't race with the timer. */
        esp_timer_stop(reconnect_timer_);

        if (mqtt_ == nullptr || !mqtt_->IsConnected()) {
            ESP_LOGI(TAG, "MQTT is not connected, try to connect now (attempt %d/%d)",
                     attempt, kMaxHelloAttempts);
            if (!StartMqttClient(attempt == kMaxHelloAttempts)) {
                if (attempt < kMaxHelloAttempts) {
                    vTaskDelay(pdMS_TO_TICKS(kReconnectWaitMs));
                    continue;
                }
                return false;
            }
        }

        error_occurred_ = false;
        session_id_ = "";
        xEventGroupClearBits(event_group_handle_, MQTT_PROTOCOL_SERVER_HELLO_EVENT);

        auto message = GetHelloMessage();
        if (!SendText(message)) {
            ESP_LOGW(TAG, "Send hello failed (attempt %d/%d)", attempt, kMaxHelloAttempts);
            /* Publish failed often means a zombie TCP — drop client and retry fresh. */
            {
                std::lock_guard<std::mutex> lock(mqtt_mutex_);
                std::lock_guard<std::mutex> channel_lock(channel_mutex_);
                udp_.reset();
                mqtt_.reset();
            }
            if (attempt < kMaxHelloAttempts) {
                vTaskDelay(pdMS_TO_TICKS(kReconnectWaitMs));
                continue;
            }
            return false;
        }

        EventBits_t bits = xEventGroupWaitBits(event_group_handle_, MQTT_PROTOCOL_SERVER_HELLO_EVENT,
                                               pdTRUE, pdFALSE, pdMS_TO_TICKS(kHelloWaitMs));
        if (bits & MQTT_PROTOCOL_SERVER_HELLO_EVENT) {
            got_hello = true;
            break;
        }
        ESP_LOGW(TAG, "Failed to receive server hello (attempt %d/%d)", attempt, kMaxHelloAttempts);
        /* Stale broker session: force reconnect before next hello. */
        {
            std::lock_guard<std::mutex> lock(mqtt_mutex_);
            std::lock_guard<std::mutex> channel_lock(channel_mutex_);
            udp_.reset();
            mqtt_.reset();
        }
        if (attempt < kMaxHelloAttempts) {
            vTaskDelay(pdMS_TO_TICKS(kRetryDelayMs));
        }
    }

    if (!got_hello) {
        ESP_LOGE(TAG, "Failed to receive server hello");
        SetError(Lang::Strings::SERVER_TIMEOUT);
        return false;
    }

    std::unique_lock<std::mutex> lock(channel_mutex_);
    auto network = Board::GetInstance().GetNetwork();
    udp_ = network->CreateUdp(2);
    const uint32_t channel_generation = audio_channel_generation_.load();
    udp_->OnMessage([this, channel_generation](const std::string& data) {
        std::lock_guard<std::mutex> lock(channel_mutex_);
        if (channel_generation != audio_channel_generation_.load()) {
            return;
        }
        ++raw_incoming_audio_count_;
        if (raw_incoming_audio_count_ <= 3) {
            ESP_LOGI(TAG, "UDP raw RX: session=%s pkt=%lu bytes=%u",
                     session_id_.c_str(), static_cast<unsigned long>(raw_incoming_audio_count_),
                     static_cast<unsigned>(data.size()));
        }
        /*
         * UDP Encrypted OPUS Packet Format:
         * |type 1u|flags 1u|payload_len 2u|ssrc 4u|timestamp 4u|sequence 4u|
         * |payload payload_len|
         */
        if (data.size() < kUdpAudioNonceSize) {
            ESP_LOGE(TAG, "Invalid audio packet size: %u", data.size());
            return;
        }
        if (data[0] != 0x01) {
            ESP_LOGE(TAG, "Invalid audio packet type: %x", data[0]);
            return;
        }
        const uint16_t payload_len = ntohs(*(uint16_t*)&data[2]);
        if (payload_len < kUdpAudioMinOpusBytes ||
            payload_len > kUdpAudioMaxOpusBytes ||
            data.size() != kUdpAudioNonceSize + payload_len) {
            ESP_LOGW(TAG, "Drop invalid UDP audio packet: size=%u payload_len=%u",
                     (unsigned)data.size(),
                     (unsigned)payload_len);
            return;
        }
        uint32_t timestamp = ntohl(*(uint32_t*)&data[8]);
        uint32_t sequence = ntohl(*(uint32_t*)&data[12]);
        if (sequence <= remote_sequence_) {
            old_sequence_log_count_++;
            if (old_sequence_log_count_ <= 3 || (old_sequence_log_count_ % kUdpAudioOldSequenceLogEvery) == 0) {
                ESP_LOGW(TAG, "Received audio packet with old sequence: seq=%lu delivered=%lu count=%lu",
                         sequence,
                         remote_sequence_,
                         old_sequence_log_count_);
            }
            return;
        }
        const uint32_t expected_sequence = remote_sequence_ + 1;
        /* Former early resync (CancelPendingAudio + jump) on gap>=12 dropped
         * in-flight reorder packets during songs and caused audible stutter.
         * Only reject absurd jumps; let the reorder buffer heal normal gaps. */
        if (remote_sequence_ > 0 && sequence > remote_sequence_ + kUdpAudioMaxSequenceJump) {
            ESP_LOGW(TAG, "Drop implausible UDP audio sequence jump: seq=%lu expected=%lu",
                     sequence,
                     expected_sequence);
            return;
        }

        size_t decrypted_size = payload_len;
        size_t nc_off = 0;
        uint8_t stream_block[16] = {0};
        auto nonce = (uint8_t*)data.data();
        auto encrypted = (uint8_t*)data.data() + kUdpAudioNonceSize;
        auto packet = std::make_unique<AudioStreamPacket>();
        packet->sample_rate = server_sample_rate_;
        packet->frame_duration = server_frame_duration_;
        packet->timestamp = timestamp;
        packet->sequence = sequence;
        packet->payload.resize(decrypted_size);
        int ret = mbedtls_aes_crypt_ctr(&aes_ctx_, decrypted_size, &nc_off, nonce, stream_block, encrypted, (uint8_t*)packet->payload.data());
        if (ret != 0) {
            ESP_LOGE(TAG, "Failed to decrypt audio data, ret: %d", ret);
            return;
        }

        QueueIncomingAudio(std::move(packet));
    });

    if (!udp_->Connect(udp_server_, udp_port_)) {
        ESP_LOGE(TAG, "Failed to connect UDP audio channel to %s:%d", udp_server_.c_str(), udp_port_);
        auto failed_udp = std::move(udp_);
        ++audio_channel_generation_;
        CancelPendingAudio();
        lock.unlock();
        failed_udp.reset();
        SetError(Lang::Strings::SERVER_TIMEOUT);
        return false;
    }

    // Prime the return path before wake-word detect or remote-wake catch-up
    // TTS can start. This also works when wake-word PCM upload is disabled.
    if (!SendUdpHolePunch()) {
        auto failed_udp = std::move(udp_);
        ++audio_channel_generation_;
        CancelPendingAudio();
        lock.unlock();
        // Disconnect waits for the receive task, which can need channel_mutex_.
        failed_udp.reset();
        SetError(Lang::Strings::SERVER_TIMEOUT);
        return false;
    }

    if (on_audio_channel_opened_ != nullptr) {
        on_audio_channel_opened_();
    }
    return true;
}

void MqttProtocol::DeliverIncomingAudio(std::unique_ptr<AudioStreamPacket> packet, uint32_t sequence)
{
    if (packet == nullptr) {
        return;
    }

    incoming_audio_log_count_++;
    ++delivered_incoming_audio_count_;
    if (incoming_audio_log_count_ <= 3) {
        ESP_LOGI(TAG, "UDP audio RX: session=%s pkt=%lu seq=%lu bytes=%u gap=%d",
                 session_id_.c_str(), static_cast<unsigned long>(incoming_audio_log_count_),
                 static_cast<unsigned long>(sequence),
                 static_cast<unsigned>(packet->payload.size()), packet->sequence_gap ? 1 : 0);
    }
    if (on_incoming_audio_ != nullptr) {
        on_incoming_audio_(std::move(packet));
    }
    remote_sequence_ = sequence;
    last_incoming_time_ = std::chrono::steady_clock::now();
}

void MqttProtocol::QueueIncomingAudio(std::unique_ptr<AudioStreamPacket> packet)
{
    if (packet == nullptr) {
        return;
    }

    if (packet->sequence == remote_sequence_ + 1 && pending_audio_packets_.empty()) {
        const uint32_t sequence = packet->sequence;
        DeliverIncomingAudio(std::move(packet), sequence);
        return;
    }

    for (const auto& pending : pending_audio_packets_) {
        if (pending != nullptr && pending->sequence == packet->sequence) {
            ESP_LOGW(TAG, "Drop duplicate UDP audio packet while reordering: seq=%lu",
                     static_cast<unsigned long>(packet->sequence));
            return;
        }
    }
    const uint32_t sequence = packet->sequence;
    const uint32_t expected = remote_sequence_ + 1;
    pending_audio_packets_.push_back(std::move(packet));
    std::sort(pending_audio_packets_.begin(), pending_audio_packets_.end(),
              [](const std::unique_ptr<AudioStreamPacket>& a, const std::unique_ptr<AudioStreamPacket>& b) {
                  if (a == nullptr || b == nullptr) {
                      return b != nullptr;
                  }
                  return a->sequence < b->sequence;
              });

    FlushPendingAudio(false);
    if (pending_audio_packets_.empty()) {
        StopAudioReorderTimerLocked();
        return;
    }

    if (pending_audio_packets_.size() >= kUdpAudioReorderMaxPackets) {
        ESP_LOGW(TAG, "UDP reorder buffer full, force flush: pending=%u expected=%lu",
                 static_cast<unsigned>(pending_audio_packets_.size()),
                 static_cast<unsigned long>(remote_sequence_ + 1));
        FlushPendingAudio(true);
        if (!pending_audio_packets_.empty()) {
            ArmAudioReorderTimerLocked();
        }
        return;
    }

    const bool armed_now = !audio_reorder_timer_active_;
    ArmAudioReorderTimerLocked();
    static uint32_t reorder_log_count = 0;
    reorder_log_count++;
    if (reorder_log_count <= 3 ||
        (reorder_log_count % kUdpAudioReorderLogEvery) == 0 ||
        pending_audio_packets_.size() >= kUdpAudioReorderMaxPackets / 2) {
        ESP_LOGW(TAG, "Delay UDP audio for reorder: seq=%lu expected=%lu pending=%u wait=%lu us%s count=%lu",
                 static_cast<unsigned long>(sequence),
                 static_cast<unsigned long>(expected),
                 static_cast<unsigned>(pending_audio_packets_.size()),
                 static_cast<unsigned long>(kUdpAudioReorderWaitUs),
                 armed_now ? "" : " (armed)",
                 static_cast<unsigned long>(reorder_log_count));
    }
}

void MqttProtocol::FlushPendingAudio(bool force_one)
{
    while (!pending_audio_packets_.empty()) {
        auto& front = pending_audio_packets_.front();
        if (front == nullptr) {
            pending_audio_packets_.pop_front();
            continue;
        }
        if (front->sequence <= remote_sequence_) {
            ESP_LOGW(TAG, "Drop stale UDP audio packet from reorder buffer: seq=%lu delivered=%lu",
                     static_cast<unsigned long>(front->sequence),
                     static_cast<unsigned long>(remote_sequence_));
            pending_audio_packets_.pop_front();
            continue;
        }

        const uint32_t expected = remote_sequence_ + 1;
        if (front->sequence != expected) {
            if (!force_one) {
                break;
            }
            front->sequence_gap = remote_sequence_ > 0;
            front->sequence_gap_count = front->sequence > expected ? front->sequence - expected : 0;
            front->sequence_huge_gap = front->sequence_gap_count >= kUdpAudioHugeSequenceGap;
            ESP_LOGW(TAG, "Flush UDP audio after reorder wait: seq=%lu expected=%lu missing=%lu pending=%u",
                     static_cast<unsigned long>(front->sequence),
                     static_cast<unsigned long>(expected),
                     static_cast<unsigned long>(front->sequence_gap_count),
                     static_cast<unsigned>(pending_audio_packets_.size()));
        }

        auto packet = std::move(front);
        pending_audio_packets_.pop_front();
        const uint32_t sequence = packet->sequence;
        DeliverIncomingAudio(std::move(packet), sequence);
    }

    if (pending_audio_packets_.empty()) {
        StopAudioReorderTimerLocked();
    }
}

void MqttProtocol::CancelPendingAudio()
{
    StopAudioReorderTimerLocked();
    pending_audio_packets_.clear();
}

void MqttProtocol::ArmAudioReorderTimerLocked()
{
    if (audio_reorder_timer_ == nullptr || audio_reorder_timer_active_) {
        return;
    }
    esp_timer_start_once(audio_reorder_timer_, kUdpAudioReorderWaitUs);
    audio_reorder_timer_active_ = true;
}

void MqttProtocol::StopAudioReorderTimerLocked()
{
    if (audio_reorder_timer_ == nullptr) {
        audio_reorder_timer_active_ = false;
        return;
    }
    if (audio_reorder_timer_active_) {
        esp_timer_stop(audio_reorder_timer_);
    }
    audio_reorder_timer_active_ = false;
}

std::string MqttProtocol::GetHelloMessage() {
    // 发送 hello 消息申请 UDP 通道
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "hello");
    cJSON_AddNumberToObject(root, "version", 3);
    cJSON_AddStringToObject(root, "transport", "udp");
    cJSON* features = cJSON_CreateObject();
#if CONFIG_USE_SERVER_AEC
    cJSON_AddBoolToObject(features, "aec", true);
#endif
    cJSON_AddBoolToObject(features, "mcp", true);
    cJSON_AddItemToObject(root, "features", features);
    cJSON* audio_params = cJSON_CreateObject();
    cJSON_AddStringToObject(audio_params, "format", "opus");
    cJSON_AddNumberToObject(audio_params, "sample_rate", 16000);
    cJSON_AddNumberToObject(audio_params, "channels", 1);
    cJSON_AddNumberToObject(audio_params, "frame_duration", OPUS_FRAME_DURATION_MS);
    cJSON_AddItemToObject(root, "audio_params", audio_params);
    auto json_str = cJSON_PrintUnformatted(root);
    std::string message(json_str);
    cJSON_free(json_str);
    cJSON_Delete(root);
    return message;
}

void MqttProtocol::ParseServerHello(const cJSON* root) {
    auto transport = cJSON_GetObjectItem(root, "transport");
    if (transport == nullptr || strcmp(transport->valuestring, "udp") != 0) {
        ESP_LOGE(TAG, "Unsupported transport: %s", transport->valuestring);
        return;
    }

    auto session_id = cJSON_GetObjectItem(root, "session_id");
    if (cJSON_IsString(session_id)) {
        session_id_ = session_id->valuestring;
        ESP_LOGI(TAG, "Session ID: %s", session_id_.c_str());
    }

    // Get sample rate from hello message
    auto audio_params = cJSON_GetObjectItem(root, "audio_params");
    if (cJSON_IsObject(audio_params)) {
        auto sample_rate = cJSON_GetObjectItem(audio_params, "sample_rate");
        if (cJSON_IsNumber(sample_rate)) {
            server_sample_rate_ = sample_rate->valueint;
        }
        auto frame_duration = cJSON_GetObjectItem(audio_params, "frame_duration");
        if (cJSON_IsNumber(frame_duration)) {
            server_frame_duration_ = frame_duration->valueint;
        }
    }

    auto udp = cJSON_GetObjectItem(root, "udp");
    if (!cJSON_IsObject(udp)) {
        ESP_LOGE(TAG, "UDP is not specified");
        return;
    }
    udp_server_ = cJSON_GetObjectItem(udp, "server")->valuestring;
    udp_port_ = cJSON_GetObjectItem(udp, "port")->valueint;
    auto key = cJSON_GetObjectItem(udp, "key")->valuestring;
    auto nonce = cJSON_GetObjectItem(udp, "nonce")->valuestring;

    // auto encryption = cJSON_GetObjectItem(udp, "encryption")->valuestring;
    // ESP_LOGI(TAG, "UDP server: %s, port: %d, encryption: %s", udp_server_.c_str(), udp_port_, encryption);
    aes_nonce_ = DecodeHexString(nonce);
    mbedtls_aes_init(&aes_ctx_);
    mbedtls_aes_setkey_enc(&aes_ctx_, (const unsigned char*)DecodeHexString(key).c_str(), 128);
    local_sequence_ = 0;
    remote_sequence_ = 0;
    incoming_audio_log_count_ = 0;
    old_sequence_log_count_ = 0;
    {
        std::lock_guard<std::mutex> lock(channel_mutex_);
        raw_incoming_audio_count_ = 0;
        delivered_incoming_audio_count_ = 0;
        outgoing_audio_count_ = 0;
        CancelPendingAudio();
    }
    xEventGroupSetBits(event_group_handle_, MQTT_PROTOCOL_SERVER_HELLO_EVENT);
}

static const char hex_chars[] = "0123456789ABCDEF";
// 辅助函数，将单个十六进制字符转换为对应的数值
static inline uint8_t CharToHex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return 0;  // 对于无效输入，返回0
}

std::string MqttProtocol::DecodeHexString(const std::string& hex_string) {
    std::string decoded;
    decoded.reserve(hex_string.size() / 2);
    for (size_t i = 0; i < hex_string.size(); i += 2) {
        char byte = (CharToHex(hex_string[i]) << 4) | CharToHex(hex_string[i + 1]);
        decoded.push_back(byte);
    }
    return decoded;
}

bool MqttProtocol::IsAudioChannelOpened() const {
    return udp_ != nullptr && !error_occurred_ && !IsTimeout();
}
