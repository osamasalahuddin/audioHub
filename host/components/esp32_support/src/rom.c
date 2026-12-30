/* The GPIO helpers from the ESP32's mask ROM. They do the same register
 * accesses; esp_rom_gpio_connect_out_signal() comes from ESP-IDF itself. */
#include "esp_rom_gpio.h"
#include "soc/gpio_periph.h"
#include "soc/gpio_struct.h"
#include "soc/io_mux_reg.h"

void esp_rom_gpio_connect_in_signal(uint32_t gpio_num, uint32_t signal_idx, bool inv)
{
    /* The top bit takes the signal away from the direct IO MUX path. */
    REG_WRITE(GPIO_FUNC0_IN_SEL_CFG_REG + signal_idx * 4,
              (gpio_num << GPIO_FUNC0_IN_SEL_S) | (inv ? GPIO_FUNC0_IN_INV_SEL : 0) | GPIO_SIG0_IN_SEL);
}

void esp_rom_gpio_pad_select_gpio(uint32_t pin)
{
    PIN_FUNC_SELECT(GPIO_PIN_MUX_REG[pin], PIN_FUNC_GPIO);
}

void esp_rom_gpio_pad_pullup_only(uint32_t pin)
{
    REG_SET_BIT(GPIO_PIN_MUX_REG[pin], FUN_PU);
    REG_CLR_BIT(GPIO_PIN_MUX_REG[pin], FUN_PD);
}

void esp_rom_gpio_pad_unhold(uint32_t pin)
{
}

void esp_rom_gpio_pad_set_drv(uint32_t pin, uint32_t drv)
{
    SET_PERI_REG_BITS(GPIO_PIN_MUX_REG[pin], FUN_DRV_V, drv, FUN_DRV_S);
}
