#include "base_uart.h"
#include "config.h"

#include <cinttypes>
#include <driver/uart.h>
#include <esp_log.h>

static const char* TAG = "BaseUart";

// EchoEar 底座协议（与 echo_base_control 一致）
#define FRAME_HEADER_1 0xAA
#define FRAME_HEADER_2 0x55
#define ECHO_BASE_CMD_SET_ACTION 0x02
#define ECHO_BASE_CMD_SET_ACTION_LOOK_AROUND 0x0002

static bool s_initialized = false;

static esp_err_t send_command_frame(uint8_t cmd, uint16_t data)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    const uint8_t data_high = (data >> 8) & 0xFF;
    const uint8_t data_low = data & 0xFF;
    constexpr uint8_t length = 3;

    uint8_t frame[8];
    frame[0] = FRAME_HEADER_1;
    frame[1] = FRAME_HEADER_2;
    frame[2] = 0x00;
    frame[3] = length;
    frame[4] = cmd;
    frame[5] = data_high;
    frame[6] = data_low;
    frame[7] = static_cast<uint8_t>(cmd + data_high + data_low);

    ESP_LOGI(TAG, "TX %02X %02X %02X %02X %02X %02X %02X %02X",
             frame[0], frame[1], frame[2], frame[3], frame[4], frame[5], frame[6], frame[7]);

    const int written = uart_write_bytes(UART_NUM_1, frame, sizeof(frame));
    if (written != static_cast<int>(sizeof(frame))) {
        ESP_LOGE(TAG, "uart_write_bytes failed: %d", written);
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t base_uart_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    constexpr uint32_t kBaudRate = 115200;
    constexpr int kRxBuf = 256;
    constexpr int kTxBuf = 256;

    uart_config_t uart_config = {
        .baud_rate = static_cast<int>(kBaudRate),
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    esp_err_t ret = uart_driver_install(UART_NUM_1, kRxBuf * 2, kTxBuf * 2, 0, nullptr, 0);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "uart_driver_install failed: %s", esp_err_to_name(ret));
        return ret;
    }

    ret = uart_param_config(UART_NUM_1, &uart_config);
    if (ret != ESP_OK) {
        uart_driver_delete(UART_NUM_1);
        return ret;
    }

    ret = uart_set_pin(UART_NUM_1, UART1_TX, UART1_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (ret != ESP_OK) {
        uart_driver_delete(UART_NUM_1);
        return ret;
    }

    s_initialized = true;
    ESP_LOGI(TAG, "Base UART ready: UART1 TX=GPIO%d RX=GPIO%d baud=%" PRIu32,
             UART1_TX, UART1_RX, kBaudRate);
    return ESP_OK;
}

esp_err_t base_uart_send_test_action(void)
{
    ESP_LOGI(TAG, "Send test action LOOK_AROUND (0x%04X)", ECHO_BASE_CMD_SET_ACTION_LOOK_AROUND);
    return send_command_frame(ECHO_BASE_CMD_SET_ACTION, ECHO_BASE_CMD_SET_ACTION_LOOK_AROUND);
}
