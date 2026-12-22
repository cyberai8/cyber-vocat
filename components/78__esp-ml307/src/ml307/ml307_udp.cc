#include "ml307_udp.h"

#include <esp_log.h>
#include <algorithm>

#define TAG "Ml307Udp"

namespace {
constexpr uint32_t kUdpSendTimeoutMinMs = 1000;
constexpr uint32_t kUdpSendTimeoutMaxMs = 3000;
constexpr uint32_t kUdpSendTimeoutSlackMs = 800;
}

Ml307Udp::Ml307Udp(std::shared_ptr<AtUart> at_uart, int udp_id) : at_uart_(at_uart), udp_id_(udp_id) {
    event_group_handle_ = xEventGroupCreate();
    local_port_ = 0;

    urc_callback_it_ = at_uart_->RegisterUrcCallback([this](const std::string& command, const std::vector<AtArgumentValue>& arguments) {
        if (command == "MIPOPEN" && arguments.size() == 2) {
            if (arguments[0].int_value == udp_id_) {
                connected_ = arguments[1].int_value == 0;
                if (connected_) {
                    instance_active_ = true;
                    xEventGroupClearBits(event_group_handle_, ML307_UDP_DISCONNECTED | ML307_UDP_ERROR);
                    xEventGroupSetBits(event_group_handle_, ML307_UDP_CONNECTED);
                } else {
                    last_error_ = arguments[1].int_value;  // Store error code from MIPOPEN response
                    xEventGroupSetBits(event_group_handle_, ML307_UDP_ERROR);
                }
            }
        } else if (command == "MIPCLOSE" && arguments.size() == 1) {
            if (arguments[0].int_value == udp_id_) {
                instance_active_ = false;
                xEventGroupSetBits(event_group_handle_, ML307_UDP_DISCONNECTED);
            }
        } else if (command == "MIPSEND" && arguments.size() == 2) {
            if (arguments[0].int_value == udp_id_) {
                xEventGroupSetBits(event_group_handle_, ML307_UDP_SEND_COMPLETE);
            }
        } else if (command == "MIPURC" && arguments.size() == 4) {
            if (arguments[1].int_value == udp_id_) {
                if (arguments[0].string_value == "rudp") {
                    if (connected_ && message_callback_) {
                        message_callback_(at_uart_->DecodeHex(arguments[3].string_value));
                    }
                } else if (arguments[0].string_value == "disconn") {
                    connected_ = false;
                    instance_active_ = false;
                    xEventGroupSetBits(event_group_handle_, ML307_UDP_DISCONNECTED);
                } else {
                    ESP_LOGE(TAG, "Unknown MIPURC command: %s", arguments[0].string_value.c_str());
                }
            }
        } else if (command == "MIPSTATE" && arguments.size() == 5) {
            if (arguments[0].int_value == udp_id_) {
                connected_ = arguments[4].string_value == "CONNECTED";
                instance_active_ = arguments[4].string_value != "INITIAL";
                xEventGroupSetBits(event_group_handle_, ML307_UDP_INITIALIZED);
            }
        } else if (command == "FIFO_OVERFLOW") {
            xEventGroupSetBits(event_group_handle_, ML307_UDP_ERROR);
            Disconnect();
        }
    });
}

Ml307Udp::~Ml307Udp() {
    Disconnect();
    at_uart_->UnregisterUrcCallback(urc_callback_it_);
    if (event_group_handle_) {
        vEventGroupDelete(event_group_handle_);
    }
}

bool Ml307Udp::Connect(const std::string& host, int port, int local_port) {
    local_port_ = local_port;
    return Connect(host, port);
}

bool Ml307Udp::Connect(const std::string& host, int port) {
    // Clear bits
    xEventGroupClearBits(event_group_handle_, ML307_UDP_CONNECTED | ML307_UDP_DISCONNECTED | ML307_UDP_ERROR);

    // 检查这个 id 是否已经连接
    std::string command = "AT+MIPSTATE=" + std::to_string(udp_id_);
    at_uart_->SendCommand(command);
    auto bits = xEventGroupWaitBits(event_group_handle_, ML307_UDP_INITIALIZED, pdTRUE, pdFALSE, pdMS_TO_TICKS(UDP_CONNECT_TIMEOUT_MS));
    if (!(bits & ML307_UDP_INITIALIZED)) {
        ESP_LOGE(TAG, "Failed to initialize TCP connection");
        return false;
    }

    // 断开之前的连接
    if (instance_active_) {
        command = "AT+MIPCLOSE=" + std::to_string(udp_id_);
        if (at_uart_->SendCommand(command)) {
            // 等待断开完成
            xEventGroupWaitBits(event_group_handle_, ML307_UDP_DISCONNECTED, pdTRUE, pdFALSE, pdMS_TO_TICKS(UDP_CONNECT_TIMEOUT_MS));
        }
    }

    // Send binary receive HEX
    command = "AT+MIPCFG=\"encoding\"," + std::to_string(udp_id_) + ",0,1";
    if (!at_uart_->SendCommand(command)) {
        ESP_LOGE(TAG, "Failed to set HEX encoding");
        return false;
    }
    command = "AT+MIPCFG=\"ssl\"," + std::to_string(udp_id_) + ",0,0";
    if (!at_uart_->SendCommand(command)) {
        ESP_LOGE(TAG, "Failed to set SSL configuration");
        return false;
    }

    // 打开 UDP 连接
    if (local_port_ == 0) {
        command = "AT+MIPOPEN=" + std::to_string(udp_id_) + ",\"UDP\",\"" + host + "\"," + std::to_string(port) + ",,0";
    } else {
        command = "AT+MIPOPEN=" + std::to_string(udp_id_) + ",\"UDP\",\"" + host + "\"," + std::to_string(port) + ","
         + std::to_string(local_port_) + ",0";
    }
    if (!at_uart_->SendCommand(command)) {
        last_error_ = at_uart_->GetCmeErrorCode();
        ESP_LOGE(TAG, "Failed to open UDP connection");
        return false;
    }

    // 等待连接完成
    bits = xEventGroupWaitBits(event_group_handle_, ML307_UDP_CONNECTED | ML307_UDP_ERROR, pdTRUE, pdFALSE, UDP_CONNECT_TIMEOUT_MS / portTICK_PERIOD_MS);
    if (bits & ML307_UDP_ERROR) {
        ESP_LOGE(TAG, "Failed to connect to %s:%d", host.c_str(), port);
        return false;
    }
    return true;
}


void Ml307Udp::Disconnect() {
    if (!instance_active_) {
        return;
    }

    at_uart_->SendCommand("AT+MIPCLOSE=" + std::to_string(udp_id_));
    connected_ = false;
}

int Ml307Udp::Send(const std::string& data) {
    if (!connected_) {
        ESP_LOGE(TAG, "Not connected");
        return -1;
    }

    /*
     * AT+MIPSEND shares UART with MQTT. A fixed 300ms timeout is too tight under
     * 4G load (especially right after TTS when listening uplink resumes), which
     * caused permanent "Failed to send data chunk" loops. Scale with baud+size.
     */
    std::string command = "AT+MIPSEND=" + std::to_string(udp_id_) + "," + std::to_string(data.size());
    int baud = at_uart_->GetBaudRate();
    if (baud <= 0) {
        baud = 115200;
    }
    const size_t bytes_to_tx = command.size() + 2 + data.size();
    uint32_t tx_time_ms =
        static_cast<uint32_t>((bytes_to_tx * 10ULL * 1000ULL) / static_cast<uint32_t>(baud));
    uint32_t timeout_ms = tx_time_ms + kUdpSendTimeoutSlackMs;
    timeout_ms = std::max(timeout_ms, kUdpSendTimeoutMinMs);
    timeout_ms = std::min(timeout_ms, kUdpSendTimeoutMaxMs);

    if (!at_uart_->SendCommandWithData(command, timeout_ms, true, data.data(), data.size())) {
        ESP_LOGE(TAG, "Failed to send data chunk (timeout=%u ms len=%u)",
                 static_cast<unsigned>(timeout_ms), static_cast<unsigned>(data.size()));
        return -1;
    }
    return static_cast<int>(data.size());
}

int Ml307Udp::GetLastError() {
    return last_error_;
}
