/* uart_wrapper.h
 *
 * UART driver wrapper providing non-blocking Tx/Rx with static ring buffers.
 *
 *  TX path:  uart_tx() passes data directly to the UART driver's internal TX
 *            FIFO via uart_write_bytes().  The driver is installed with a 4 KB
 *            TX buffer so the call returns immediately without waiting for the
 *            UART hardware to finish sending.
 *
 *  RX path:  A background task reads bytes from the UART hardware FIFO and
 *            stores them in a static 4 KB ring buffer.  uart_rx() copies
 *            available bytes out of that buffer without blocking.
 */
#ifndef UART_WRAPPER_H
#define UART_WRAPPER_H

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialise the UART peripheral, install the driver, and start the
 *        background RX-collect task.
 *
 * Must be called once from app_main() before any uart_tx() / uart_rx() call.
 */
void uart_main(void);

/**
 * @brief Send data over UART.
 *
 * Passes @p data directly to the UART driver via uart_write_bytes().  Because
 * the driver is installed with a 4 KB TX FIFO the call is non-blocking for
 * payloads that fit in the FIFO; the hardware drains it in the background.
 *
 * @param[in] data  Pointer to the bytes to send.  Must not be NULL.
 * @param[in] len   Number of bytes to send.
 *
 * @return Number of bytes accepted by the driver, or 0 on error.
 */
size_t uart_tx(const uint8_t *data, size_t len);

/**
 * @brief Read bytes that have been received from the UART.
 *
 * Copies up to @p max_len bytes from the static RX ring buffer into @p buf.
 * Returns immediately; if no data is available *bytes_read is set to 0.
 *
 * @param[out] buf        Destination buffer.  Must not be NULL.
 * @param[in]  max_len    Capacity of @p buf.
 * @param[out] bytes_read Number of bytes copied into @p buf.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG if any pointer is NULL or
 *         max_len is 0.
 */
esp_err_t uart_rx(uint8_t *buf, size_t max_len, size_t *bytes_read);

#ifdef __cplusplus
}
#endif

#endif /* UART_WRAPPER_H */
