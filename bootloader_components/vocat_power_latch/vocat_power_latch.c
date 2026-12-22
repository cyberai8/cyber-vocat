#include "soc/gpio_reg.h"
#include "soc/io_mux_reg.h"
#include "soc/soc.h"

#define VOCAT_PG2_HOLD_GPIO 7

void bootloader_hooks_include(void)
{
}

void bootloader_before_init(void)
{
    PIN_FUNC_SELECT(IO_MUX_GPIO7_REG, PIN_FUNC_GPIO);
    REG_WRITE(GPIO_OUT_W1TS_REG, BIT(VOCAT_PG2_HOLD_GPIO));
    REG_WRITE(GPIO_ENABLE_W1TS_REG, BIT(VOCAT_PG2_HOLD_GPIO));
}
