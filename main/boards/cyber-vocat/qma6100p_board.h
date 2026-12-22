#ifndef QMA6100P_BOARD_H
#define QMA6100P_BOARD_H

#include "driver/i2c_master.h"
#include "esp_err.h"
#include "qma6100p.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t qma6100p_board_init(i2c_master_bus_handle_t bus);
void qma6100p_board_deinit(void);
bool qma6100p_board_is_ready(void);
esp_err_t qma6100p_board_read_acce(qma6100p_acce_value_t *out);

#ifdef __cplusplus
}
#endif

#endif
