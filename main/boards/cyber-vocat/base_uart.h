#ifndef ESP_VOCAT_BASE_UART_H
#define ESP_VOCAT_BASE_UART_H

#include "esp_err.h"

/** 初始化底座 UART（UART1，115200，EchoEar 协议） */
esp_err_t base_uart_init(void);

/** 发送一帧测试动作（环顾 LOOK_AROUND） */
esp_err_t base_uart_send_test_action(void);

#endif
