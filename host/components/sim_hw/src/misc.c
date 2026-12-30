/* misc.c - clock gating and module reset (DPORT), GPIO, GPIO matrix, IO MUX and
 * the static side of the DACs. These give the other models their pin routing. */
#include <string.h>
#include "hal/gpio_types.h"
#include "soc/dport_reg.h"
#include "soc/gpio_periph.h"
#include "soc/gpio_reg.h"
#include "soc/gpio_struct.h"
#include "soc/i2s_periph.h"
#include "soc/interrupts.h"
#include "soc/io_mux_reg.h"
#include "soc/rtc_io_periph.h"
#include "soc/rtc_io_struct.h"
#include "soc/sens_struct.h"
#include "soc/uart_periph.h"
#include "sim_hw.h"

#define GPIO_BASE   0x3ff44000u
#define IOMUX_BASE  0x3ff49000u
#define RTCIO_BASE  0x3ff48400u
#define SENS_BASE   0x3ff48800u

static uint32_t s_ext_mask[2], s_ext_level[2];     /* pins driven from outside */

static gpio_dev_t *gpio(void)
{
    return (gpio_dev_t *)&SIM_REG(GPIO_BASE);
}

/* RTC capable pads have their pull resistors in the RTC_IO block. */
static bool pulled_up(int p)
{
    int rtc = rtc_io_num_map[p];
    if (rtc >= 0) {
        return SIM_REG(rtc_io_desc[rtc].reg) & rtc_io_desc[rtc].pullup;
    }
    return GPIO_PIN_MUX_REG[p] && (SIM_REG(GPIO_PIN_MUX_REG[p]) & FUN_PU);
}

/* Latch pin interrupts. `was` holds the levels before the latest change. */
static void gpio_interrupts(const uint32_t was[2])
{
    gpio_dev_t *g = gpio();
    uint32_t is[2] = {g->in, g->in1.data}, status[2] = {g->status, g->status1.intr_st}, ena[2] = {0, 0};
    for (int p = 0; p < 40; p++) {
        int w = p >> 5;
        uint32_t bit = 1u << (p & 31);
        bool now = is[w] & bit, before = was[w] & bit, hit = false;
        switch (g->pin[p].int_type) {
        case GPIO_INTR_POSEDGE:    hit = now && !before; break;
        case GPIO_INTR_NEGEDGE:    hit = !now && before; break;
        case GPIO_INTR_ANYEDGE:    hit = now != before; break;
        case GPIO_INTR_LOW_LEVEL:  hit = !now; break;
        case GPIO_INTR_HIGH_LEVEL: hit = now; break;
        }
        if (hit) {
            status[w] |= bit;
        }
        if (g->pin[p].int_ena & 4) {        /* to the PRO CPU */
            ena[w] |= bit;
        }
    }
    g->status = status[0];
    g->status1.intr_st = status[1];
    g->pcpu_int = status[0] & ena[0];
    g->pcpu_int1.intr = status[1] & ena[1];
    sim_irq_level(ETS_GPIO_INTR_SOURCE, g->pcpu_int || g->pcpu_int1.intr);
}

/* What each pin reads: what the outside drives, else our own output, else the pull-up. */
static void gpio_levels(void)
{
    gpio_dev_t *g = gpio();
    uint32_t out[2] = {g->out, g->out1.data}, oe[2] = {g->enable, g->enable1.data}, in[2] = {0, 0};
    for (int p = 0; p < 40; p++) {
        int w = p >> 5;
        uint32_t bit = 1u << (p & 31);
        bool level = s_ext_mask[w] & bit ? s_ext_level[w] & bit
                     : oe[w] & bit ? out[w] & bit
                     : pulled_up(p);
        if (level) {
            in[w] |= bit;
        }
    }
    uint32_t was[2] = {g->in, g->in1.data};
    g->in = in[0];
    g->in1.data = in[1];
    gpio_interrupts(was);
}

const char *sim_gpio_set_input(int pin, int level)
{
    if (pin < 0 || pin >= 40 || !GPIO_PIN_MUX_REG[pin]) {
        return "no such pin";
    }
    uint32_t bit = 1u << (pin & 31);
    int w = pin >> 5;
    if (level < 0) {
        s_ext_mask[w] &= ~bit;      /* let go of it */
    } else {
        s_ext_mask[w] |= bit;
        s_ext_level[w] = level ? s_ext_level[w] | bit : s_ext_level[w] & ~bit;
    }
    gpio_levels();
    return NULL;
}

int sim_gpio_level(int pin)
{
    gpio_dev_t *g = gpio();
    return pin < 32 ? (g->in >> pin) & 1 : (g->in1.data >> (pin - 32)) & 1;
}

static uint32_t mux_func(int pin)
{
    return GPIO_PIN_MUX_REG[pin] ? (SIM_REG(GPIO_PIN_MUX_REG[pin]) >> MCU_SEL_S) & MCU_SEL_V : 0;
}

/* The pin a UART signal reaches directly, without the GPIO matrix. */
static int direct_pin(uint32_t signal, bool input)
{
    for (int u = 0; u < 3; u++) {
        for (int i = 0; i < SOC_UART_PINS_COUNT; i++) {
            const uart_periph_sig_t *p = &uart_periph_signal[u].pins[i];
            if (p->signal == signal && p->input == input && p->default_gpio >= 0 &&
                    mux_func(p->default_gpio) == (uint32_t)p->iomux_func) {
                return p->default_gpio;
            }
        }
    }
    return -1;
}

int sim_gpio_out_pin(uint32_t signal)
{
    gpio_dev_t *g = gpio();
    for (int p = 0; p < 40; p++) {
        bool oe = p < 32 ? (g->enable >> p) & 1 : (g->enable1.data >> (p - 32)) & 1;
        if (GPIO_PIN_MUX_REG[p] && g->func_out_sel_cfg[p].func_sel == signal && mux_func(p) == PIN_FUNC_GPIO && oe) {
            return p;
        }
    }
    return direct_pin(signal, false);
}

int sim_gpio_in_pin(uint32_t signal)
{
    gpio_dev_t *g = gpio();
    if (signal < 256 && g->func_in_sel_cfg[signal].sig_in_sel) {
        int p = g->func_in_sel_cfg[signal].func_sel;
        return p < 40 ? p : -1;     /* 0x30 and 0x38 are constant 0 and 1 */
    }
    return direct_pin(signal, true);
}

static void routes_changed(void)
{
    sim_uart_routes_changed();
    for (int i = 0; i < 2; i++) {
        const i2s_signal_conn_t *c = &i2s_periph_signal[i];
        sim_i2s_status_t *st = &g_pool->i2s[i];
        st->dout_pin = sim_gpio_out_pin(c->data_out_sig);
        st->din_pin = sim_gpio_in_pin(c->data_in_sig);
        st->bck_pin = sim_gpio_out_pin(c->m_tx_bck_sig);
        if (st->bck_pin < 0) {
            st->bck_pin = sim_gpio_out_pin(c->m_rx_bck_sig);
        }
        st->ws_pin = sim_gpio_out_pin(c->m_tx_ws_sig);
        if (st->ws_pin < 0) {
            st->ws_pin = sim_gpio_out_pin(c->m_rx_ws_sig);
        }
    }
}

bool sim_periph_clocked(uint32_t clk_bit, uint32_t rst_bit)
{
    return (SIM_REG(DPORT_PERIP_CLK_EN_REG) & clk_bit) && !(SIM_REG(DPORT_PERIP_RST_EN_REG) & rst_bit);
}

void sim_dac_update(void)
{
    rtc_io_dev_t *rtc = (rtc_io_dev_t *)&SIM_REG(RTCIO_BASE);
    sens_dev_t *sens = (sens_dev_t *)&SIM_REG(SENS_BASE);
    i2s_dev_t *i2s0 = (i2s_dev_t *)&SIM_REG(0x3ff4f000u);
    uint32_t enabled = 0;
    for (int ch = 0; ch < 2; ch++) {
        if (rtc->pad_dac[ch].xpd_dac && rtc->pad_dac[ch].dac_xpd_force) {
            enabled |= 1u << ch;
        }
        if (!sens->sar_dac_ctrl1.dac_dig_force) {
            g_pool->dac.level[ch] = enabled & (1u << ch) ? rtc->pad_dac[ch].dac : 0;
        }
    }
    g_pool->dac.enabled = enabled;
    if (sens->sar_dac_ctrl1.dac_dig_force && i2s0->conf2.lcd_en) {
        double div = i2s0->clkm_conf.clkm_div_num;
        if (i2s0->clkm_conf.clkm_div_a) {
            div += (double)i2s0->clkm_conf.clkm_div_b / i2s0->clkm_conf.clkm_div_a;
        }
        uint32_t bck = i2s0->sample_rate_conf.tx_bck_div_num;
        double sclk = i2s0->clkm_conf.clka_en ? g_sim_apll_hz : 160e6;
        g_pool->dac.rate = div >= 1 && bck ? (uint32_t)(sclk / div / bck / 2 + 0.5) : 0;
    } else {
        g_pool->dac.rate = 0;
    }
}

/* The state in which the boot ROM and bootloader hand the chip to the app. */
void sim_misc_reset(void)
{
    gpio_dev_t *g = gpio();
    for (int p = 0; p < 40; p++) {
        if (GPIO_PIN_MUX_REG[p]) {
            SIM_REG(GPIO_PIN_MUX_REG[p]) = (2u << FUN_DRV_S) | FUN_IE;
        }
        g->func_out_sel_cfg[p].func_sel = 256;      /* plain GPIO */
    }
    for (int i = 0; i < 256; i++) {
        g->func_in_sel_cfg[i].func_sel = 0x30;
    }
    SIM_REG(DPORT_PERIP_CLK_EN_REG) = DPORT_UART_CLK_EN;
    SIM_REG(DPORT_PERIP_RST_EN_REG) = 0;
    gpio_levels();
}

bool sim_misc_write(uint32_t addr, uint32_t val)
{
    gpio_dev_t *g = gpio();
    volatile uint32_t *reg = &SIM_REG(addr);

    if (addr == DPORT_PERIP_RST_EN_REG || addr == DPORT_PERIP_CLK_EN_REG) {
        uint32_t rising = val & ~*reg;
        *reg = val;
        if (addr == DPORT_PERIP_RST_EN_REG) {
            static const uint32_t uart[3] = {DPORT_UART_RST, DPORT_UART1_RST, DPORT_UART2_RST};
            static const uint32_t i2s[2] = {DPORT_I2S0_RST, DPORT_I2S1_RST};
            for (int i = 0; i < 3; i++) {
                if (rising & uart[i]) {
                    sim_uart_reset(i);
                }
            }
            for (int i = 0; i < 2; i++) {
                if (rising & i2s[i]) {
                    sim_i2s_reset(i);
                }
            }
        }
        sim_engine_kick();
        return true;
    }

    if (addr - GPIO_BASE < 0x1000) {
        switch (addr) {
        case GPIO_OUT_W1TS_REG:     g->out |= val; break;
        case GPIO_OUT_W1TC_REG:     g->out &= ~val; break;
        case GPIO_OUT1_W1TS_REG:    g->out1.data |= val; break;
        case GPIO_OUT1_W1TC_REG:    g->out1.data &= ~val; break;
        case GPIO_ENABLE_W1TS_REG:  g->enable |= val; break;
        case GPIO_ENABLE_W1TC_REG:  g->enable &= ~val; break;
        case GPIO_ENABLE1_W1TS_REG: g->enable1.data |= val; break;
        case GPIO_ENABLE1_W1TC_REG: g->enable1.data &= ~val; break;
        case GPIO_STATUS_W1TS_REG:  g->status |= val; break;
        case GPIO_STATUS_W1TC_REG:  g->status &= ~val; break;
        case GPIO_STATUS1_W1TS_REG: g->status1.val |= val; break;
        case GPIO_STATUS1_W1TC_REG: g->status1.val &= ~val; break;
        case GPIO_IN_REG:
        case GPIO_IN1_REG:          break;
        default:                    *reg = val; break;
        }
        gpio_levels();
        routes_changed();
        return true;
    }
    if (addr - IOMUX_BASE < 0x1000) {
        *reg = val;
        gpio_levels();
        routes_changed();
        return true;
    }
    if (addr - RTCIO_BASE < 0x400 || addr - SENS_BASE < 0x400) {
        *reg = val;
        sim_dac_update();
        gpio_levels();
        return true;
    }
    return false;
}
