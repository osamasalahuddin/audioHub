/* uart_wrapper.c
 *
 * Non-blocking UART Tx/Rx.
 *
 * Design overview
 * ───────────────
 *  TX path
 *    uart_tx()      – hands data directly to the UART driver's internal TX
 *                    FIFO (uart_write_bytes).  Returns immediately; the driver
 *                    sends the bytes in the background.
 *
 *  RX path
 *    uart_rx_task() – blocks on the UART driver event queue (portMAX_DELAY);
 *                     wakes only when the driver signals UART_DATA, then drains
 *                     all available bytes into a static 4 KB ring buffer
 *    uart_rx()      – copies available bytes out of that buffer to the caller
 *
 * The only statically allocated application buffer is the RX ring buffer.
 * The UART driver's TX FIFO is configured to 4 KB so uart_write_bytes() never
 * blocks for a normal-sized packet.
 */

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "driver/uart.h"
#include "esp_log.h"

#include "uart_wrapper.h"

static const char *TAG = "uart_wrapper";

/* ── Hardware configuration ────────────────────────────────────────────── */

#define UART_WRAPPER_PORT        UART_NUM_2
#define UART_WRAPPER_TXD_PIN     17
#define UART_WRAPPER_RXD_PIN     16
#define UART_WRAPPER_BAUD_RATE   3000000

/* ── Ring buffer sizing ─────────────────────────────────────────────────── */

#define UART_TX_RING_BUF_SIZE   4096u   /* bytes available for queued TX data */
#define UART_RX_RING_BUF_SIZE   4096u   /* bytes available for received data  */

/** Staging buffer size for the RX task (bytes read per uart_read_bytes call). */
#define UART_RX_CHUNK_SIZE      128u

/* ── Task configuration ─────────────────────────────────────────────────── */

#define UART_RX_TASK_STACK_SIZE  2048
#define UART_RX_TASK_PRIORITY    5

/** Number of events the UART driver event queue can hold. */
#define UART_EVENT_QUEUE_SIZE    10

/* ── Static RX ring buffer ──────────────────────────────────────────────── */

static uint8_t         s_rx_buf[UART_RX_RING_BUF_SIZE];
static size_t          s_rx_head  = 0;
static size_t          s_rx_tail  = 0;
static size_t          s_rx_count = 0;
static StaticSemaphore_t s_rx_mutex_storage;
static SemaphoreHandle_t s_rx_mutex;

/* Handle for the UART driver event queue (created by uart_driver_install). */
static QueueHandle_t     s_uart_event_queue;

/* ── Static task storage ────────────────────────────────────────────────── */

static StackType_t  s_rx_task_stack[UART_RX_TASK_STACK_SIZE];
static StaticTask_t s_rx_task_buf;

/* ── Internal ring buffer helpers (caller must hold s_rx_mutex) ─────────── */

/**
 * @brief Write up to @p len bytes from @p src into the RX ring buffer.
 *
 * If the buffer is full, the oldest bytes are overwritten so that the most
 * recent data is always preserved (real-time priority).  A warning is logged
 * when overflow occurs.  Caller must hold s_rx_mutex.
 *
 * @return Number of bytes written (equal to @p len after overflow handling).
 */
static size_t rx_ringbuf_write_locked(const uint8_t *src, size_t len)
{
    size_t space = UART_RX_RING_BUF_SIZE - s_rx_count;
    if (len > space) {
        /* Drop the oldest bytes to make room */
        size_t overflow = len - space;
        s_rx_tail = (s_rx_tail + overflow) % UART_RX_RING_BUF_SIZE;
        s_rx_count -= overflow;
        ESP_LOGW(TAG, "RX ring buffer overflow — dropped %u byte(s)",
                 (unsigned)overflow);
    }
    for (size_t i = 0; i < len; i++) {
        s_rx_buf[s_rx_head] = src[i];
        s_rx_head = (s_rx_head + 1u) % UART_RX_RING_BUF_SIZE;
    }
    s_rx_count += len;
    return len;
}

/**
 * @brief Read up to @p len bytes from the RX ring buffer into @p dst.
 *
 * Caller must hold s_rx_mutex.
 *
 * @return Number of bytes actually read.
 */
static size_t rx_ringbuf_read_locked(uint8_t *dst, size_t len)
{
    if (len > s_rx_count) {
        len = s_rx_count;
    }
    for (size_t i = 0; i < len; i++) {
        dst[i] = s_rx_buf[s_rx_tail];
        s_rx_tail = (s_rx_tail + 1u) % UART_RX_RING_BUF_SIZE;
    }
    s_rx_count -= len;
    return len;
}

/* ── Background tasks ───────────────────────────────────────────────────── */

/**
 * @brief RX collection task.
 *
 * Blocks on the UART driver event queue indefinitely (portMAX_DELAY).
 * Wakes only when the driver posts a UART_DATA event, then drains all
 * available bytes into the static RX ring buffer in UART_RX_CHUNK_SIZE
 * chunks.  Because the task never busy-polls it never starves the idle
 * task and cannot trigger the Task Watchdog Timer.
 */
static void uart_rx_task(void *arg)
{
    uart_event_t event;
    static uint8_t tmp[UART_RX_CHUNK_SIZE];

    for (;;) {
        /* Block until the UART driver signals an event. */
        if (!xQueueReceive(s_uart_event_queue, &event, portMAX_DELAY)) {
            continue;
        }

        if (event.type == UART_DATA) {
            /* Drain all bytes the driver reports as available. */
            size_t remaining = event.size;
            while (remaining > 0) {
                size_t to_read = (remaining < UART_RX_CHUNK_SIZE)
                                 ? remaining : UART_RX_CHUNK_SIZE;
                int r = uart_read_bytes(UART_WRAPPER_PORT, tmp, to_read,
                                        pdMS_TO_TICKS(10));
                if (r <= 0) {
                    break;
                }
                xSemaphoreTake(s_rx_mutex, portMAX_DELAY);
                rx_ringbuf_write_locked(tmp, (size_t)r);
                xSemaphoreGive(s_rx_mutex);
                remaining -= (size_t)r;
            }
        } else if (event.type == UART_FIFO_OVF || event.type == UART_BUFFER_FULL) {
            ESP_LOGW(TAG, "UART driver overflow (event type %d) — flushing",
                     event.type);
            uart_flush_input(UART_WRAPPER_PORT);
            xQueueReset(s_uart_event_queue);
        }
    }
}

/* ── Public API ─────────────────────────────────────────────────────────── */

size_t uart_tx(const uint8_t *data, size_t len)
{
    if (data == NULL || len == 0) {
        return 0;
    }

    int sent = uart_write_bytes(UART_WRAPPER_PORT, data, len);
    if (sent < 0) {
        ESP_LOGE(TAG, "uart_write_bytes error (%d)", sent);
        return 0;
    }

    return (size_t)sent;
}

esp_err_t uart_rx(uint8_t *buf, size_t max_len, size_t *bytes_read)
{
    if (buf == NULL || max_len == 0 || bytes_read == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_rx_mutex, portMAX_DELAY);
    *bytes_read = rx_ringbuf_read_locked(buf, max_len);
    xSemaphoreGive(s_rx_mutex);

    return ESP_OK;
}

void uart_main(void)
{
    const uart_config_t uart_config = {
        .baud_rate  = UART_WRAPPER_BAUD_RATE,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
    };

    /* RX ring buffer mutex — created from static storage, no heap. */
    s_rx_mutex = xSemaphoreCreateMutexStatic(&s_rx_mutex_storage);
    configASSERT(s_rx_mutex != NULL);

    /*
     * rx_buffer_size: driver's internal RX FIFO (4 KB)
     * tx_buffer_size: driver's internal TX FIFO (4 KB) — makes uart_write_bytes
     *                 non-blocking for payloads up to this size
     * queue_size    : UART_EVENT_QUEUE_SIZE — events posted here wake uart_rx_task
     */
    ESP_ERROR_CHECK(uart_driver_install(UART_WRAPPER_PORT,
                                        UART_RX_RING_BUF_SIZE,
                                        UART_TX_RING_BUF_SIZE,
                                        UART_EVENT_QUEUE_SIZE,
                                        &s_uart_event_queue, 0));
    ESP_ERROR_CHECK(uart_param_config(UART_WRAPPER_PORT, &uart_config));
    ESP_ERROR_CHECK(uart_set_pin(UART_WRAPPER_PORT,
                                 UART_WRAPPER_TXD_PIN,
                                 UART_WRAPPER_RXD_PIN,
                                 UART_PIN_NO_CHANGE,
                                 UART_PIN_NO_CHANGE));

    /* RX collect task — blocks on UART event queue, no busy-polling. */
    xTaskCreateStatic(uart_rx_task, "uart_rx",
                      UART_RX_TASK_STACK_SIZE, NULL,
                      UART_RX_TASK_PRIORITY,
                      s_rx_task_stack, &s_rx_task_buf);

    ESP_LOGI(TAG, "UART initialised: port=%d  baud=%d  TX_pin=%d  RX_pin=%d",
             UART_WRAPPER_PORT, UART_WRAPPER_BAUD_RATE,
             UART_WRAPPER_TXD_PIN, UART_WRAPPER_RXD_PIN);
}
