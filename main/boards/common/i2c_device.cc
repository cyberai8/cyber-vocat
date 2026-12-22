#include "i2c_device.h"

#include <cstring>
#include <esp_log.h>

#define TAG "I2cDevice"


I2cDevice::I2cDevice(i2c_master_bus_handle_t i2c_bus, uint8_t addr) {
    i2c_device_config_t i2c_device_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = 400 * 1000,
        .scl_wait_us = 0,
        .flags = {
            .disable_ack_check = 0,
        },
    };
    const esp_err_t ret = i2c_master_bus_add_device(i2c_bus, &i2c_device_cfg, &i2c_device_);
    if (ret != ESP_OK || i2c_device_ == nullptr) {
        ESP_LOGE(TAG, "i2c_master_bus_add_device failed: %s", esp_err_to_name(ret));
        i2c_device_ = nullptr;
    }
}

void I2cDevice::WriteReg(uint8_t reg, uint8_t value) {
    if (i2c_device_ == nullptr) {
        return;
    }
    uint8_t buffer[2] = {reg, value};
    const esp_err_t ret = i2c_master_transmit(i2c_device_, buffer, 2, 100);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "WriteReg(0x%02X) failed: %s", reg, esp_err_to_name(ret));
    }
}

uint8_t I2cDevice::ReadReg(uint8_t reg) {
    uint8_t buffer[1] = {0};
    if (i2c_device_ == nullptr) {
        return 0;
    }
    const esp_err_t ret = i2c_master_transmit_receive(i2c_device_, &reg, 1, buffer, 1, 100);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "ReadReg(0x%02X) failed: %s", reg, esp_err_to_name(ret));
        return 0;
    }
    return buffer[0];
}

void I2cDevice::ReadRegs(uint8_t reg, uint8_t* buffer, size_t length) {
    if (buffer == nullptr || length == 0) {
        return;
    }
    if (i2c_device_ == nullptr) {
        memset(buffer, 0, length);
        return;
    }
    const esp_err_t ret = i2c_master_transmit_receive(i2c_device_, &reg, 1, buffer, length, 100);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "ReadRegs(0x%02X, %u) failed: %s", reg, static_cast<unsigned>(length), esp_err_to_name(ret));
        memset(buffer, 0, length);
    }
}