/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "driver/uart.h"
#include "driver/rmt_rx.h"
#include "driver/rmt_tx.h"
#include "driver/rmt_encoder.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/portmacro.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "echo_base_control.h"

// ============================================================================
// Macros
// ============================================================================

// Frame header
#define FRAME_HEADER_1         0xAA
#define FRAME_HEADER_2         0x55

// Frame size definitions
#define FRAME_HEADER_SIZE      2
#define FRAME_LENGTH_SIZE      2
#define FRAME_CMD_SIZE         1
#define FRAME_CHECKSUM_SIZE     1
#define FRAME_MIN_SIZE         (FRAME_HEADER_SIZE + FRAME_LENGTH_SIZE + FRAME_CMD_SIZE + FRAME_CHECKSUM_SIZE)
#define FRAME_MAX_SIZE         256

// Task configuration
#define UART_TASK_STACK_SIZE   4096
#define SOFT_UART_RX_QUEUE_LEN 256
#define RMT_UART_RESOLUTION_HZ 10000000UL
#define RMT_UART_RX_SYMBOLS    128
#define RMT_UART_DEBUG_INTERVAL_MS 2000

// ============================================================================
// Type Definitions
// ============================================================================

typedef struct {
    uart_port_t uart_num;
    gpio_num_t tx_pin;
    gpio_num_t rx_pin;
    uint32_t baud_rate;
    bool software_uart;
    QueueHandle_t uart_queue;
    QueueHandle_t soft_rx_queue;
    QueueHandle_t rmt_rx_queue;
    TaskHandle_t uart_task_handle;
    uint32_t rx_buffer_size;
    echo_base_control_cmd_callback_t cmd_cb;
    void *user_ctx;
    rmt_channel_handle_t rmt_tx_channel;
    rmt_channel_handle_t rmt_rx_channel;
    rmt_encoder_handle_t rmt_copy_encoder;
    rmt_symbol_word_t *rmt_rx_symbols;
    bool rmt_uart;
} echo_base_control_ctx_t;

// ============================================================================
// Function Declarations
// ============================================================================

static esp_err_t echo_base_control_send_command_frame(uint8_t cmd, uint16_t data);
static esp_err_t echo_base_control_soft_uart_init(echo_base_control_ctx_t *ctx);
static esp_err_t echo_base_control_rmt_uart_init(echo_base_control_ctx_t *ctx);
static void echo_base_control_rmt_uart_write(echo_base_control_ctx_t *ctx, const uint8_t *data, size_t len);
static void echo_base_control_rmt_uart_receive_task(void *pvParameters);
static bool echo_base_control_rmt_rx_done_callback(rmt_channel_handle_t channel, const rmt_rx_done_event_data_t *edata, void *user_data);
static int echo_base_control_rmt_decode_symbols(echo_base_control_ctx_t *ctx, const rmt_symbol_word_t *symbols, size_t symbol_num, uint8_t *out, size_t out_size);
#if 0
static void echo_base_control_rmt_log_decoded(const uint8_t *data, int len, size_t symbol_num);
#endif
static void echo_base_control_soft_uart_write(echo_base_control_ctx_t *ctx, const uint8_t *data, size_t len);
static void echo_base_control_soft_uart_receive_task(void *pvParameters);
static void echo_base_control_soft_uart_rx_isr(void *arg);
static inline void echo_base_control_soft_uart_delay_us(uint64_t *accum_us, uint32_t baud_rate, uint32_t delta_us);
static void echo_base_control_uart_receive_task(void *pvParameters);
static bool echo_base_control_parse_response_frame(uint8_t *frame, int frame_len, uint8_t *cmd, uint8_t **data, int *data_len);
static echo_base_control_ctx_t *echo_base_control_get_ctx(void);
static void echo_base_control_reset_frame_sync(bool *frame_sync, int *frame_index, int *expected_frame_len);
static bool echo_base_control_process_frame_byte(uint8_t byte, uint8_t *frame_buffer, bool *frame_sync, 
                                                  int *frame_index, int *expected_frame_len);
static void echo_base_control_handle_complete_frame(echo_base_control_ctx_t *ctx, uint8_t *frame_buffer, 
                                                     int expected_frame_len, bool *frame_sync, 
                                                     int *frame_index);

// ============================================================================
// Constants
// ============================================================================

static const char *TAG = "EchoBase";
static portMUX_TYPE s_soft_uart_tx_mux = portMUX_INITIALIZER_UNLOCKED;

// ============================================================================
// Global Variables
// ============================================================================

static echo_base_control_ctx_t *s_echo_base_control_ctx = NULL;

static echo_base_control_ctx_t *echo_base_control_get_ctx(void)
{
    return s_echo_base_control_ctx;
}

esp_err_t echo_base_control_init(const echo_base_control_config_t *config)
{
    if (config == NULL) {
        ESP_LOGE(TAG, "Config is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    if (s_echo_base_control_ctx != NULL) {
        ESP_LOGW(TAG, "Echo base control already initialized");
        return ESP_ERR_INVALID_STATE;
    }

    echo_base_control_ctx_t *ctx = (echo_base_control_ctx_t *)calloc(1, sizeof(echo_base_control_ctx_t));
    if (ctx == NULL) {
        ESP_LOGE(TAG, "Failed to allocate context");
        return ESP_ERR_NO_MEM;
    }

    ctx->uart_num = config->uart_num;
    ctx->tx_pin = config->tx_pin;
    ctx->rx_pin = config->rx_pin;
    ctx->baud_rate = config->baud_rate > 0 ? config->baud_rate : 115200;
    ctx->software_uart = config->software_uart;
    ctx->rx_buffer_size = config->rx_buffer_size > 0 ? config->rx_buffer_size : 1024;
    ctx->cmd_cb = config->cmd_cb;
    ctx->user_ctx = config->user_ctx;

    if (ctx->software_uart) {
        esp_err_t ret = echo_base_control_rmt_uart_init(ctx);
        if (ret == ESP_OK) {
            ctx->rmt_uart = true;
        } else {
            ESP_LOGW(TAG, "RMT UART init failed: %s, fallback to GPIO software UART", esp_err_to_name(ret));
            ret = echo_base_control_soft_uart_init(ctx);
        }
        if (ret != ESP_OK) {
            free(ctx);
            return ret;
        }

        ESP_LOGI(TAG, "Echo base control initialized: %s UART, TX=%d, RX=%d, Baud=%" PRIu32,
                 ctx->rmt_uart ? "RMT software" : "GPIO software",
                 config->tx_pin, config->rx_pin, ctx->baud_rate);

        s_echo_base_control_ctx = ctx;
        return ESP_OK;
    }

    uart_config_t uart_config = {
        .baud_rate = ctx->baud_rate,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    esp_err_t ret = uart_driver_install(ctx->uart_num, ctx->rx_buffer_size * 2, ctx->rx_buffer_size * 2, 20, &ctx->uart_queue, 0);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to install UART driver");
        free(ctx);
        return ret;
    }

    ret = uart_param_config(ctx->uart_num, &uart_config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to configure UART parameters");
        uart_driver_delete(ctx->uart_num);
        free(ctx);
        return ret;
    }

    ret = uart_set_pin(ctx->uart_num, config->tx_pin, config->rx_pin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set UART pins");
        uart_driver_delete(ctx->uart_num);
        free(ctx);
        return ret;
    }

    char task_name[16];
    snprintf(task_name, sizeof(task_name), "uart_rx_%d", ctx->uart_num);
    BaseType_t task_ret = xTaskCreate(echo_base_control_uart_receive_task, task_name, UART_TASK_STACK_SIZE, ctx, 10, &ctx->uart_task_handle);
    if (task_ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create UART receive task");
        uart_driver_delete(ctx->uart_num);
        free(ctx);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Echo base control initialized: UART%d, TX=%d, RX=%d, Baud=%" PRIu32,
             ctx->uart_num, config->tx_pin, config->rx_pin, ctx->baud_rate);

    s_echo_base_control_ctx = ctx;

    return ESP_OK;
}

static esp_err_t echo_base_control_send_command_frame(uint8_t cmd, uint16_t data)
{
    echo_base_control_ctx_t *ctx = echo_base_control_get_ctx();
    if (ctx == NULL) {
        ESP_LOGE(TAG, "Echo base control not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t data_high = (data >> 8) & 0xFF;
    uint8_t data_low  = data & 0xFF;
    uint8_t length = 3;

    uint8_t frame[8];
    frame[0] = FRAME_HEADER_1;
    frame[1] = FRAME_HEADER_2;
    frame[2] = 0x00;
    frame[3] = length;
    frame[4] = cmd;
    frame[5] = data_high;
    frame[6] = data_low;
    frame[7] = cmd + data_high + data_low;

    printf("Output: %02X %02X %02X %02X %02X %02X %02X %02X\n", 
           frame[0], frame[1], frame[2], frame[3], frame[4], frame[5], frame[6], frame[7]);
    if (ctx->rmt_uart) {
        echo_base_control_rmt_uart_write(ctx, frame, sizeof(frame));
        if (cmd == ECHO_BASE_CMD_SET_ANGLE || cmd == ECHO_BASE_CMD_SET_ACTION) {
            vTaskDelay(pdMS_TO_TICKS(20));
            echo_base_control_rmt_uart_write(ctx, frame, sizeof(frame));
        }
    } else if (ctx->software_uart) {
        echo_base_control_soft_uart_write(ctx, frame, sizeof(frame));
        if (cmd == ECHO_BASE_CMD_SET_ANGLE || cmd == ECHO_BASE_CMD_SET_ACTION) {
            vTaskDelay(pdMS_TO_TICKS(20));
            echo_base_control_soft_uart_write(ctx, frame, sizeof(frame));
        }
    } else {
        uart_write_bytes(ctx->uart_num, (const char *)frame, sizeof(frame));
    }

    return ESP_OK;
}

esp_err_t echo_base_control_set_angle(int angle)
{
    ESP_LOGI(TAG, "Set echo base angle: %d", angle);
    return echo_base_control_send_command_frame(ECHO_BASE_CMD_SET_ANGLE, angle);
}

esp_err_t echo_base_control_set_action(int action)
{
    ESP_LOGI(TAG, "Set echo base action: %d", action);
    return echo_base_control_send_command_frame(ECHO_BASE_CMD_SET_ACTION, action);
}

esp_err_t echo_base_control_set_calibrate(void)
{
    ESP_LOGI(TAG, "Set echo base calibrate");
    return echo_base_control_send_command_frame(ECHO_BASE_CMD_SET_CALIBRATE, 0x10);
}

static bool echo_base_control_parse_response_frame(uint8_t *frame, int frame_len, uint8_t *cmd, uint8_t **data, int *data_len)
{
    if (frame_len < FRAME_MIN_SIZE) {
        ESP_LOGW(TAG, "Frame too short: %d < %d", frame_len, FRAME_MIN_SIZE);
        return false;
    }

    if (frame[0] != FRAME_HEADER_1 || frame[1] != FRAME_HEADER_2) {
        ESP_LOGW(TAG, "Invalid frame header: %02X %02X", frame[0], frame[1]);
        return false;
    }

    uint16_t data_length = (frame[2] << 8) | frame[3];
    if (data_length == 0 || data_length > (FRAME_MAX_SIZE - FRAME_MIN_SIZE)) {
        ESP_LOGW(TAG, "Invalid data length: %d", data_length);
        return false;
    }

    int expected_frame_len = FRAME_HEADER_SIZE + FRAME_LENGTH_SIZE + data_length + FRAME_CHECKSUM_SIZE;
    if (frame_len < expected_frame_len) {
        ESP_LOGW(TAG, "Frame incomplete: got %d, expected %d", frame_len, expected_frame_len);
        return false;
    }

    *cmd = frame[4];

    *data = &frame[5];
    *data_len = data_length - FRAME_CMD_SIZE;

    uint8_t checksum = frame[4];
    for (int i = 1; i < data_length; i++) {
        checksum += frame[4 + i];
    }
    
    uint8_t received_checksum = frame[4 + data_length];
    if (checksum != received_checksum) {
        if (data_length == 3 &&
            frame[4] == ECHO_BASE_CMD_RECV_HEARTBEAT &&
            frame[5] == 0x00 &&
            frame[6] == ECHO_BASE_CMD_RECV_HEARTBEAT_ALIVE) {
            ESP_LOGW(TAG, "Accept heartbeat with noisy checksum: expected %02X, got %02X",
                     checksum, received_checksum);
            return true;
        }
        ESP_LOGW(TAG, "Checksum error: expected %02X, got %02X", checksum, received_checksum);
        return false;
    }

    return true;
}

static void echo_base_control_reset_frame_sync(bool *frame_sync, int *frame_index, int *expected_frame_len)
{
    *frame_sync = false;
    *frame_index = 0;
    if (expected_frame_len) {
        *expected_frame_len = 0;
    }
}

static bool echo_base_control_process_frame_byte(uint8_t byte, uint8_t *frame_buffer, bool *frame_sync, 
                                                  int *frame_index, int *expected_frame_len)
{
    if (!*frame_sync) {
        if (byte == FRAME_HEADER_1) {
            frame_buffer[0] = byte;
            *frame_index = 1;
            *frame_sync = true;
            *expected_frame_len = 0;
        }
        return false;
    }

    frame_buffer[(*frame_index)++] = byte;

    if (*frame_index == 2) {
        if (byte != FRAME_HEADER_2) {
            echo_base_control_reset_frame_sync(frame_sync, frame_index, expected_frame_len);
            if (byte == FRAME_HEADER_1) {
                frame_buffer[0] = byte;
                *frame_index = 1;
                *frame_sync = true;
            }
        }
        return false;
    }

    if (*frame_index == 4) {
        uint16_t data_length = (frame_buffer[2] << 8) | frame_buffer[3];
        if (data_length == 0 || data_length > (FRAME_MAX_SIZE - FRAME_MIN_SIZE)) {
            ESP_LOGW(TAG, "Invalid data length: %d", data_length);
            echo_base_control_reset_frame_sync(frame_sync, frame_index, expected_frame_len);
            if (byte == FRAME_HEADER_1) {
                frame_buffer[0] = byte;
                *frame_index = 1;
                *frame_sync = true;
            }
            return false;
        }

        *expected_frame_len = FRAME_HEADER_SIZE + FRAME_LENGTH_SIZE + data_length + FRAME_CHECKSUM_SIZE;
        if (*expected_frame_len > FRAME_MAX_SIZE) {
            ESP_LOGW(TAG, "Frame too large: %d", *expected_frame_len);
            echo_base_control_reset_frame_sync(frame_sync, frame_index, expected_frame_len);
            return false;
        }
        return false;
    }

    if (*expected_frame_len > 0 && *frame_index >= *expected_frame_len) {
        return true;
    }

    return false;
}

static void echo_base_control_handle_complete_frame(echo_base_control_ctx_t *ctx, uint8_t *frame_buffer, 
                                                     int expected_frame_len, bool *frame_sync, 
                                                     int *frame_index)
{
    uint8_t cmd;
    uint8_t *data = NULL;
    int data_len = 0;

    if (echo_base_control_parse_response_frame(frame_buffer, expected_frame_len, &cmd, &data, &data_len)) {
        if (ctx->cmd_cb) {
            ctx->cmd_cb(cmd, data, data_len, ctx->user_ctx);
        } else {
            ESP_LOGD(TAG, "Received command 0x%02X, data_len=%d (no callback)", cmd, data_len);
        }
    } else {
        ESP_LOGW(TAG, "Failed to parse frame");
    }

    echo_base_control_reset_frame_sync(frame_sync, frame_index, NULL);
}

static esp_err_t echo_base_control_soft_uart_init(echo_base_control_ctx_t *ctx)
{
    if (ctx->tx_pin == GPIO_NUM_NC || ctx->rx_pin == GPIO_NUM_NC) {
        ESP_LOGE(TAG, "Software UART pins are invalid");
        return ESP_ERR_INVALID_ARG;
    }
    if (ctx->baud_rate == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    gpio_config_t tx_conf = {
        .pin_bit_mask = 1ULL << ctx->tx_pin,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t ret = gpio_config(&tx_conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to configure software UART TX GPIO%d: %s", ctx->tx_pin, esp_err_to_name(ret));
        return ret;
    }
    gpio_set_level(ctx->tx_pin, 1);

    gpio_config_t rx_conf = {
        .pin_bit_mask = 1ULL << ctx->rx_pin,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    ret = gpio_config(&rx_conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to configure software UART RX GPIO%d: %s", ctx->rx_pin, esp_err_to_name(ret));
        return ret;
    }

    ctx->soft_rx_queue = xQueueCreate(SOFT_UART_RX_QUEUE_LEN, sizeof(uint8_t));
    if (ctx->soft_rx_queue == NULL) {
        ESP_LOGE(TAG, "Failed to create software UART RX queue");
        return ESP_ERR_NO_MEM;
    }

    ret = gpio_install_isr_service(0);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Failed to install GPIO ISR service: %s", esp_err_to_name(ret));
        vQueueDelete(ctx->soft_rx_queue);
        ctx->soft_rx_queue = NULL;
        return ret;
    }

    ret = gpio_isr_handler_add(ctx->rx_pin, echo_base_control_soft_uart_rx_isr, ctx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to add software UART RX ISR: %s", esp_err_to_name(ret));
        vQueueDelete(ctx->soft_rx_queue);
        ctx->soft_rx_queue = NULL;
        return ret;
    }

    BaseType_t task_ret = xTaskCreate(echo_base_control_soft_uart_receive_task, "soft_uart_rx",
                                      UART_TASK_STACK_SIZE, ctx, 10, &ctx->uart_task_handle);
    if (task_ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create software UART receive task");
        gpio_isr_handler_remove(ctx->rx_pin);
        vQueueDelete(ctx->soft_rx_queue);
        ctx->soft_rx_queue = NULL;
        return ESP_FAIL;
    }

    return ESP_OK;
}

static esp_err_t echo_base_control_rmt_uart_init(echo_base_control_ctx_t *ctx)
{
    if (ctx->tx_pin == GPIO_NUM_NC || ctx->rx_pin == GPIO_NUM_NC || ctx->baud_rate == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    gpio_config_t tx_conf = {
        .pin_bit_mask = 1ULL << ctx->tx_pin,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t ret = gpio_config(&tx_conf);
    if (ret != ESP_OK) {
        return ret;
    }
    gpio_set_level(ctx->tx_pin, 1);

    gpio_config_t rx_conf = {
        .pin_bit_mask = 1ULL << ctx->rx_pin,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ret = gpio_config(&rx_conf);
    if (ret != ESP_OK) {
        return ret;
    }

    ctx->rmt_rx_queue = xQueueCreate(4, sizeof(rmt_rx_done_event_data_t));
    if (ctx->rmt_rx_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }

    ctx->rmt_rx_symbols = (rmt_symbol_word_t *)calloc(RMT_UART_RX_SYMBOLS, sizeof(rmt_symbol_word_t));
    if (ctx->rmt_rx_symbols == NULL) {
        vQueueDelete(ctx->rmt_rx_queue);
        ctx->rmt_rx_queue = NULL;
        return ESP_ERR_NO_MEM;
    }

    rmt_tx_channel_config_t tx_config = {
        .gpio_num = ctx->tx_pin,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = RMT_UART_RESOLUTION_HZ,
        .mem_block_symbols = 64,
        .trans_queue_depth = 4,
        .flags = {
            .init_level = 1,
        },
    };
    ret = rmt_new_tx_channel(&tx_config, &ctx->rmt_tx_channel);
    if (ret != ESP_OK) {
        goto fail;
    }

    rmt_copy_encoder_config_t encoder_config = {};
    ret = rmt_new_copy_encoder(&encoder_config, &ctx->rmt_copy_encoder);
    if (ret != ESP_OK) {
        goto fail;
    }

    rmt_rx_channel_config_t rx_config = {
        .gpio_num = ctx->rx_pin,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = RMT_UART_RESOLUTION_HZ,
        .mem_block_symbols = RMT_UART_RX_SYMBOLS,
    };
    ret = rmt_new_rx_channel(&rx_config, &ctx->rmt_rx_channel);
    if (ret != ESP_OK) {
        goto fail;
    }

    rmt_rx_event_callbacks_t callbacks = {
        .on_recv_done = echo_base_control_rmt_rx_done_callback,
    };
    ret = rmt_rx_register_event_callbacks(ctx->rmt_rx_channel, &callbacks, ctx->rmt_rx_queue);
    if (ret != ESP_OK) {
        goto fail;
    }

    ret = rmt_enable(ctx->rmt_tx_channel);
    if (ret != ESP_OK) {
        goto fail;
    }
    ret = rmt_enable(ctx->rmt_rx_channel);
    if (ret != ESP_OK) {
        goto fail;
    }

    BaseType_t task_ret = xTaskCreate(echo_base_control_rmt_uart_receive_task, "rmt_uart_rx",
                                      UART_TASK_STACK_SIZE, ctx, 10, &ctx->uart_task_handle);
    if (task_ret != pdPASS) {
        ret = ESP_FAIL;
        goto fail;
    }

    rmt_receive_config_t receive_config = {
        .signal_range_min_ns = 1000,
        .signal_range_max_ns = 2000000,
    };
    ret = rmt_receive(ctx->rmt_rx_channel, ctx->rmt_rx_symbols,
                      RMT_UART_RX_SYMBOLS * sizeof(rmt_symbol_word_t),
                      &receive_config);
    if (ret != ESP_OK) {
        goto fail;
    }

    gpio_set_level(ctx->tx_pin, 1);
    ESP_LOGI(TAG, "RMT UART ready: TX=GPIO%d RX=GPIO%d baud=%" PRIu32,
             ctx->tx_pin, ctx->rx_pin, ctx->baud_rate);
    return ESP_OK;

fail:
    if (ctx->uart_task_handle != NULL) {
        vTaskDelete(ctx->uart_task_handle);
        ctx->uart_task_handle = NULL;
    }
    if (ctx->rmt_rx_channel != NULL) {
        rmt_disable(ctx->rmt_rx_channel);
        rmt_del_channel(ctx->rmt_rx_channel);
        ctx->rmt_rx_channel = NULL;
    }
    if (ctx->rmt_tx_channel != NULL) {
        rmt_disable(ctx->rmt_tx_channel);
        rmt_del_channel(ctx->rmt_tx_channel);
        ctx->rmt_tx_channel = NULL;
    }
    if (ctx->rmt_copy_encoder != NULL) {
        rmt_del_encoder(ctx->rmt_copy_encoder);
        ctx->rmt_copy_encoder = NULL;
    }
    if (ctx->rmt_rx_symbols != NULL) {
        free(ctx->rmt_rx_symbols);
        ctx->rmt_rx_symbols = NULL;
    }
    if (ctx->rmt_rx_queue != NULL) {
        vQueueDelete(ctx->rmt_rx_queue);
        ctx->rmt_rx_queue = NULL;
    }
    return ret;
}

static void echo_base_control_rmt_uart_write(echo_base_control_ctx_t *ctx, const uint8_t *data, size_t len)
{
    if (ctx == NULL || data == NULL || len == 0 || ctx->rmt_tx_channel == NULL || ctx->rmt_copy_encoder == NULL) {
        return;
    }

    const uint32_t bit_ticks = (RMT_UART_RESOLUTION_HZ + (ctx->baud_rate / 2)) / ctx->baud_rate;
    const size_t symbol_count = (len * 10 + 1) / 2;
    rmt_symbol_word_t *symbols = (rmt_symbol_word_t *)calloc(symbol_count, sizeof(rmt_symbol_word_t));
    if (symbols == NULL) {
        ESP_LOGE(TAG, "Failed to allocate RMT TX symbols");
        return;
    }

    size_t bit_index = 0;
    for (size_t i = 0; i < len; ++i) {
        uint16_t bits = (1U << 9) | ((uint16_t)data[i] << 1); // start=0, data LSB first, stop=1
        for (int b = 0; b < 10; ++b) {
            size_t symbol_index = bit_index / 2;
            bool second_half = (bit_index & 1) != 0;
            uint8_t level = (bits >> b) & 0x01;
            if (!second_half) {
                symbols[symbol_index].level0 = level;
                symbols[symbol_index].duration0 = bit_ticks;
                symbols[symbol_index].level1 = level;
                symbols[symbol_index].duration1 = bit_ticks;
            } else {
                symbols[symbol_index].level1 = level;
                symbols[symbol_index].duration1 = bit_ticks;
            }
            bit_index++;
        }
    }

    rmt_transmit_config_t tx_config = {
        .loop_count = 0,
        .flags = {
            .eot_level = 1,
        },
    };
    esp_err_t ret = rmt_transmit(ctx->rmt_tx_channel, ctx->rmt_copy_encoder,
                                 symbols, symbol_count * sizeof(rmt_symbol_word_t),
                                 &tx_config);
    if (ret == ESP_OK) {
        ret = rmt_tx_wait_all_done(ctx->rmt_tx_channel, 100);
    }
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "RMT UART TX failed: %s", esp_err_to_name(ret));
    }
    free(symbols);
}

static bool echo_base_control_rmt_rx_done_callback(rmt_channel_handle_t channel, const rmt_rx_done_event_data_t *edata, void *user_data)
{
    (void)channel;
    QueueHandle_t queue = (QueueHandle_t)user_data;
    if (queue == NULL || edata == NULL) {
        return false;
    }
    BaseType_t high_task_wakeup = pdFALSE;
    xQueueSendFromISR(queue, edata, &high_task_wakeup);
    return high_task_wakeup == pdTRUE;
}

static void echo_base_control_rmt_uart_receive_task(void *pvParameters)
{
    echo_base_control_ctx_t *ctx = (echo_base_control_ctx_t *)pvParameters;
    uint8_t *frame_buffer = (uint8_t *)malloc(FRAME_MAX_SIZE);
    uint8_t decoded[64];
    int frame_index = 0;
    int expected_frame_len = 0;
    bool frame_sync = false;

    if (ctx == NULL || frame_buffer == NULL) {
        if (frame_buffer) {
            free(frame_buffer);
        }
        vTaskDelete(NULL);
        return;
    }

    rmt_receive_config_t receive_config = {
        .signal_range_min_ns = 1000,
        .signal_range_max_ns = 2000000,
    };

    for (;;) {
        rmt_rx_done_event_data_t rx_data = {};
        if (xQueueReceive(ctx->rmt_rx_queue, &rx_data, portMAX_DELAY) == pdTRUE) {
            int decoded_len = echo_base_control_rmt_decode_symbols(ctx, rx_data.received_symbols,
                                                                   rx_data.num_symbols,
                                                                   decoded, sizeof(decoded));
            /* Raw RMT UART dumps are very noisy because the base sends heartbeat
             * frames periodically. Keep parsing enabled, but do not print every
             * decoded byte stream in normal firmware. */
            for (int i = 0; i < decoded_len; ++i) {
                if (echo_base_control_process_frame_byte(decoded[i], frame_buffer,
                                                         &frame_sync, &frame_index,
                                                         &expected_frame_len)) {
                    echo_base_control_handle_complete_frame(ctx, frame_buffer,
                                                            expected_frame_len,
                                                            &frame_sync, &frame_index);
                }
            }
            esp_err_t ret = rmt_receive(ctx->rmt_rx_channel, ctx->rmt_rx_symbols,
                                        RMT_UART_RX_SYMBOLS * sizeof(rmt_symbol_word_t),
                                        &receive_config);
            if (ret != ESP_OK) {
                ESP_LOGW(TAG, "Restart RMT receive failed: %s", esp_err_to_name(ret));
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        }
    }
}

static int echo_base_control_rmt_decode_symbols(echo_base_control_ctx_t *ctx, const rmt_symbol_word_t *symbols, size_t symbol_num, uint8_t *out, size_t out_size)
{
    if (ctx == NULL || symbols == NULL || out == NULL || out_size == 0) {
        return 0;
    }

    typedef struct {
        uint32_t start;
        uint32_t end;
        uint8_t level;
    } segment_t;

    segment_t segments[RMT_UART_RX_SYMBOLS * 2];
    size_t seg_count = 0;
    uint32_t tick = 0;
    for (size_t i = 0; i < symbol_num && seg_count + 2 <= RMT_UART_RX_SYMBOLS * 2; ++i) {
        if (symbols[i].duration0 > 0) {
            segments[seg_count++] = (segment_t){ .start = tick, .end = tick + symbols[i].duration0, .level = symbols[i].level0 };
            tick += symbols[i].duration0;
        }
        if (symbols[i].duration1 > 0) {
            segments[seg_count++] = (segment_t){ .start = tick, .end = tick + symbols[i].duration1, .level = symbols[i].level1 };
            tick += symbols[i].duration1;
        }
    }

    const uint32_t bit_ticks = (RMT_UART_RESOLUTION_HZ + (ctx->baud_rate / 2)) / ctx->baud_rate;
    size_t out_count = 0;
    uint32_t ignore_until = 0;
    for (size_t i = 0; i < seg_count && out_count < out_size; ++i) {
        if (segments[i].level != 0 || segments[i].start < ignore_until) {
            continue;
        }
        if (i > 0 && segments[i - 1].level == 0) {
            continue;
        }

        uint32_t start = segments[i].start;
        uint8_t byte = 0;
        bool valid = true;
        for (int bit = 0; bit < 8; ++bit) {
            uint32_t sample = start + ((3 + bit * 2) * bit_ticks) / 2;
            int level = -1;
            for (size_t s = i; s < seg_count; ++s) {
                if (sample >= segments[s].start && sample < segments[s].end) {
                    level = segments[s].level;
                    break;
                }
            }
            if (level < 0) {
                valid = false;
                break;
            }
            if (level) {
                byte |= (1U << bit);
            }
        }

        uint32_t stop_sample = start + (19 * bit_ticks) / 2;
        int stop_level = 1;
        for (size_t s = i; s < seg_count; ++s) {
            if (stop_sample >= segments[s].start && stop_sample < segments[s].end) {
                stop_level = segments[s].level;
                break;
            }
        }
        if (valid && stop_level == 1) {
            out[out_count++] = byte;
            ignore_until = start + (19 * bit_ticks) / 2;
        }
    }

    return (int)out_count;
}

#if 0
static void echo_base_control_rmt_log_decoded(const uint8_t *data, int len, size_t symbol_num)
{
    static int64_t s_last_debug_ms = 0;

    if (data == NULL || len <= 0) {
        return;
    }

    bool looks_like_frame = len >= 2 && data[0] == FRAME_HEADER_1 && data[1] == FRAME_HEADER_2;
    int64_t now_ms = esp_timer_get_time() / 1000;
    if (!looks_like_frame && now_ms - s_last_debug_ms < RMT_UART_DEBUG_INTERVAL_MS) {
        return;
    }
    s_last_debug_ms = now_ms;

    char hex[3 * 16 + 1] = {0};
    int offset = 0;
    int dump_len = len < 16 ? len : 16;
    for (int i = 0; i < dump_len && offset < (int)sizeof(hex); ++i) {
        offset += snprintf(hex + offset, sizeof(hex) - offset, "%02X%s",
                           data[i], i == dump_len - 1 ? "" : " ");
    }

    ESP_LOGI(TAG, "RMT UART RX decoded: symbols=%u bytes=%d data=%s%s",
             (unsigned)symbol_num, len, hex, len > dump_len ? " ..." : "");
}
#endif

static void echo_base_control_soft_uart_write(echo_base_control_ctx_t *ctx, const uint8_t *data, size_t len)
{
    if (ctx == NULL || data == NULL || len == 0) {
        return;
    }

    const uint32_t bit_us = 1000000UL / ctx->baud_rate;
    portENTER_CRITICAL(&s_soft_uart_tx_mux);
    for (size_t i = 0; i < len; ++i) {
        uint8_t byte = data[i];
        gpio_set_level(ctx->tx_pin, 0);
        esp_rom_delay_us(bit_us);
        for (int bit = 0; bit < 8; ++bit) {
            gpio_set_level(ctx->tx_pin, (byte >> bit) & 0x01);
            esp_rom_delay_us(bit_us);
        }
        gpio_set_level(ctx->tx_pin, 1);
        esp_rom_delay_us(bit_us);
    }
    portEXIT_CRITICAL(&s_soft_uart_tx_mux);
}

static void echo_base_control_soft_uart_rx_isr(void *arg)
{
    echo_base_control_ctx_t *ctx = (echo_base_control_ctx_t *)arg;
    if (ctx == NULL || ctx->soft_rx_queue == NULL) {
        return;
    }

    gpio_intr_disable(ctx->rx_pin);

    uint64_t delay_accum = 0;
    uint8_t byte = 0;

    echo_base_control_soft_uart_delay_us(&delay_accum, ctx->baud_rate, 1500000U);
    for (int bit = 0; bit < 8; ++bit) {
        if (gpio_get_level(ctx->rx_pin)) {
            byte |= (1U << bit);
        }
        if (bit != 7) {
            echo_base_control_soft_uart_delay_us(&delay_accum, ctx->baud_rate, 1000000U);
        }
    }

    BaseType_t higher_priority_task_woken = pdFALSE;
    xQueueSendFromISR(ctx->soft_rx_queue, &byte, &higher_priority_task_woken);
    gpio_intr_enable(ctx->rx_pin);
    if (higher_priority_task_woken == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

static void echo_base_control_soft_uart_receive_task(void *pvParameters)
{
    echo_base_control_ctx_t *ctx = (echo_base_control_ctx_t *)pvParameters;
    uint8_t *frame_buffer = (uint8_t *)malloc(FRAME_MAX_SIZE);
    int frame_index = 0;
    int expected_frame_len = 0;
    bool frame_sync = false;

    if (ctx == NULL || frame_buffer == NULL) {
        ESP_LOGE(TAG, "Failed to start software UART receive task");
        if (frame_buffer) {
            free(frame_buffer);
        }
        vTaskDelete(NULL);
        return;
    }

    for (;;) {
        uint8_t byte = 0;
        if (xQueueReceive(ctx->soft_rx_queue, &byte, portMAX_DELAY) == pdTRUE) {
            if (echo_base_control_process_frame_byte(byte, frame_buffer,
                                                     &frame_sync, &frame_index,
                                                     &expected_frame_len)) {
                echo_base_control_handle_complete_frame(ctx, frame_buffer,
                                                        expected_frame_len,
                                                        &frame_sync, &frame_index);
            }
        }
    }

    free(frame_buffer);
    vTaskDelete(NULL);
}

static void echo_base_control_uart_receive_task(void *pvParameters)
{
    echo_base_control_ctx_t *ctx = (echo_base_control_ctx_t *)pvParameters;
    if (ctx == NULL) {
        ESP_LOGE(TAG, "Invalid context in UART receive task");
        vTaskDelete(NULL);
        return;
    }

    uart_event_t event;
    uint8_t *rx_buffer = (uint8_t *)malloc(ctx->rx_buffer_size);
    uint8_t *frame_buffer = (uint8_t *)malloc(FRAME_MAX_SIZE);
    int frame_index = 0;
    int expected_frame_len = 0;
    bool frame_sync = false;

    if (rx_buffer == NULL || frame_buffer == NULL) {
        ESP_LOGE(TAG, "Failed to allocate RX buffer");
        if (rx_buffer) free(rx_buffer);
        if (frame_buffer) free(frame_buffer);
        vTaskDelete(NULL);
        return;
    }

    for (;;) {
        if (xQueueReceive(ctx->uart_queue, (void *)&event, portMAX_DELAY)) {
            switch (event.type) {
                case UART_DATA:
                    {
                        int len = uart_read_bytes(ctx->uart_num, rx_buffer, event.size, portMAX_DELAY);
                        if (len > 0) {
                            for (int i = 0; i < len; i++) {
                                if (echo_base_control_process_frame_byte(rx_buffer[i], frame_buffer, 
                                                                          &frame_sync, &frame_index, 
                                                                          &expected_frame_len)) {
                                    echo_base_control_handle_complete_frame(ctx, frame_buffer, 
                                                                             expected_frame_len, 
                                                                             &frame_sync, &frame_index);
                                }
                            }
                        }
                        break;
                    }
                case UART_FIFO_OVF:
                    ESP_LOGW(TAG, "UART FIFO overflow");
                    uart_flush_input(ctx->uart_num);
                    xQueueReset(ctx->uart_queue);
                    echo_base_control_reset_frame_sync(&frame_sync, &frame_index, &expected_frame_len);
                    break;
                case UART_BUFFER_FULL:
                    ESP_LOGW(TAG, "UART buffer full");
                    uart_flush_input(ctx->uart_num);
                    xQueueReset(ctx->uart_queue);
                    echo_base_control_reset_frame_sync(&frame_sync, &frame_index, &expected_frame_len);
                    break;
                case UART_BREAK:
                    break;
                case UART_PARITY_ERR:
                    ESP_LOGW(TAG, "UART parity error");
                    echo_base_control_reset_frame_sync(&frame_sync, &frame_index, &expected_frame_len);
                    break;
                case UART_FRAME_ERR:
                    ESP_LOGW(TAG, "UART frame error");
                    echo_base_control_reset_frame_sync(&frame_sync, &frame_index, &expected_frame_len);
                    break;
                default:
                    ESP_LOGD(TAG, "UART event type: %d", event.type);
                    break;
            }
        }
    }

    free(rx_buffer);
    free(frame_buffer);
    vTaskDelete(NULL);
}

esp_err_t echo_base_control_deinit(void)
{
    echo_base_control_ctx_t *ctx = echo_base_control_get_ctx();
    if (ctx == NULL) {
        ESP_LOGE(TAG, "Echo base control not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    if (ctx->uart_task_handle != NULL) {
        vTaskDelete(ctx->uart_task_handle);
        ctx->uart_task_handle = NULL;
    }

    esp_err_t ret = ESP_OK;
    if (ctx->rmt_uart) {
        if (ctx->rmt_rx_channel != NULL) {
            rmt_disable(ctx->rmt_rx_channel);
            rmt_del_channel(ctx->rmt_rx_channel);
            ctx->rmt_rx_channel = NULL;
        }
        if (ctx->rmt_tx_channel != NULL) {
            rmt_disable(ctx->rmt_tx_channel);
            rmt_del_channel(ctx->rmt_tx_channel);
            ctx->rmt_tx_channel = NULL;
        }
        if (ctx->rmt_copy_encoder != NULL) {
            rmt_del_encoder(ctx->rmt_copy_encoder);
            ctx->rmt_copy_encoder = NULL;
        }
        if (ctx->rmt_rx_queue != NULL) {
            vQueueDelete(ctx->rmt_rx_queue);
            ctx->rmt_rx_queue = NULL;
        }
        if (ctx->rmt_rx_symbols != NULL) {
            free(ctx->rmt_rx_symbols);
            ctx->rmt_rx_symbols = NULL;
        }
    } else if (ctx->software_uart) {
        gpio_isr_handler_remove(ctx->rx_pin);
        if (ctx->soft_rx_queue != NULL) {
            vQueueDelete(ctx->soft_rx_queue);
            ctx->soft_rx_queue = NULL;
        }
    } else {
        ret = uart_driver_delete(ctx->uart_num);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to delete UART driver");
        }
    }

    free(ctx);
    s_echo_base_control_ctx = NULL;

    ESP_LOGI(TAG, "Echo base control deinitialized");
    return ESP_OK;
}

static inline void echo_base_control_soft_uart_delay_us(uint64_t *accum_us, uint32_t baud_rate, uint32_t delta_us)
{
    if (accum_us == NULL || baud_rate == 0) {
        return;
    }
    *accum_us += delta_us;
    const uint32_t delay_us = (uint32_t)(*accum_us / baud_rate);
    *accum_us %= baud_rate;
    if (delay_us > 0) {
        esp_rom_delay_us(delay_us);
    }
}
