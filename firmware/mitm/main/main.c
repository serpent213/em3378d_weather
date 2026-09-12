/*
 * EM3378D diagnostic bridge.
 *
 * The station-facing UART and Lierda control pins are handled locally. Complete
 * Emax protocol frames are carried as hexadecimal records over USB Serial/JTAG;
 * a host program supplies the UDP connection to the original server.
 */

#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "driver/usb_serial_jtag.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define MCU_UART       UART_NUM_1
#define MCU_UART_RX    GPIO_NUM_4
#define MCU_UART_TX    GPIO_NUM_5
#define PIN_RGB        GPIO_NUM_8
#define PIN_NREADY     GPIO_NUM_10
#define PIN_NLINK      GPIO_NUM_11

#define MCU_BAUD       9600
#define UART_BUF       2048
#define UART_CHUNK     256
#define AT_LINE_MAX    256
#define FRAME_MAX      512
#define USB_LINE_MAX   (FRAME_MAX * 2 + 64)
#define IDLE_FLUSH_MS  50

/* The original module's station MAC, as printed on its sticker. The Emax cloud
 * keys its replies to this value (protocol.md, "Cloud location selection"), so
 * the capture rig must present the MAC of the module it replaces. Set it to
 * your own unit's before flashing. */
#define LIERDA_MAC_STR "009569EA21BA"

typedef enum {
    ST_DATA = 0,
    ST_WAIT_A,
    ST_AT,
} uart_state_t;

static SemaphoreHandle_t s_usb_mu;
static uart_state_t s_state = ST_DATA;
static int64_t s_wait_a_deadline_us;
static int64_t s_last_host_us;
static bool s_host_online;

static int64_t now_us(void)
{
    return esp_timer_get_time();
}

static void usb_write_all(const char *data, size_t len)
{
    if (!s_usb_mu) {
        return;
    }
    xSemaphoreTake(s_usb_mu, portMAX_DELAY);
    size_t written = 0;
    while (written < len) {
        int n = usb_serial_jtag_write_bytes(data + written, len - written,
                                            pdMS_TO_TICKS(100));
        if (n <= 0) {
            break;
        }
        written += (size_t)n;
    }
    xSemaphoreGive(s_usb_mu);
}

static void usb_event(const char *fmt, ...)
{
    char line[USB_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    size_t len = (size_t)n;
    if (len > sizeof(line) - 2) {
        len = sizeof(line) - 2;
    }
    line[len++] = '\n';
    usb_write_all(line, len);
}

static void usb_hex_event(const char *kind, const uint8_t *data, size_t len)
{
    char line[USB_LINE_MAX];
    int n = snprintf(line, sizeof(line), "@%s %lld ", kind, (long long)now_us());
    if (n < 0 || (size_t)n >= sizeof(line)) {
        return;
    }
    size_t pos = (size_t)n;
    for (size_t i = 0; i < len && pos + 2 < sizeof(line); i++) {
        static const char hex[] = "0123456789abcdef";
        line[pos++] = hex[data[i] >> 4];
        line[pos++] = hex[data[i] & 0x0f];
    }
    line[pos++] = '\n';
    usb_write_all(line, pos);
}

static void nlink_update(void)
{
    /* Verified on this console: low means linked. */
    gpio_set_level(PIN_NLINK, s_host_online ? 0 : 1);
    usb_event("@PIN %lld nLink=%d", (long long)now_us(), s_host_online ? 0 : 1);
}

static void pins_init(void)
{
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << PIN_RGB) | (1ULL << PIN_NREADY) |
                        (1ULL << PIN_NLINK),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    gpio_set_level(PIN_RGB, 0);
    gpio_set_level(PIN_NREADY, 1);
    gpio_set_level(PIN_NLINK, 1);
}

static void module_start_sequence(void)
{
    gpio_set_level(PIN_NREADY, 0);
    gpio_set_level(PIN_NLINK, 1);
    usb_event("@PIN %lld nReady=0 nLink=1", (long long)now_us());
    vTaskDelay(pdMS_TO_TICKS(2500));
    nlink_update();
}

static void mcu_write(const void *data, size_t len)
{
    usb_hex_event("UART_TX", data, len);
    uart_write_bytes(MCU_UART, data, len);
}

static void mcu_write_str(const char *text)
{
    mcu_write(text, strlen(text));
}

static void enter_data(void)
{
    s_state = ST_DATA;
    usb_event("@STATE %lld DATA", (long long)now_us());
}

static void enter_wait_a(void)
{
    s_state = ST_WAIT_A;
    s_wait_a_deadline_us = now_us() + 3000000;
    mcu_write("a", 1);
    usb_event("@STATE %lld WAIT_A", (long long)now_us());
}

static void enter_at(void)
{
    s_state = ST_AT;
    mcu_write_str("+ok\r\n\r\n");
    usb_event("@STATE %lld AT", (long long)now_us());
}

static void str_upper(char *text)
{
    for (; *text; text++) {
        *text = (char)toupper((unsigned char)*text);
    }
}

static void handle_at_line(char *line)
{
    while (*line == ' ' || *line == '\t') {
        line++;
    }
    size_t len = strlen(line);
    while (len && (line[len - 1] == ' ' || line[len - 1] == '\t')) {
        line[--len] = '\0';
    }
    if (!len) {
        return;
    }

    usb_event("@AT_RX %lld %s", (long long)now_us(), line);
    char command[AT_LINE_MAX];
    strncpy(command, line, sizeof(command) - 1);
    command[sizeof(command) - 1] = '\0';
    str_upper(command);

    if (strcmp(command, "AT+ENTM") == 0) {
        mcu_write_str("+ok\r\n\r\n");
        return;
    }
    if (strcmp(command, "AT+Z") == 0) {
        mcu_write_str("+ok\r\n\r\n");
        gpio_set_level(PIN_NREADY, 1);
        gpio_set_level(PIN_NLINK, 1);
        usb_event("@PIN %lld nReady=1 nLink=1", (long long)now_us());
        vTaskDelay(pdMS_TO_TICKS(80));
        module_start_sequence();
        enter_data();
        return;
    }
    if (strcmp(command, "AT") == 0 || strcmp(command, "AT+") == 0) {
        mcu_write_str("+ok\r\n\r\n");
    } else if (strcmp(command, "AT+WMODE") == 0) {
        mcu_write_str("+ok=STA\r\n\r\n");
    } else if (strcmp(command, "AT+WSLK") == 0) {
        mcu_write_str("+ok=Linked\r\n\r\n");
    } else if (strcmp(command, "AT+WSLQ") == 0 || strcmp(command, "AT+WSLQ?") == 0) {
        mcu_write_str("+ok=100\r\n\r\n");
    } else if (strcmp(command, "AT+WANN") == 0) {
        mcu_write_str("+ok=DHCP,192.168.1.80,255.255.255.0,192.168.1.1\r\n\r\n");
    } else if (strcmp(command, "AT+MAC") == 0 || strcmp(command, "AT+WSMAC") == 0) {
        mcu_write_str("+ok=" LIERDA_MAC_STR "\r\n\r\n");
    } else if (strcmp(command, "AT+VER") == 0) {
        mcu_write_str("+ok=V1.00_50006\r\n\r\n");
    } else if (strcmp(command, "AT+NETP") == 0) {
        mcu_write_str("+ok=UDP,CLIENT,10000,CONNECT.EMAXLIFE.NET\r\n\r\n");
    } else if (strcmp(command, "AT+UART") == 0) {
        mcu_write_str("+ok=9600,8,1,NONE,NFC\r\n\r\n");
    } else if (strcmp(command, "AT+WSSSID") == 0) {
        mcu_write_str("+ok=WLAN\r\n\r\n");
    } else {
        mcu_write_str("+ok\r\n\r\n");
    }
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    c = (char)tolower((unsigned char)c);
    return (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
}

static int decode_hex(const char *text, uint8_t *out, size_t out_size)
{
    size_t len = strlen(text);
    if (!len || (len & 1) || len / 2 > out_size) {
        return -1;
    }
    for (size_t i = 0; i < len / 2; i++) {
        int hi = hex_nibble(text[i * 2]);
        int lo = hex_nibble(text[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return -1;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return (int)(len / 2);
}

static void handle_usb_line(char *line)
{
    s_last_host_us = now_us();
    if (strcmp(line, "@PING") == 0) {
        usb_event("@PONG %lld", (long long)now_us());
        return;
    }
    if (strcmp(line, "@ONLINE 1") == 0 || strcmp(line, "@ONLINE 0") == 0) {
        bool online = line[8] == '1';
        if (online != s_host_online) {
            s_host_online = online;
            nlink_update();
        }
        return;
    }
    static const char prefix[] = "@CLOUD_RX ";
    if (strncmp(line, prefix, sizeof(prefix) - 1) == 0) {
        uint8_t frame[FRAME_MAX];
        int len = decode_hex(line + sizeof(prefix) - 1, frame, sizeof(frame));
        if (len < 0) {
            usb_event("@ERROR %lld invalid_CLOUD_RX", (long long)now_us());
            return;
        }
        mcu_write(frame, (size_t)len);
        return;
    }
    if (*line) {
        usb_event("@ERROR %lld unknown_command", (long long)now_us());
    }
}

static void usb_task(void *arg)
{
    (void)arg;
    char line[USB_LINE_MAX];
    size_t line_len = 0;
    uint8_t chunk[128];

    while (1) {
        int n = usb_serial_jtag_read_bytes(chunk, sizeof(chunk), pdMS_TO_TICKS(100));
        for (int i = 0; i < n; i++) {
            uint8_t byte = chunk[i];
            if (byte == '\r' || byte == '\n') {
                line[line_len] = '\0';
                handle_usb_line(line);
                line_len = 0;
            } else if (line_len < sizeof(line) - 1) {
                line[line_len++] = (char)byte;
            } else {
                line_len = 0;
                usb_event("@ERROR %lld usb_line_too_long", (long long)now_us());
            }
        }
        if (s_host_online && now_us() - s_last_host_us > 5000000) {
            s_host_online = false;
            nlink_update();
            usb_event("@WARN %lld host_heartbeat_timeout", (long long)now_us());
        }
    }
}

static void forward_frame(const uint8_t *frame, size_t len)
{
    if (len >= 20 && frame[1] == '<' && frame[2] == 'W' &&
        frame[len - 2] == 0xcc && frame[len - 1] == '>') {
        uint8_t checksum = 1;
        for (size_t i = 10; i < len - 4; i++) {
            checksum = (uint8_t)(checksum + frame[i]);
        }
        if (checksum != frame[len - 4]) {
            usb_event("@WARN %lld checksum got=%02x expected=%02x",
                      (long long)now_us(), frame[len - 4], checksum);
        }
    } else {
        usb_event("@WARN %lld invalid_envelope", (long long)now_us());
    }
    usb_hex_event("CLOUD_TX", frame, len);
}

static void uart_task(void *arg)
{
    (void)arg;
    uint8_t chunk[UART_CHUNK];
    char line[AT_LINE_MAX];
    int line_len = 0;
    int plus_run = 0;
    uint8_t frame[FRAME_MAX];
    int frame_len = 0;
    bool in_frame = false;

    enter_data();
    while (1) {
        int n = uart_read_bytes(MCU_UART, chunk, sizeof(chunk),
                                pdMS_TO_TICKS(IDLE_FLUSH_MS));
        if (s_state == ST_WAIT_A && now_us() > s_wait_a_deadline_us) {
            usb_event("@WARN %lld WAIT_A_timeout", (long long)now_us());
            enter_data();
            plus_run = 0;
            line_len = 0;
        }
        if (n <= 0) {
            if (s_state == ST_DATA && in_frame && frame_len) {
                usb_event("@WARN %lld partial_frame", (long long)now_us());
                forward_frame(frame, (size_t)frame_len);
                in_frame = false;
                frame_len = 0;
            }
            continue;
        }

        usb_hex_event("UART_RX", chunk, (size_t)n);
        for (int i = 0; i < n; i++) {
            uint8_t byte = chunk[i];

            if (s_state == ST_DATA) {
                if (!in_frame) {
                    if (byte == '+') {
                        if (++plus_run == 3) {
                            plus_run = 0;
                            enter_wait_a();
                        }
                        continue;
                    }
                    if (plus_run) {
                        usb_event("@WARN %lld aborted_plus_run", (long long)now_us());
                        plus_run = 0;
                    }
                    if (byte == '\r' || byte == '\n') {
                        continue;
                    }
                    if (byte == 0xaa) {
                        in_frame = true;
                        frame_len = 0;
                        frame[frame_len++] = byte;
                    } else {
                        usb_event("@WARN %lld loose_data=%02x", (long long)now_us(), byte);
                    }
                    continue;
                }

                if (frame_len < FRAME_MAX) {
                    frame[frame_len++] = byte;
                }
                int expected_len = 0;
                if (frame_len >= 16) {
                    expected_len = 20 + frame[14] + ((int)frame[15] << 8);
                    if (expected_len < 20 || expected_len > FRAME_MAX) {
                        usb_event("@WARN %lld invalid_length=%d",
                                  (long long)now_us(), expected_len);
                        in_frame = false;
                        frame_len = 0;
                        continue;
                    }
                }
                if (expected_len && frame_len == expected_len) {
                    forward_frame(frame, (size_t)frame_len);
                    in_frame = false;
                    frame_len = 0;
                }
                continue;
            }

            if (s_state == ST_WAIT_A) {
                if (byte == 'a' || byte == 'A') {
                    enter_at();
                    plus_run = 0;
                    line_len = 0;
                } else if (byte == '+' && ++plus_run >= 3) {
                    plus_run = 0;
                    enter_at();
                    line_len = 0;
                }
                continue;
            }

            if (byte == 0xaa) {
                enter_data();
                plus_run = 0;
                line_len = 0;
                in_frame = true;
                frame_len = 1;
                frame[0] = byte;
                continue;
            }
            if (byte == '+') {
                if (++plus_run == 3) {
                    plus_run = 0;
                    line_len = 0;
                    enter_wait_a();
                }
                continue;
            }
            if (plus_run) {
                while (plus_run && line_len < AT_LINE_MAX - 1) {
                    line[line_len++] = '+';
                    plus_run--;
                }
            }
            if (byte == '\r' || byte == '\n') {
                if (line_len) {
                    line[line_len] = '\0';
                    handle_at_line(line);
                    line_len = 0;
                }
            } else if (line_len < AT_LINE_MAX - 1) {
                line[line_len++] = (char)byte;
            }
        }
    }
}

void app_main(void)
{
    usb_serial_jtag_driver_config_t usb_config = {
        .tx_buffer_size = 4096,
        .rx_buffer_size = 2048,
    };
    usb_serial_jtag_driver_install(&usb_config);
    s_usb_mu = xSemaphoreCreateMutex();

    uart_config_t uart_config = {
        .baud_rate = MCU_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    uart_driver_install(MCU_UART, UART_BUF * 2, UART_BUF, 0, NULL, 0);
    uart_param_config(MCU_UART, &uart_config);
    uart_set_pin(MCU_UART, MCU_UART_TX, MCU_UART_RX,
                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);

    pins_init();
    usb_event("@BOOT %lld em3378d_mitm_v1", (long long)now_us());
    xTaskCreate(usb_task, "usb", 4096, NULL, 8, NULL);

    vTaskDelay(pdMS_TO_TICKS(200));
    module_start_sequence();
    xTaskCreate(uart_task, "station_uart", 6144, NULL, 10, NULL);
}
