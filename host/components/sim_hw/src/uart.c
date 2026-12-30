/* uart.c - the ESP32's three UART controllers.
 *
 * Modelled: both 128 byte FIFOs, the transmit shift register, baud rate and
 * frame length, all FIFO/timeout/done/break/error/AT-pattern interrupts, RTS/CTS
 * flow control, loopback, break, module reset, pin routing.
 * Not modelled: XON/XOFF, RS485 collision, IrDA and autobaud (the registers
 * exist, but do nothing). */
#include <string.h>
#include "soc/dport_reg.h"
#include "soc/gpio_sig_map.h"
#include "soc/interrupts.h"
#include "soc/uart_periph.h"
#include "soc/uart_reg.h"
#include "soc/uart_struct.h"
#include "sim_hw.h"

#define FIFO_LEN 128
/* When the TX FIFO ran dry only because this PC was slow to run the ISR, the
 * line is treated as if it had never paused, up to this gap. */
#define CATCH_UP_NS 5000000.0

/* The driver empties the RX FIFO with "while not empty, read". Each round takes
 * the chip about 0.1 us, but costs us several page faults, during which more
 * bytes would arrive than are read: the loop would never end. So nothing
 * arrives while the FIFO is being read; the line catches up afterwards. */
#define DRAIN_NS 50000.0

typedef struct {
    uint32_t base;
    uart_dev_t *hw;
    int irq;
    uint32_t clk_bit, rst_bit;

    uint8_t tx[FIFO_LEN], rx[FIFO_LEN];
    uint32_t tx_rd, tx_cnt, rx_rd, rx_cnt;

    bool shifting;          /* a byte is on the TX line */
    uint8_t shift;
    double shift_end;       /* when it will have left */
    double dry_since;       /* TX became idle while the ISR was still to run; 0 = no */
    double brk_end;         /* TX break in progress until; 0 = no */
    bool brk_wanted;

    double rx_next;         /* when the byte now on the RX line is complete; 0 = line idle */
    uint8_t rx_byte;
    double rx_last;         /* end of the last received byte */
    bool rx_flowing;        /* no pause since that byte */
    double rx_credit;       /* bytes that may arrive now, see rx_step() */
    double rx_stepped;      /* time of the previous step */
    double rx_read;         /* when the CPU last read the FIFO */
    uint32_t at_count;
    double at_last;
    bool at_pending;

    int loop_byte;          /* -1, or a looped back byte */
    double frame_ns;        /* one character on the wire */
    double bit_ns;
    uint32_t raw_sticky;    /* latched interrupts */
    int tx_pin, rx_pin;
} uart_t;

static uart_t s_uart[3] = {
    {.base = 0x3ff40000, .irq = ETS_UART0_INTR_SOURCE, .clk_bit = DPORT_UART_CLK_EN, .rst_bit = DPORT_UART_RST},
    {.base = 0x3ff50000, .irq = ETS_UART1_INTR_SOURCE, .clk_bit = DPORT_UART1_CLK_EN, .rst_bit = DPORT_UART1_RST},
    {.base = 0x3ff6e000, .irq = ETS_UART2_INTR_SOURCE, .clk_bit = DPORT_UART2_CLK_EN, .rst_bit = DPORT_UART2_RST},
};

static uart_t *find(uint32_t addr)
{
    for (int i = 0; i < 3; i++) {
        if (addr - s_uart[i].base < 0x1000) {
            return &s_uart[i];
        }
    }
    return NULL;
}

/* Derive the line timing from the registers, as the hardware does. */
static void line_changed(uart_t *u)
{
    uart_dev_t *hw = u->hw;
    double clk = hw->conf0.tick_ref_always_on ? 80e6 : 1e6;
    double div = hw->clk_div.div_int + hw->clk_div.div_frag / 16.0;
    if (div < 1) {
        div = 1;
    }
    double stop = hw->conf0.stop_bit_num == 0 ? 1 : (hw->conf0.stop_bit_num + 1) / 2.0;
    if (hw->rs485_conf.dl1_en) {
        stop += 1;
    }
    double bits = 1 + (hw->conf0.bit_num + 5) + hw->conf0.parity_en + stop;
    u->bit_ns = 1e9 * div / clk;
    u->frame_ns = bits * u->bit_ns;

    sim_uart_status_t *st = &g_pool->uart[u - s_uart];
    st->baud = (uint32_t)(clk / div + 0.5);
    st->data_bits = hw->conf0.bit_num + 5;
    st->parity = hw->conf0.parity_en ? 2 + hw->conf0.parity : 0;
    st->stop_bits_x2 = (uint32_t)(stop * 2);
}

/* Bring every register that software can observe in line with the state. */
static void refresh(uart_t *u)
{
    uart_dev_t *hw = u->hw;
    sim_uart_status_t *st = &g_pool->uart[u - s_uart];
    st->tx_fifo = u->tx_cnt;
    st->rx_fifo = u->rx_cnt;

    uint32_t status = hw->status.val & ~(UART_TXFIFO_CNT_M | UART_RXFIFO_CNT_M | UART_ST_UTX_OUT_M | UART_ST_URX_OUT_M | UART_CTSN_M);
    /* The count fields are 8 bits wide and a full FIFO really reads as 128. */
    status |= (u->tx_cnt << UART_TXFIFO_CNT_S) | (u->rx_cnt << UART_RXFIFO_CNT_S);
    status |= (u->shifting ? 2u : u->brk_end ? 2u : 0u) << UART_ST_UTX_OUT_S;
    status |= (u->rx_next ? 2u : 0u) << UART_ST_URX_OUT_S;
    status |= st->cts ? 0 : UART_CTSN_M;
    hw->status.val = status;
    hw->mem_rx_status.rd_addr = u->rx_rd;
    hw->mem_rx_status.wr_addr = (u->rx_rd + u->rx_cnt) % FIFO_LEN;
    /* What the next FIFO read will return: visible in the pool, not consumed. */
    hw->fifo.val = u->rx_cnt ? u->rx[u->rx_rd] : 0;

    /* These two are levels: they come back after a clear while the condition holds. */
    if (u->rx_cnt && u->rx_cnt >= hw->conf1.rxfifo_full_thrhd) {
        u->raw_sticky |= UART_RXFIFO_FULL_INT_RAW_M;
    }
    if (u->tx_cnt < hw->conf1.txfifo_empty_thrhd || !u->tx_cnt) {
        u->raw_sticky |= UART_TXFIFO_EMPTY_INT_RAW_M;
    }
    hw->int_raw.val = u->raw_sticky;
    hw->int_st.val = u->raw_sticky & hw->int_ena.val;
    sim_irq_level(u->irq, hw->int_st.val != 0);
}

void sim_uart_reset(int n)
{
    uart_t *u = &s_uart[n];
    u->hw = (uart_dev_t *)&SIM_REG(u->base);
    memset((void *)u->hw, 0, sizeof(*u->hw));
    uart_dev_t *hw = u->hw;
    hw->clk_div.div_int = 694;          /* 115200 baud from 80 MHz */
    hw->clk_div.div_frag = 7;
    hw->conf0.val = 0x0800001c;         /* 8N1, APB clock */
    hw->conf1.val = 0x6060;
    hw->idle_conf.val = (10 << 20) | (256 << 10) | 256;
    hw->at_cmd_char.val = 0x32b;
    hw->mem_conf.val = 0x88;
    hw->date = 0x15122500;
    hw->id = 0x500;
    u->tx_rd = u->tx_cnt = u->rx_rd = u->rx_cnt = 0;
    u->shifting = u->brk_wanted = u->at_pending = u->rx_flowing = false;
    u->brk_end = u->dry_since = u->rx_next = u->rx_last = u->at_last = 0;
    u->at_count = 0;
    u->loop_byte = -1;
    u->raw_sticky = 0;
    g_pool->uart[n].cts = 1;
    line_changed(u);
    refresh(u);
}

void sim_uart_routes_changed(void)
{
    for (int i = 0; i < 3; i++) {
        const uart_periph_sig_t *p = uart_periph_signal[i].pins;
        s_uart[i].tx_pin = g_pool->uart[i].tx_pin = sim_gpio_out_pin(p[SOC_UART_TX_PIN_IDX].signal);
        s_uart[i].rx_pin = g_pool->uart[i].rx_pin = sim_gpio_in_pin(p[SOC_UART_RX_PIN_IDX].signal);
    }
}

/* ---- transmit ---- */

static void tx_load(uart_t *u, double start)
{
    uart_dev_t *hw = u->hw;
    if (!u->tx_cnt || u->shifting || u->brk_end) {
        return;
    }
    if (hw->conf0.tx_flow_en && !g_pool->uart[u - s_uart].cts) {
        return;
    }
    u->shift = u->tx[u->tx_rd];
    u->tx_rd = (u->tx_rd + 1) % FIFO_LEN;
    u->tx_cnt--;
    u->shifting = true;
    u->shift_end = start + u->frame_ns;
}

/* True if it stopped to let the receiver take a looped back byte. */
static bool tx_step(uart_t *u, double now)
{
    if (u->loop_byte >= 0) {
        return false;           /* the receiver is held up, and so are we */
    }
    int n = u - s_uart;
    sim_uart_status_t *st = &g_pool->uart[n];
    while (u->shifting && u->shift_end <= now) {
        u->shifting = false;
        st->tx_bytes++;
        if (u->hw->conf0.loopback) {
            u->loop_byte = u->shift;
        }
        if (u->tx_pin >= 0) {
            sim_ring_put(&g_pool->ring[SIM_RING_UART0_TX + n], &u->shift, 1);
        } else {
            st->tx_unrouted++;
        }
        double end = u->shift_end;
        tx_load(u, end);
        refresh(u);
        if (!u->shifting) {
            u->raw_sticky |= UART_TX_DONE_INT_RAW_M;
            /* sim_irq_waiting: software was asked for more, and has not answered yet. */
            u->dry_since = sim_irq_waiting(u->irq) ? end : 0;
        }
        if (u->loop_byte >= 0) {
            return true;
        }
    }
    if (u->brk_wanted && !u->shifting && !u->tx_cnt && !u->brk_end) {
        u->brk_end = now + u->hw->idle_conf.tx_brk_num * u->bit_ns;
        u->brk_wanted = false;
    }
    if (u->brk_end && u->brk_end <= now) {
        u->brk_end = 0;
        u->raw_sticky |= UART_TX_BRK_DONE_INT_RAW_M | UART_TX_BRK_IDLE_DONE_INT_RAW_M;
        tx_load(u, now);
    }
    if (!u->shifting) {
        tx_load(u, now);        /* CTS may have changed */
    }
    return false;
}

/* ---- receive ---- */

static bool rx_source(uart_t *u, uint8_t *b)
{
    int n = u - s_uart;
    if (u->loop_byte >= 0) {
        *b = u->loop_byte;
        u->loop_byte = -1;
        return true;
    }
    if (u->hw->conf0.loopback || u->rx_pin < 0) {
        return false;           /* nothing is connected to the receiver; the bytes wait outside */
    }
    return sim_ring_pull(&g_pool->ring[SIM_RING_UART0_RX + n], b, 1) ||
           sim_ring_pull(&g_pool->ring[SIM_RING_UART0_RXNET + n], b, 1);
}

static void at_detect(uart_t *u, uint8_t b, double t)
{
    uart_dev_t *hw = u->hw;
    if (!hw->at_cmd_char.at_char_num) {
        return;
    }
    u->at_pending = false;
    if (b == hw->at_cmd_char.data) {
        double gap = t - u->at_last;
        u->at_count = u->at_count && gap <= hw->at_cmd_gaptout.rx_gap_tout * 12.5 + u->frame_ns ? u->at_count + 1 : 1;
        u->at_last = t;
        u->at_pending = u->at_count == hw->at_cmd_char.at_char_num;
    } else {
        u->at_count = 0;
    }
}

static void rx_step(uart_t *u, double now)
{
    int n = u - s_uart;
    uart_dev_t *hw = u->hw;
    sim_uart_status_t *st = &g_pool->uart[n];

    /* Bytes held back for an ISR are made up for, but at no more than twice the
     * line rate. All at once they would fill the driver's event queue before the
     * app's task gets a turn, which no real wire could do. */
    double room = 200000 / u->frame_ns;
    u->rx_credit += 2 * (now - u->rx_stepped) / u->frame_ns;
    u->rx_stepped = now;
    if (u->rx_credit > (room > 1 ? room : 1)) {
        u->rx_credit = room > 1 ? room : 1;
    }

    for (;;) {
        if (!u->rx_next) {
            if (hw->conf1.rx_flow_en && u->rx_cnt >= hw->conf1.rx_flow_thrhd) {
                u->rx_flowing = false;
                break;          /* RTS is off: the other side holds back */
            }
            bool looped = u->loop_byte >= 0;
            if (!rx_source(u, &u->rx_byte)) {
                u->rx_flowing = false;
                break;
            }
            /* Back to back with the previous byte if there was no pause between
             * them. A writer outside gets some slack to come up with the next. */
            double start = now - u->rx_last < (u->rx_flowing ? CATCH_UP_NS : 200000) ? u->rx_last : now;
            u->rx_flowing = true;
            u->rx_next = looped ? now : start + u->frame_ns;
        }
        if (u->rx_next > now || (!u->hw->conf0.loopback && (now - u->rx_read < DRAIN_NS || sim_irq_active(u->irq)))) {
            break;
        }
        if (!hw->conf0.loopback) {
            if (u->rx_credit < 1) {
                break;
            }
            u->rx_credit -= 1;
        }
        if (u->rx_cnt == FIFO_LEN) {
            if (sim_irq_waiting(u->irq)) {
                break;          /* the ISR is on its way: hold time still, and catch up later */
            }
            st->rx_overflows++;
            u->raw_sticky |= UART_RXFIFO_OVF_INT_RAW_M;
        } else {
            u->rx[(u->rx_rd + u->rx_cnt) % FIFO_LEN] = u->rx_byte;
            u->rx_cnt++;
            st->rx_bytes++;
        }
        sim_ring_put(&g_pool->ring[SIM_RING_UART0_RXLOG + n], &u->rx_byte, 1);
        u->rx_last = u->rx_next;
        u->rx_next = 0;
        at_detect(u, u->rx_byte, u->rx_last);
        refresh(u);
        if (u->rx_cnt >= hw->conf1.rxfifo_full_thrhd && sim_irq_waiting(u->irq)) {
            break;              /* likewise: the ISR gets to run before more arrives */
        }
    }

    if (hw->conf1.rx_tout_en && u->rx_cnt && !u->rx_next && !u->rx_flowing) {
        double bits = hw->conf0.tick_ref_always_on ? hw->conf1.rx_tout_thrhd * 8.0 : hw->conf1.rx_tout_thrhd / 10.0;
        if (now - u->rx_last >= bits * u->bit_ns) {
            u->raw_sticky |= UART_RXFIFO_TOUT_INT_RAW_M;
        }
    }
    if (u->at_pending && now - u->at_last >= hw->at_cmd_postcnt.post_idle_num * 12.5) {
        u->at_pending = false;
        u->at_count = 0;
        u->raw_sticky |= UART_AT_CMD_CHAR_DET_INT_RAW_M;
    }
}

void sim_uart_step(uint64_t now_ns, bool *busy)
{
    double now = (double)now_ns;
    for (int i = 0; i < 3; i++) {
        uart_t *u = &s_uart[i];
        g_pool->uart[i].enabled = sim_periph_clocked(u->clk_bit, u->rst_bit);
        if (!g_pool->uart[i].enabled) {
            continue;
        }
        bool more;
        do {
            more = tx_step(u, now);
            rx_step(u, now);
        } while (more);
        refresh(u);
        *busy |= u->shifting || u->brk_end || u->rx_next || u->tx_cnt || u->at_pending ||
                 (u->rx_cnt && u->hw->conf1.rx_tout_en && !(u->raw_sticky & UART_RXFIFO_TOUT_INT_RAW_M));
    }
}

/* ---- register side effects ---- */

bool sim_uart_read(uint32_t addr, uint32_t *val)
{
    uart_t *u = find(addr);
    if (!u || addr != u->base) {
        return false;           /* no other register has read side effects */
    }
    *val = 0;
    if (u->rx_cnt) {
        *val = u->rx[u->rx_rd];
        u->rx_rd = (u->rx_rd + 1) % FIFO_LEN;
        u->rx_cnt--;
        u->rx_read = (double)sim_now_ns();
        refresh(u);
    }
    return true;
}

bool sim_uart_write(uint32_t addr, uint32_t val)
{
    uart_t *u = find(addr);
    if (!u) {
        return false;
    }
    uart_dev_t *hw = u->hw;
    uint32_t old = SIM_REG(addr);
    switch (addr - u->base) {
    case 0x00: /* FIFO */
        if (u->tx_cnt < FIFO_LEN) {
            u->tx[(u->tx_rd + u->tx_cnt) % FIFO_LEN] = (uint8_t)val;
            u->tx_cnt++;
        }
        if (!u->shifting) {
            double now = (double)sim_now_ns();
            tx_load(u, u->dry_since && now - u->dry_since < CATCH_UP_NS ? u->dry_since : now);
            u->dry_since = 0;
            sim_engine_kick();
        }
        break;
    case 0x04: /* INT_RAW, INT_ST and STATUS are read only */
    case 0x08:
    case 0x1c:
        return true;
    case 0x10: /* INT_CLR */
        u->raw_sticky &= ~val;
        break;
    case 0x20: /* CONF0 */
        SIM_REG(addr) = val;
        if (val & UART_TXFIFO_RST_M) {
            u->tx_cnt = 0;
        }
        if (val & UART_RXFIFO_RST_M) {
            u->rx_cnt = u->rx_rd = 0;
        }
        if ((val & ~old) & UART_TXD_BRK_M) {
            u->brk_wanted = true;
            sim_engine_kick();
        }
        line_changed(u);
        break;
    default:
        SIM_REG(addr) = val;
        if (&SIM_REG(addr) == &hw->clk_div.val || &SIM_REG(addr) == &hw->rs485_conf.val) {
            line_changed(u);
        }
        break;
    }
    refresh(u);
    return true;
}

/* Called from the control channel with the hw lock held. */
const char *sim_uart_inject_error(int n, const char *kind)
{
    uart_t *u = &s_uart[n];
    if (!strcmp(kind, "break")) {
        u->raw_sticky |= UART_BRK_DET_INT_RAW_M;
    } else if (!strcmp(kind, "parity")) {
        u->raw_sticky |= UART_PARITY_ERR_INT_RAW_M;
    } else if (!strcmp(kind, "frame")) {
        u->raw_sticky |= UART_FRM_ERR_INT_RAW_M;
    } else if (!strcmp(kind, "overflow")) {
        u->raw_sticky |= UART_RXFIFO_OVF_INT_RAW_M;
    } else {
        return "kind must be break, parity, frame or overflow";
    }
    refresh(u);
    return NULL;
}
