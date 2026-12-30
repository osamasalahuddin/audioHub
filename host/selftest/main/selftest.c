/* The chip's half of the self test; run.py is the other half. Everything runs at
 * the same time, each part in its own task. */
#include <arpa/inet.h>
#include <stdlib.h>
#include <string.h>
#include "driver/dac_continuous.h"
#include "driver/dac_oneshot.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "sys/socket.h"
#include "tcp_audio.h"
#include "udp_audio.h"

static const char *TAG = "selftest";
#define CHECK(name, cond) ESP_LOGI(TAG, "%s: %s", (cond) ? "PASS" : "FAIL", name)

void ap_main(void);

/* I2S1, full duplex, 48 kHz, 32 bit: sends back what it hears. */
static void i2s1_echo(void *arg)
{
    i2s_chan_handle_t tx, rx;
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(48000),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {.mclk = I2S_GPIO_UNUSED, .bclk = 14, .ws = 15, .dout = 13, .din = 35},
    };
    ESP_ERROR_CHECK(i2s_new_channel(&chan, &tx, &rx));
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx, &std));
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx, &std));
    ESP_ERROR_CHECK(i2s_channel_enable(tx));
    ESP_ERROR_CHECK(i2s_channel_enable(rx));
    static uint8_t buf[1920];
    for (;;) {
        size_t n = 0;
        if (i2s_channel_read(rx, buf, sizeof(buf), &n, 1000) == ESP_OK) {
            i2s_channel_write(tx, buf, n, &n, 1000);
        }
    }
}

/* I2S0: counting frames at 44.1 kHz from the audio PLL; then the DACs, which
 * share this controller. */
static void i2s0_then_dac(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(500));     /* run.py wants to hear it from the start */
    i2s_chan_handle_t tx;
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(44100),
        .slot_cfg = I2S_STD_MSB_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {.mclk = I2S_GPIO_UNUSED, .bclk = 26, .ws = 22, .dout = 25, .din = I2S_GPIO_UNUSED},
    };
    std.clk_cfg.clk_src = I2S_CLK_SRC_APLL;
    ESP_ERROR_CHECK(i2s_new_channel(&chan, &tx, NULL));
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx, &std));
    ESP_ERROR_CHECK(i2s_channel_enable(tx));
    static uint32_t frames[512];
    uint32_t count = 0;
    for (int i = 0; i < 44100 * 4 / 512; i++) {
        for (int k = 0; k < 512; k++) {
            frames[k] = ++count;
        }
        size_t n;
        i2s_channel_write(tx, frames, sizeof(frames), &n, portMAX_DELAY);
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    ESP_ERROR_CHECK(i2s_channel_disable(tx));
    ESP_ERROR_CHECK(i2s_del_channel(tx));

    dac_oneshot_handle_t one;
    dac_oneshot_config_t one_cfg = {.chan_id = DAC_CHAN_0};
    ESP_ERROR_CHECK(dac_oneshot_new_channel(&one_cfg, &one));
    ESP_ERROR_CHECK(dac_oneshot_output_voltage(one, 200));
    vTaskDelay(pdMS_TO_TICKS(500));
    ESP_ERROR_CHECK(dac_oneshot_del_channel(one));

    dac_continuous_handle_t dac;
    dac_continuous_config_t cfg = {
        .chan_mask = DAC_CHANNEL_MASK_ALL, .desc_num = 8, .buf_size = 2048, .freq_hz = 44100, .offset = 0,
        .clk_src = DAC_DIGI_CLK_SRC_APLL, .chan_mode = DAC_CHANNEL_MODE_ALTER,
    };
    ESP_ERROR_CHECK(dac_continuous_new_channels(&cfg, &dac));
    ESP_ERROR_CHECK(dac_continuous_enable(dac));
    /* Left counts up, right counts down. The DAC takes the high byte of 16 bit
     * samples; the driver only converts bytes if it is configured to. */
#if CONFIG_DAC_DMA_AUTO_16BIT_ALIGN
    static uint8_t wave[1024];
#define SET(i, v) (wave[i] = (v))
#else
    static uint16_t wave[1024];
#define SET(i, v) (wave[i] = (uint8_t)(v) << 8)
#endif
    for (int i = 0; i < 1024; i += 2) {
        SET(i, i / 2);
        SET(i + 1, 255 - i / 2);
    }
    for (int i = 0; i < 44100 * 2 / 512; i++) {
        size_t n;
        dac_continuous_write(dac, (uint8_t *)wave, sizeof(wave), &n, -1);
    }
    vTaskDelay(pdMS_TO_TICKS(200));
    ESP_ERROR_CHECK(dac_continuous_disable(dac));
    ESP_ERROR_CHECK(dac_continuous_del_channels(dac));
    ESP_LOGI(TAG, "audio done");
    vTaskDelete(NULL);
}

/* UART1 with everything the driver has: loopback, parity, odd frame, pattern. */
static void uart1_checks(void *arg)
{
    uart_config_t cfg = {.baud_rate = 921600, .data_bits = UART_DATA_7_BITS, .parity = UART_PARITY_EVEN,
                         .stop_bits = UART_STOP_BITS_2, .flow_ctrl = UART_HW_FLOWCTRL_DISABLE};
    QueueHandle_t q;
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_1, 4096, 2048, 20, &q, 0));
    ESP_ERROR_CHECK(uart_param_config(UART_NUM_1, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(UART_NUM_1, 18, 19, -1, -1));
    uint32_t baud;
    uart_get_baudrate(UART_NUM_1, &baud);
    CHECK("uart1 baud", baud > 912000 && baud < 931000);
    ESP_ERROR_CHECK(uart_set_loop_back(UART_NUM_1, true));
    static uint8_t out[3000], in[3000];
    for (int i = 0; i < sizeof(out); i++) {
        out[i] = i * 31 + (i >> 8);
    }
    TickType_t t = xTaskGetTickCount();
    uart_write_bytes(UART_NUM_1, out, sizeof(out));
    int n = uart_read_bytes(UART_NUM_1, in, sizeof(in), pdMS_TO_TICKS(2000));
    t = xTaskGetTickCount() - t;
    CHECK("uart1 loopback", n == sizeof(in) && !memcmp(in, out, sizeof(in)));
    CHECK("uart1 pace", t >= pdMS_TO_TICKS(35) && t <= pdMS_TO_TICKS(80));     /* 3000 * 11 bits at 921600 = 36 ms */
    CHECK("uart1 tx done", uart_wait_tx_done(UART_NUM_1, 100) == ESP_OK);
    ESP_ERROR_CHECK(uart_set_loop_back(UART_NUM_1, false));

    ESP_ERROR_CHECK(uart_enable_pattern_det_baud_intr(UART_NUM_1, '+', 3, 9, 0, 0));
    uart_pattern_queue_reset(UART_NUM_1, 4);
    xQueueReset(q);
    ESP_LOGI(TAG, "send +++ now");
    bool pattern = false, brk = false;
    uart_event_t e;
    while (!(pattern && brk) && xQueueReceive(q, &e, pdMS_TO_TICKS(8000))) {
        pattern |= e.type == UART_PATTERN_DET;
        brk |= e.type == UART_BREAK;
    }
    CHECK("uart1 pattern", pattern);
    CHECK("uart1 break", brk);
    ESP_ERROR_CHECK(uart_driver_delete(UART_NUM_1));
    vTaskDelete(NULL);
}

/* GPIO5 follows GPIO4; both edges raise an interrupt. */
static void IRAM_ATTR edge(void *arg)
{
    vTaskNotifyGiveFromISR(arg, NULL);
}

static void gpio_follow(void *arg)
{
    gpio_config_t in = {.pin_bit_mask = 1ull << 4, .mode = GPIO_MODE_INPUT, .pull_up_en = 1,
                        .intr_type = GPIO_INTR_ANYEDGE};
    gpio_config_t out = {.pin_bit_mask = 1ull << 5, .mode = GPIO_MODE_OUTPUT};
    ESP_ERROR_CHECK(gpio_config(&in));
    ESP_ERROR_CHECK(gpio_config(&out));
    CHECK("gpio pull-up", gpio_get_level(4) == 1);
    ESP_ERROR_CHECK(gpio_install_isr_service(0));
    ESP_ERROR_CHECK(gpio_isr_handler_add(4, edge, xTaskGetCurrentTaskHandle()));
    for (;;) {
        gpio_set_level(5, gpio_get_level(4));
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
}

/* A server in the app: echoes TCP and UDP. The port is the simulator's own base
 * port plus 90, so that several self tests can run at once. */
#define ECHO_PORT (atoi(getenv("SIM_PORT_BASE")) + 90)
static int echo_socket(int type)
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(ECHO_PORT)};
    int s = socket(AF_INET, type, 0), one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0) {
        ESP_LOGE(TAG, "bind: errno %d", errno);
    }
    return s;
}

static void udp_echo(void *arg)
{
    int s = echo_socket(SOCK_DGRAM);
    char buf[256];
    for (;;) {
        struct sockaddr_in from;
        socklen_t len = sizeof(from);
        int n = recvfrom(s, buf, sizeof(buf), 0, (struct sockaddr *)&from, &len);
        ESP_LOGI(TAG, "udp from %s", inet_ntoa(from.sin_addr));
        sendto(s, buf, n, 0, (struct sockaddr *)&from, len);
    }
}

static void tcp_echo(void *arg)
{
    int s = echo_socket(SOCK_STREAM);
    listen(s, 2);
    char buf[256];
    for (;;) {
        struct sockaddr_in from;
        socklen_t len = sizeof(from);
        int c = accept(s, (struct sockaddr *)&from, &len), n;
        ESP_LOGI(TAG, "tcp from %s", inet_ntoa(from.sin_addr));
        while ((n = recv(c, buf, sizeof(buf), 0)) > 0) {
            send(c, buf, n, 0);
        }
        ESP_LOGI(TAG, "echo connection over: %s", n == 0 ? "closed" : strerror(errno));
        close(c);
    }
}

void app_main(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());
    xTaskCreate(gpio_follow, "gpio", 4096, NULL, 5, NULL);
    xTaskCreate(i2s1_echo, "i2s1", 4096, NULL, 6, NULL);
    xTaskCreate(i2s0_then_dac, "i2s0", 4096, NULL, 6, NULL);
    xTaskCreate(uart1_checks, "uart1", 4096, NULL, 5, NULL);

    ap_main();
    xTaskCreate(udp_echo, "udp_echo", 4096, NULL, 5, NULL);
    xTaskCreate(tcp_echo, "tcp_echo", 4096, NULL, 5, NULL);
    ESP_ERROR_CHECK(udp_audio_init("192.168.4.2", 12345, "192.168.4.9", 12346));
    udp_audio_task_start();
    tcp_audio_init("192.168.4.2", 12345);

    static uint32_t pcm[640];
    uint32_t count = 0;
    for (;;) {
        for (int i = 0; i < 640; i++) {
            count++;
            pcm[i] = (count & 0xffff) | (~count & 0xffff) << 16;
        }
        udp_queue_audio_data((uint8_t *)pcm, sizeof(pcm));
        tcp_send_audio((uint8_t *)pcm, sizeof(pcm));
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
