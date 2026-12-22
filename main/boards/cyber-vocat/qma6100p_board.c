#include "qma6100p_board.h"

#include "config.h"
#include "esp_check.h"
#include "esp_log.h"

static const char *TAG = "QMA6100P_BOARD";

static qma6100p_handle_t s_handle = NULL;
static bool s_ready = false;

esp_err_t qma6100p_board_init(i2c_master_bus_handle_t bus)
{
    if (bus == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_ready) {
        return ESP_OK;
    }

    esp_err_t ret = qma6100p_create(bus, QMA6100P_I2C_ADDR, &s_handle);
    ESP_RETURN_ON_ERROR(ret, TAG, "qma6100p_create failed");

    ret = qma6100p_wake_up(s_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "qma6100p_wake_up failed: %s", esp_err_to_name(ret));
        qma6100p_board_deinit();
        return ret;
    }

    uint8_t device_id = 0;
    ret = qma6100p_get_deviceid(s_handle, &device_id);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "read WHO_AM_I failed: %s", esp_err_to_name(ret));
        qma6100p_board_deinit();
        return ret;
    }
    if (device_id != QMA6100P_WHO_AM_I_VAL) {
        ESP_LOGE(TAG, "unexpected WHO_AM_I 0x%02X (expected 0x%02X)", device_id,
                 QMA6100P_WHO_AM_I_VAL);
        qma6100p_board_deinit();
        return ESP_ERR_NOT_FOUND;
    }

    ret = qma6100p_config(s_handle, ACCE_FS_4G);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "qma6100p_config failed: %s", esp_err_to_name(ret));
    }

    qma6100p_acce_value_t acce = {0};
    ret = qma6100p_get_acce(s_handle, &acce);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "ready at I2C 0x%02X, acce_x=%.2f acce_y=%.2f acce_z=%.2f g",
                 QMA6100P_I2C_ADDR, acce.acce_x, acce.acce_y, acce.acce_z);
    } else {
        ESP_LOGW(TAG, "ready at I2C 0x%02X, first read failed: %s",
                 QMA6100P_I2C_ADDR, esp_err_to_name(ret));
    }

    s_ready = true;
    return ESP_OK;
}

void qma6100p_board_deinit(void)
{
    if (s_handle != NULL) {
        qma6100p_delete(s_handle);
        s_handle = NULL;
    }
    s_ready = false;
}

bool qma6100p_board_is_ready(void)
{
    return s_ready;
}

esp_err_t qma6100p_board_read_acce(qma6100p_acce_value_t *out)
{
    if (!s_ready || s_handle == NULL || out == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return qma6100p_get_acce(s_handle, out);
}
