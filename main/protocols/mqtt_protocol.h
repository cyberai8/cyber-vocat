#ifndef MQTT_PROTOCOL_H
#define MQTT_PROTOCOL_H


#include "protocol.h"
#include <mqtt.h>
#include <udp.h>
#include <cJSON.h>
#include <mbedtls/aes.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <esp_timer.h>

#include <functional>
#include <string>
#include <map>
#include <mutex>
#include <memory>
#include <atomic>
#include <deque>

#define MQTT_PING_INTERVAL_SECONDS 90
/* Idle reconnect: keep short so wake-word isn't stuck in a 60s black hole. */
#define MQTT_RECONNECT_INTERVAL_MS 8000
#define MQTT_RECONNECT_FAST_INTERVAL_MS 3000
/* Default keepalive; NVS mqtt/keepalive overrides. Shorter than 240s to survive NAT. */
#define MQTT_KEEPALIVE_DEFAULT_SECONDS 60

#define MQTT_PROTOCOL_SERVER_HELLO_EVENT (1 << 0)

class MqttProtocol : public Protocol {
public:
    MqttProtocol();
    ~MqttProtocol();

    bool Start() override;
    bool SendAudio(std::unique_ptr<AudioStreamPacket> packet) override;
    void ResetIncomingAudioStream() override;
    bool OpenAudioChannel() override;
    void CloseAudioChannel(bool send_goodbye = true) override;
    bool IsAudioChannelOpened() const override;

private:
    // Alive flag for safe scheduled callbacks - set to false in destructor
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    
    EventGroupHandle_t event_group_handle_;

    std::string publish_topic_;

    std::mutex channel_mutex_;
    std::mutex mqtt_mutex_;
    std::unique_ptr<Mqtt> mqtt_;
    std::unique_ptr<Udp> udp_;
    mbedtls_aes_context aes_ctx_;
    std::string aes_nonce_;
    std::string udp_server_;
    int udp_port_;
    uint32_t local_sequence_;
    uint32_t remote_sequence_;
    uint32_t incoming_audio_log_count_ = 0;
    uint32_t raw_incoming_audio_count_ = 0;
    uint32_t delivered_incoming_audio_count_ = 0;
    uint32_t outgoing_audio_count_ = 0;
    uint32_t old_sequence_log_count_ = 0;
    esp_timer_handle_t audio_reorder_timer_ = nullptr;
    bool audio_reorder_timer_active_ = false;
    std::deque<std::unique_ptr<AudioStreamPacket>> pending_audio_packets_;
    esp_timer_handle_t reconnect_timer_;
    std::atomic<uint32_t> audio_channel_generation_{0};

    bool StartMqttClient(bool report_error=false);
    void ParseServerHello(const cJSON* root);
    std::string DecodeHexString(const std::string& hex_string);
    void DeliverIncomingAudio(std::unique_ptr<AudioStreamPacket> packet, uint32_t sequence);
    void QueueIncomingAudio(std::unique_ptr<AudioStreamPacket> packet);
    void FlushPendingAudio(bool force_one);
    void CancelPendingAudio();
    void ArmAudioReorderTimerLocked();
    void StopAudioReorderTimerLocked();

    bool SendText(const std::string& text) override;
    // Encrypt+send one UDP payload. Caller must hold channel_mutex_ and have a valid udp_.
    bool SendUdpPayloadLocked(const uint8_t* payload, size_t payload_size, uint32_t timestamp);
    // Prime the UDP route with valid Opus silence. Caller must hold channel_mutex_.
    bool SendUdpHolePunch();
    std::string GetHelloMessage();
};


#endif // MQTT_PROTOCOL_H
