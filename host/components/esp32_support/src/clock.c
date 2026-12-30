/* The clock tree of an ESP32 running from its PLL: fixed, apart from the audio PLL. */
#include "clk_ctrl_os.h"
#include "esp_clk_tree.h"
#include "esp_private/esp_clk.h"
#include "esp_private/esp_clk_tree_common.h"
#include "hal/clk_tree_hal.h"
#include "hal/gpio_ll.h"
#include "soc/clkout_channel.h"
#include "sim_hw.h"

#define APLL_MIN 5303031u
#define APLL_MAX 125000000u

static int s_apll_users;

esp_err_t esp_clk_tree_src_get_freq_hz(soc_module_clk_t src, esp_clk_tree_src_freq_precision_t precision, uint32_t *hz)
{
    if (!hz) {
        return ESP_ERR_INVALID_ARG;
    }
    switch (src) {
    case SOC_MOD_CLK_APB:       *hz = 80000000; break;
    case SOC_MOD_CLK_PLL_F160M: *hz = 160000000; break;
    case SOC_MOD_CLK_PLL_D2:    *hz = 240000000; break;
    case SOC_MOD_CLK_REF_TICK:  *hz = 1000000; break;
    case SOC_MOD_CLK_XTAL:      *hz = 40000000; break;
    case SOC_MOD_CLK_XTAL32K:   *hz = 32768; break;
    case SOC_MOD_CLK_RC_FAST:   *hz = 8500000; break;
    case SOC_MOD_CLK_APLL:      *hz = g_sim_apll_hz; break;
    default:                    return ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_OK;
}

esp_err_t esp_clk_tree_enable_src(soc_module_clk_t src, bool enable)
{
    return ESP_OK;
}

int esp_clk_apb_freq(void)
{
    return 80000000;
}

int esp_clk_cpu_freq(void)
{
    return 160000000;
}

int esp_clk_xtal_freq(void)
{
    return 40000000;
}

void periph_rtc_apll_acquire(void)
{
    s_apll_users++;
}

void periph_rtc_apll_release(void)
{
    if (--s_apll_users == 0) {
        g_sim_apll_hz = 0;
    }
}

/* The real one is adjustable in steps of a few Hz; here it hits the target exactly. */
esp_err_t periph_rtc_apll_freq_set(uint32_t want, uint32_t *real)
{
    if (want < APLL_MIN || want > APLL_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = ESP_OK;
    if (g_sim_apll_hz == 0 || s_apll_users < 2) {
        g_sim_apll_hz = want;
    } else {
        ret = ESP_ERR_INVALID_STATE;    /* shared: stays as the first user set it */
    }
    *real = g_sim_apll_hz;
    return ret;
}

bool periph_rtc_dig_clk8m_enable(void)
{
    return true;
}

void periph_rtc_dig_clk8m_disable(void)
{
}

/* From hal/esp32/clk_tree_hal.c, which as a whole wants the ROM's RTC code. */
void clk_hal_clock_output_setup(soc_clkout_sig_id_t sig, clock_out_channel_t ch)
{
    gpio_ll_set_pin_ctrl(sig, CLKOUT_CHANNEL_MASK(ch), CLKOUT_CHANNEL_SHIFT(ch));
}

void clk_hal_clock_output_teardown(clock_out_channel_t ch)
{
    gpio_ll_set_pin_ctrl(0, CLKOUT_CHANNEL_MASK(ch), CLKOUT_CHANNEL_SHIFT(ch));
}
