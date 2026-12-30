/* i2s.c - the ESP32's two I2S controllers with their DMA engines, and the
 * route from I2S0 into the internal DACs.
 *
 * The DMA engine walks the same linked list of descriptors in (simulated) DRAM
 * that the chip would, at the rate set by the clock registers, and raises
 * out_eof / in_suc_eof when a buffer is done.
 * Not modelled: PDM, camera/LCD parallel modes, slave clocks (slave mode runs
 * from the internal divider), and the 64 word FIFO between DMA and the pins. */
#include <string.h>
#include "rom/lldesc.h"
#include "soc/dport_reg.h"
#include "soc/i2s_periph.h"
#include "soc/i2s_struct.h"
#include "soc/interrupts.h"
#include "sim_hw.h"

#define EV_IN_DONE      (1u << 8)
#define EV_IN_SUC_EOF   (1u << 9)
#define EV_OUT_DONE     (1u << 11)
#define EV_OUT_EOF      (1u << 12)
#define EV_IN_DSCR_ERR  (1u << 13)
#define EV_OUT_DSCR_ERR (1u << 14)
#define EV_IN_DSCR_EMPTY (1u << 15)
#define EV_OUT_TOTAL_EOF (1u << 16)

typedef struct {
    bool active;            /* the link has been started */
    uint32_t desc;          /* descriptor in use, 0 = none */
    uint32_t pos;           /* bytes done in it */
    uint32_t since_eof;     /* RX: bytes since the last in_suc_eof */
    double due;             /* fractional bytes owed to the clock */
    double credit;          /* how many of them may go out now, see advance() */
    uint64_t last;          /* time of the last step, 0 = not running */
} dma_t;

typedef struct {
    uint32_t base;
    i2s_dev_t *hw;
    int irq;
    uint32_t clk_bit, rst_bit;
    dma_t out, in;
} i2s_t;

static i2s_t s_i2s[2] = {
    {.base = 0x3ff4f000, .irq = ETS_I2S0_INTR_SOURCE, .clk_bit = DPORT_I2S0_CLK_EN, .rst_bit = DPORT_I2S0_RST},
    {.base = 0x3ff6d000, .irq = ETS_I2S1_INTR_SOURCE, .clk_bit = DPORT_I2S1_CLK_EN, .rst_bit = DPORT_I2S1_RST},
};

uint32_t g_sim_apll_hz;

static void refresh(i2s_t *s)
{
    s->hw->int_st.val = s->hw->int_raw.val & s->hw->int_ena.val;
    sim_irq_level(s->irq, s->hw->int_st.val != 0);
}

static void raise_ev(i2s_t *s, uint32_t ev)
{
    s->hw->int_raw.val |= ev;
    refresh(s);
}

void sim_i2s_reset(int n)
{
    i2s_t *s = &s_i2s[n];
    s->hw = (i2s_dev_t *)&SIM_REG(s->base);
    memset((void *)s->hw, 0, sizeof(*s->hw));
    s->hw->clkm_conf.clkm_div_num = 4;
    s->hw->sample_rate_conf.val = (16 << 18) | (16 << 12) | (6 << 6) | 6;
    s->hw->conf.val = (1 << 8) | (1 << 9);
    s->hw->lc_conf.val = 0x100;
    memset(&s->out, 0, sizeof(s->out));
    memset(&s->in, 0, sizeof(s->in));
    refresh(s);
}

static bool in_dram(uint32_t addr, uint32_t len)
{
    return addr >= SIM_DRAM_BASE && len <= SIM_DRAM_SIZE && addr - SIM_DRAM_BASE <= SIM_DRAM_SIZE - len;
}

/* Is this a descriptor the DMA engine can use right now? */
static bool desc_ok(i2s_t *s, uint32_t addr)
{
    if ((addr & 3) || !in_dram(addr, sizeof(lldesc_t))) {
        return false;
    }
    const volatile lldesc_t *d = (void *)(uintptr_t)addr;
    if (s->hw->lc_conf.check_owner && !d->owner) {
        return false;
    }
    return in_dram((uint32_t)(uintptr_t)d->buf, d->size);
}

typedef struct {
    double ws;              /* frames per second */
    uint32_t bits;
    uint32_t channels;
    uint32_t dma_bytes;     /* DMA bytes per frame */
} rate_t;

static rate_t get_rate(i2s_t *s, bool tx)
{
    i2s_dev_t *hw = s->hw;
    rate_t r;
    double sclk = hw->clkm_conf.clka_en ? g_sim_apll_hz : 160e6;
    double div = hw->clkm_conf.clkm_div_num;
    if (hw->clkm_conf.clkm_div_a) {
        div += (double)hw->clkm_conf.clkm_div_b / hw->clkm_conf.clkm_div_a;
    }
    uint32_t bck_div = tx ? hw->sample_rate_conf.tx_bck_div_num : hw->sample_rate_conf.rx_bck_div_num;
    uint32_t fifo = tx ? hw->fifo_conf.tx_fifo_mod : hw->fifo_conf.rx_fifo_mod;
    double bck = div >= 1 && bck_div ? sclk / div / bck_div : 0;
    r.bits = tx ? hw->sample_rate_conf.tx_bits_mod : hw->sample_rate_conf.rx_bits_mod;
    r.channels = fifo & 1 ? 1 : 2;
    uint32_t slot = fifo & 2 ? 32 : 16;
    /* With the DAC attached, one BCK is a whole conversion for one channel. */
    r.ws = hw->conf2.lcd_en ? bck / 2 : bck / (2 * slot);
    r.dma_bytes = slot / 8 * r.channels;
    return r;
}

/* Bytes the clock has made due since the last call.
 *
 * When Linux has kept us waiting there is time to make up for. Doing that at
 * once would drain all DMA buffers before the app gets a chance to refill them,
 * so the DMA runs at up to twice its speed until it is back on schedule. */
static uint32_t advance(dma_t *d, uint64_t now, double bytes_per_s, uint32_t unit)
{
    if (!d->last) {
        d->last = now;
        d->due = d->credit = 0;
        return 0;
    }
    double elapsed = (now - d->last) * 1e-9;
    d->last = now;
    d->due += elapsed * bytes_per_s;
    d->credit += 2 * elapsed * bytes_per_s;
    if (d->due > bytes_per_s * 0.1) {       /* never try to make up for more than 100 ms */
        d->due = bytes_per_s * 0.1;
    }
    if (d->credit > bytes_per_s * 0.002) {
        d->credit = bytes_per_s * 0.002;
    }
    return (uint32_t)((d->due < d->credit ? d->due : d->credit) / unit) * unit;
}

/* Finishing a buffer replaces the "last finished descriptor" registers. On the
 * chip that is milliseconds apart; here the ISR may still have to read them. */
static bool isr_behind(i2s_t *s)
{
    return sim_irq_waiting(s->irq) || sim_irq_active(s->irq);
}

/* ---- transmit ---- */

static void emit(i2s_t *s, const uint8_t *p, uint32_t len, const rate_t *r)
{
    int n = s - s_i2s;
    sim_i2s_status_t *st = &g_pool->i2s[n];
    st->tx_bytes += len;
    if (n == 0 && s->hw->conf2.lcd_en) {
        /* The DACs take the high byte of each 16 bit sample. */
        for (uint32_t i = 0; i + r->channels * 2 <= len; i += r->channels * 2) {
            uint8_t out[2];
            out[0] = p[i + 1];
            out[1] = r->channels == 2 ? p[i + 3] : out[0];
            for (int ch = 0; ch < 2; ch++) {
                if (g_pool->dac.enabled & (1u << ch)) {
                    g_pool->dac.level[ch] = out[ch];
                } else {
                    out[ch] = 0;
                }
            }
            sim_ring_put(&g_pool->ring[SIM_RING_DAC], out, 2);
            g_pool->dac.samples++;
        }
        return;
    }
    if (st->dout_pin < 0) {
        return;
    }
    if (r->channels == 1 && r->dma_bytes == 2) {
        /* 16 bit mono: the ESP32 sends the upper half of each word first. */
        uint8_t w[256];
        while (len >= 4) {
            uint32_t m = len > sizeof(w) ? sizeof(w) : len & ~3u;
            for (uint32_t i = 0; i < m; i += 4) {
                w[i] = p[i + 2];
                w[i + 1] = p[i + 3];
                w[i + 2] = p[i];
                w[i + 3] = p[i + 1];
            }
            sim_ring_put(&g_pool->ring[SIM_RING_I2S0_TX + n], w, m);
            p += m;
            len -= m;
        }
        return;
    }
    sim_ring_put(&g_pool->ring[SIM_RING_I2S0_TX + n], p, len);
}

static void out_next(i2s_t *s, uint32_t addr)
{
    dma_t *d = &s->out;
    d->pos = 0;
    d->desc = 0;
    if (!addr) {
        d->active = false;
        raise_ev(s, EV_OUT_TOTAL_EOF);
        return;
    }
    if (!desc_ok(s, addr)) {
        d->active = false;
        g_pool->i2s[s - s_i2s].tx_dma_errors++;
        raise_ev(s, EV_OUT_DSCR_ERR);
        return;
    }
    d->desc = addr;
    s->hw->out_link_dscr = addr;
}

static void tx_step(i2s_t *s, uint64_t now, bool *busy)
{
    i2s_dev_t *hw = s->hw;
    dma_t *d = &s->out;
    sim_i2s_status_t *st = &g_pool->i2s[s - s_i2s];
    st->dac_mode = hw->conf2.lcd_en;
    bool on = hw->conf.tx_start && !hw->conf.tx_reset;
    st->tx_running = on;
    if (!on || !d->active) {
        d->last = 0;
        *busy |= on;
        return;
    }
    *busy = true;
    rate_t r = get_rate(s, true);
    st->tx_rate = (uint32_t)(r.ws + 0.5);
    st->tx_bits = r.bits;
    st->tx_channels = r.channels;
    uint32_t unit = r.dma_bytes < 4 ? 4 : r.dma_bytes;
    uint32_t todo = advance(d, now, r.ws * r.dma_bytes, unit);
    while (todo && d->active && d->desc) {
        volatile lldesc_t *desc = (void *)(uintptr_t)d->desc;
        uint32_t len = desc->length;
        if (d->pos >= len) {
            if (isr_behind(s)) {
                break;
            }
            uint32_t self = d->desc, next = (uint32_t)(uintptr_t)desc->qe.stqe_next;
            bool eof = desc->eof;
            if (hw->lc_conf.out_auto_wrback) {
                desc->owner = 0;
            }
            if (eof) {
                hw->out_eof_des_addr = self;
                hw->out_eof_bfr_des_addr = (uint32_t)(uintptr_t)desc->buf;
            }
            out_next(s, next);
            raise_ev(s, EV_OUT_DONE | (eof ? EV_OUT_EOF : 0));
            if (len) {
                continue;
            }
            break;
        }
        uint32_t n = len - d->pos < todo ? len - d->pos : todo;
        emit(s, (const uint8_t *)desc->buf + d->pos, n, &r);
        d->pos += n;
        d->due -= n;
        d->credit -= n;
        todo -= n;
    }
}

/* ---- receive ---- */

static void in_next(i2s_t *s, uint32_t addr)
{
    dma_t *d = &s->in;
    d->pos = 0;
    d->desc = 0;
    if (!addr || !desc_ok(s, addr)) {
        d->active = false;
        raise_ev(s, addr ? EV_IN_DSCR_ERR : EV_IN_DSCR_EMPTY);
        return;
    }
    d->desc = addr;
    s->hw->in_link_dscr = addr;
}

static void rx_step(i2s_t *s, uint64_t now, bool *busy)
{
    int n = s - s_i2s;
    i2s_dev_t *hw = s->hw;
    dma_t *d = &s->in;
    sim_i2s_status_t *st = &g_pool->i2s[n];
    bool on = hw->conf.rx_start && !hw->conf.rx_reset;
    st->rx_running = on;
    if (!on || !d->active) {
        d->last = 0;
        *busy |= on;
        return;
    }
    *busy = true;
    rate_t r = get_rate(s, false);
    st->rx_rate = (uint32_t)(r.ws + 0.5);
    st->rx_bits = r.bits;
    st->rx_channels = r.channels;
    uint32_t unit = r.dma_bytes < 4 ? 4 : r.dma_bytes;
    uint32_t todo = advance(d, now, r.ws * r.dma_bytes, unit);
    while (todo && d->active && d->desc) {
        volatile lldesc_t *desc = (void *)(uintptr_t)d->desc;
        uint32_t eof_at = hw->rx_eof_num * 4;
        bool eof = eof_at && d->since_eof >= eof_at;
        if (d->pos >= desc->size || eof) {
            if (isr_behind(s)) {
                break;
            }
            uint32_t self = d->desc, next = (uint32_t)(uintptr_t)desc->qe.stqe_next;
            desc->length = d->pos;
            desc->eof = eof;
            desc->owner = 0;
            if (eof) {
                hw->in_eof_des_addr = self;
                d->since_eof = 0;
            }
            in_next(s, next);
            raise_ev(s, EV_IN_DONE | (eof ? EV_IN_SUC_EOF : 0));
            continue;
        }
        uint32_t m = desc->size - d->pos < todo ? desc->size - d->pos : todo;
        if (eof_at && m > eof_at - d->since_eof) {
            m = eof_at - d->since_eof;
        }
        uint8_t *dst = (uint8_t *)desc->buf + d->pos;
        uint32_t got = 0;
        if (st->din_pin >= 0 && st->din_pin == st->dout_pin) {
            /* Both on one pin: we hear ourselves. The data went into our own TX
             * ring just before. (conf.sig_loopback only shares the clocks.) */
            static uint32_t pos[2];
            got = sim_ring_peek(&g_pool->ring[SIM_RING_I2S0_TX + n], &pos[n], dst, m, NULL);
        } else if (st->din_pin >= 0) {
            got = sim_ring_pull(&g_pool->ring[SIM_RING_I2S0_RX + n], dst, m);
            got += sim_ring_pull(&g_pool->ring[SIM_RING_I2S0_RXNET + n], dst + got, m - got);
        }
        memset(dst + got, 0, m - got);      /* a silent microphone */
        st->rx_bytes += m;
        d->pos += m;
        d->since_eof += m;
        d->due -= m;
        d->credit -= m;
        todo -= m;
    }
}

void sim_i2s_step(uint64_t now, bool *busy)
{
    for (int i = 0; i < 2; i++) {
        i2s_t *s = &s_i2s[i];
        if (!sim_periph_clocked(s->clk_bit, s->rst_bit)) {
            g_pool->i2s[i].tx_running = g_pool->i2s[i].rx_running = 0;
            continue;
        }
        tx_step(s, now, busy);
        rx_step(s, now, busy);
    }
}

/* ---- register side effects ---- */

bool sim_i2s_write(uint32_t addr, uint32_t val)
{
    i2s_t *s = addr - s_i2s[0].base < 0x1000 ? &s_i2s[0] : addr - s_i2s[1].base < 0x1000 ? &s_i2s[1] : NULL;
    if (!s) {
        return false;
    }
    i2s_dev_t *hw = s->hw;
    volatile uint32_t *reg = &SIM_REG(addr);
    if (reg == &hw->int_raw.val || reg == &hw->int_st.val ||
            reg == &hw->out_eof_des_addr || reg == &hw->in_eof_des_addr) {
        return true;            /* read only */
    }
    if (reg == &hw->int_clr.val) {
        hw->int_raw.val &= ~val;
        refresh(s);
        return true;
    }
    *reg = val;
    if (reg == &hw->int_ena.val) {
        refresh(s);
    } else if (reg == &hw->out_link.val) {
        if (hw->out_link.stop) {
            s->out.active = false;
        }
        if (hw->out_link.start) {
            s->out = (dma_t) {.active = true};
            out_next(s, 0x3ff00000u | hw->out_link.addr);
        }
        hw->out_link.start = hw->out_link.stop = hw->out_link.restart = 0;
        sim_engine_kick();
    } else if (reg == &hw->in_link.val) {
        if (hw->in_link.stop) {
            s->in.active = false;
        }
        if (hw->in_link.start) {
            s->in = (dma_t) {.active = true};
            in_next(s, 0x3ff00000u | hw->in_link.addr);
        }
        hw->in_link.start = hw->in_link.stop = hw->in_link.restart = 0;
        sim_engine_kick();
    } else if (reg == &hw->lc_conf.val) {
        if (hw->lc_conf.out_rst) {
            memset(&s->out, 0, sizeof(s->out));
        }
        if (hw->lc_conf.in_rst) {
            memset(&s->in, 0, sizeof(s->in));
        }
    } else if (reg == &hw->conf.val) {
        sim_engine_kick();
    } else if (reg == &hw->conf2.val) {
        sim_dac_update();
    }
    return true;
}
