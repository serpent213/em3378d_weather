/*
 * EM3378D bridge: the console-facing half.
 *
 * This file stands in for the Lierda LSD4WF-2MD05106 module on the console's
 * UART: it answers the module's AT command set, drives the module's status
 * pins, and once the console is in transparent mode it answers the Emax binary
 * protocol in place of the cloud. Weather comes from, and sensor readings go
 * to, weather_bridge.c over MQTT. Frame encoding and decoding live in
 * lib/em3378d_protocol.c and are shared with the host tests.
 *
 * nanoESP32-C6 wiring (see hardware.md, "The replacement"):
 *   GPIO4  UART RX  <- console MCU TX
 *   GPIO5  UART TX  -> console MCU RX
 *   GPIO8  onboard WS2812
 *   GPIO10 nReady   (Lierda: 0 = started)
 *   GPIO11 nLink    (station input: 0 = Wi-Fi up, observed)
 *
 * Lierda/USR escape (the console sends +++ every ~1.7 s until acknowledged):
 *   console +++  -> module 'a'
 *   console 'a'  -> module "+ok"  (enter AT command mode)
 *   AT+ENTM      -> "+ok"; the console may continue in AT mode until AT+Z
 *
 * Station traffic is UART1 at 9600 8N1. ESP_LOG output goes to UART0 and is
 * mirrored to USB Serial/JTAG. With CONFIG_EM3378D_USB_CONSOLE every
 * RX/TX/AT/pin/state event is also kept in a RAM ring, and the USB port accepts
 * two commands:
 *   dump
 *   tx aa 3c ... 3e
 *
 * The same ring, a copy of its first events after boot, and a set of link
 * counters can be read over MQTT on request; see the "Debugging over MQTT"
 * block near the end of this file. Nothing there publishes unasked.
 */

#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "bmp388.h"
#include "cJSON.h"
#include "em3378d_protocol.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "led_strip.h"
#include "weather_bridge.h"

static const char *TAG = "console";

#define MCU_UART            UART_NUM_1
#define MCU_UART_RX         GPIO_NUM_4
#define MCU_UART_TX         GPIO_NUM_5
#define PIN_NREADY          GPIO_NUM_10
#define PIN_NLINK           GPIO_NUM_11
#define PIN_RGB             GPIO_NUM_8

#define MCU_BAUD            9600
#define UART_BUF            2048
#define AT_LINE_MAX         256
#define FRAME_MAX           EM3378D_FRAME_MAX
#define PING_ECHO_MAX       32
#define IDLE_FLUSH_MS       50
#define USB_LINE_MAX        (FRAME_MAX * 3)

#define RAMLOG_SLOTS        256
#define RAMLOG_PAYLOAD      160
/* The ring wraps within minutes of steady traffic, losing the boot sequence,
 * which is usually what is wanted; the first events are kept apart. */
#define RAMLOG_HEAD         64
/* One formatted event: time, kind, and 160 payload bytes as hex. */
#define RAMLOG_LINE_MAX     512

#define DEBUG_CMD_MAX       192
#define DEBUG_OUT_MAX       3584

#define RL_RX               'R'
#define RL_TX               'T'
#define RL_AT               'A'
#define RL_NOTE             'N'
#define RL_PIN              'P'

typedef enum {
    ST_DATA = 0,
    ST_WAIT_A,
    ST_AT,
} uart_state_t;

typedef struct {
    uint32_t t_ms;
    uint8_t kind;
    uint8_t len;
    uint8_t data[RAMLOG_PAYLOAD];
} ramlog_ev_t;

static led_strip_handle_t s_led;
static uart_state_t s_state = ST_DATA;
static int64_t s_wait_a_deadline_us;
static int64_t s_hold_at_until_us;

static ramlog_ev_t s_log[RAMLOG_SLOTS];
static uint16_t s_log_w;
static uint16_t s_log_n;
static uint32_t s_log_total;
static uint32_t s_log_dropped;
static uint32_t s_log_last_ms;
static uint32_t s_log_dump_ms;
static uint32_t s_log_dump_total;
static uint8_t s_status_reply_index;
static uint8_t s_last_response[FRAME_MAX];
static size_t s_last_response_len;
static SemaphoreHandle_t s_log_mu;
static bmp388_t s_bmp388;
static bool s_wifi_connected;

/* Link counters, kept all the time and published only on request ("status").
 * Written by the UART task and read unlocked by the debug task, so a reading
 * can mix values from a moment apart, which is good enough for counters. */
typedef struct {
    uint32_t rx_bytes;
    uint32_t rx_chunks;
    uint32_t tx_bytes;
    uint32_t escapes;
    uint32_t at_lines;
    uint32_t last_rx_ms;      /* 0 = never */
    uint32_t last_frame_ms;
    uint32_t last_upload_ms;
    uint32_t frames[EM3378D_REQUEST_POLL + 1];
} link_stats_t;

static link_stats_t s_stats;
static char s_last_at[48];                /* under s_log_mu */
static ramlog_ev_t s_head[RAMLOG_HEAD];   /* under s_log_mu */
static uint16_t s_head_n;
static int s_nready_level = 1;
static int s_nlink_level = 1;
/* Set by the debug task, carried out by the UART task: hold time in ms. */
static volatile uint32_t s_module_reset_ms;
static QueueHandle_t s_debug_queue;

static void mcu_write(const void *data, size_t len);

/* The module's station MAC, as the console asks for it with AT+WSMAC. The
 * original module's MAC was only ever needed for the cloud, which keyed its
 * replies to it (protocol.md, "Cloud location selection"); with the cloud out
 * of the picture the ESP's own MAC serves. After a cold start the console uses
 * this value as the identity in bytes 4..9 of every frame (observed
 * 2026-12-20); every reply copies the identity from the request, so nothing
 * here depends on which one it is. */
static void format_sta_mac(char *out, size_t out_sz)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(out, out_sz, "%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void ramlog_add(uint8_t kind, const void *data, size_t len)
{
    if (!s_log_mu) {
        return;
    }
    if (len > RAMLOG_PAYLOAD) {
        len = RAMLOG_PAYLOAD;
    }

    ramlog_ev_t ev = {
        .t_ms = now_ms(),
        .kind = kind,
        .len = (uint8_t)len,
    };
    if (len && data) {
        memcpy(ev.data, data, len);
    }

    xSemaphoreTake(s_log_mu, portMAX_DELAY);
    s_log[s_log_w] = ev;
    s_log_w = (uint16_t)((s_log_w + 1) % RAMLOG_SLOTS);
    if (s_log_n < RAMLOG_SLOTS) {
        s_log_n++;
    } else {
        s_log_dropped++;
    }
    s_log_total++;
    s_log_last_ms = ev.t_ms;
    if (s_head_n < RAMLOG_HEAD) {
        s_head[s_head_n++] = ev;
    }
    xSemaphoreGive(s_log_mu);
}

static void ramlog_addf(uint8_t kind, const char *fmt, ...)
{
    char buf[RAMLOG_PAYLOAD];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    ramlog_add(kind, buf, (size_t)((n < (int)sizeof(buf)) ? n : (int)sizeof(buf) - 1));
}

static const char *rl_kind_name(uint8_t kind)
{
    switch (kind) {
    case RL_RX:   return "RX  ";
    case RL_TX:   return "TX  ";
    case RL_AT:   return "AT  ";
    case RL_NOTE: return "NOTE";
    case RL_PIN:  return "PIN ";
    default:      return "??? ";
    }
}

/* RX/TX chunks that are entirely printable (AT traffic, +++) are shown as a
 * quoted string with CR/LF escaped; binary frames as hex. */
static bool rl_is_text(const ramlog_ev_t *e)
{
    if (e->len == 0) {
        return false;
    }
    for (int i = 0; i < e->len; i++) {
        uint8_t c = e->data[i];
        if (!(c == '\r' || c == '\n' || (c >= 0x20 && c < 0x7f))) {
            return false;
        }
    }
    return true;
}

static void ramlog_format_one(const ramlog_ev_t *e, char *out, size_t size)
{
    size_t pos = 0;
#define RL_APPEND(...)                                                        \
    do {                                                                      \
        if (pos < size) {                                                     \
            int w_ = snprintf(out + pos, size - pos, __VA_ARGS__);            \
            pos += w_ > 0 ? (size_t)w_ : 0;                                   \
        }                                                                     \
    } while (0)
    RL_APPEND("%7lu %s ", (unsigned long)e->t_ms, rl_kind_name(e->kind));
    if (e->kind == RL_AT || e->kind == RL_NOTE || e->kind == RL_PIN) {
        RL_APPEND("%.*s", e->len, (const char *)e->data);
    } else if (rl_is_text(e)) {
        RL_APPEND("\"");
        for (int i = 0; i < e->len; i++) {
            uint8_t c = e->data[i];
            if (c == '\r') {
                RL_APPEND("\\r");
            } else if (c == '\n') {
                RL_APPEND("\\n");
            } else {
                RL_APPEND("%c", c);
            }
        }
        RL_APPEND("\"");
    } else {
        for (int i = 0; i < e->len; i++) {
            RL_APPEND("%02x%s", e->data[i], (i + 1 < e->len) ? " " : "");
        }
    }
#undef RL_APPEND
}

#if CONFIG_EM3378D_USB_CONSOLE
static void ramlog_print_one(const ramlog_ev_t *e)
{
    char line[RAMLOG_LINE_MAX];
    ramlog_format_one(e, line, sizeof(line));
    puts(line);
}

static void ramlog_dump(const char *why)
{
    if (!s_log_mu) {
        return;
    }

    /* Print under the lock, one event at a time. A full-ring snapshot
     * is ~42 kB and will stack-overflow the dump task. */
    xSemaphoreTake(s_log_mu, portMAX_DELAY);
    uint16_t n = s_log_n;
    uint16_t w = s_log_w;
    uint32_t total = s_log_total;
    uint32_t dropped = s_log_dropped;
    uint32_t t = now_ms();
    s_log_dump_ms = t;
    s_log_dump_total = total;

    printf("\n======== ramlog dump why=%s t=%lums events=%u/%d total=%lu dropped=%lu ========\n",
           why ? why : "?",
           (unsigned long)t,
           (unsigned)n,
           RAMLOG_SLOTS,
           (unsigned long)total,
           (unsigned long)dropped);
    if (n) {
        uint16_t start = (uint16_t)((w + RAMLOG_SLOTS - n) % RAMLOG_SLOTS);
        for (uint16_t i = 0; i < n; i++) {
            ramlog_ev_t e = s_log[(start + i) % RAMLOG_SLOTS];
            ramlog_print_one(&e);
        }
    }
    printf("======== ramlog end ========\n");
    fflush(stdout);
    xSemaphoreGive(s_log_mu);
}

static void ramlog_hint(void)
{
    uint16_t n = 0;
    uint32_t total = 0;
    uint32_t last = 0;
    uint32_t dropped = 0;
    if (s_log_mu && xSemaphoreTake(s_log_mu, pdMS_TO_TICKS(20)) == pdTRUE) {
        n = s_log_n;
        total = s_log_total;
        last = s_log_last_ms;
        dropped = s_log_dropped;
        xSemaphoreGive(s_log_mu);
    }
    uint32_t t = now_ms();
    printf("ramlog: %u in ring, total=%lu dropped=%lu last=%lums ago — USB 'dump' dumps\n",
           (unsigned)n,
           (unsigned long)total,
           (unsigned long)dropped,
           (unsigned long)(t - last));
}

static void ramlog_maybe_autodump(void)
{
    uint32_t total = 0;
    uint32_t last = 0;
    uint32_t dumped_total = 0;
    uint32_t dumped_ms = 0;

    if (!s_log_mu || xSemaphoreTake(s_log_mu, pdMS_TO_TICKS(20)) != pdTRUE) {
        return;
    }
    total = s_log_total;
    last = s_log_last_ms;
    dumped_total = s_log_dump_total;
    dumped_ms = s_log_dump_ms;
    xSemaphoreGive(s_log_mu);

    if (total == 0 || total == dumped_total) {
        return;
    }
    uint32_t t = now_ms();
    /* After a burst goes quiet, spit the ring out so a late monitor still sees it. */
    if ((t - last) >= 4000 && (t - dumped_ms) >= 8000) {
        ramlog_dump("idle");
    }
}

#endif

static void ramlog_init(void)
{
    s_log_mu = xSemaphoreCreateMutex();
    ramlog_addf(RL_NOTE, "ramlog start slots=%d payload=%d", RAMLOG_SLOTS, RAMLOG_PAYLOAD);
}

static int hex_nibble(uint8_t c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    c = (uint8_t)tolower(c);
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    return -1;
}

/* Space-separated two-digit hex bytes, as `tx` takes them on USB and MQTT. */
static bool parse_hex_bytes(const char *p, uint8_t *out, size_t cap, size_t *len)
{
    *len = 0;
    while (*p) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        int hi = hex_nibble((uint8_t)p[0]);
        int lo = hi < 0 ? -1 : hex_nibble((uint8_t)p[1]);
        if (hi < 0 || lo < 0 || *len == cap) {
            return false;
        }
        out[(*len)++] = (uint8_t)((hi << 4) | lo);
        p += 2;
        if (*p && *p != ' ' && *p != '\t') {
            return false;
        }
    }
    return *len > 0;
}

#if CONFIG_EM3378D_USB_CONSOLE
static void usb_handle_line(char *line)
{
    while (*line == ' ' || *line == '\t') {
        line++;
    }
    if (*line == '\0') {
        return;
    }
    if (strcmp(line, "dump") == 0) {
        ramlog_dump("usb");
        return;
    }
    if (strncmp(line, "tx ", 3) != 0) {
        printf("commands: dump | tx <hex bytes>\n");
        return;
    }

    uint8_t data[FRAME_MAX];
    size_t len = 0;
    if (!parse_hex_bytes(line + 3, data, sizeof(data), &len)) {
        printf("invalid tx; use space-separated two-digit hex bytes\n");
        return;
    }

    ramlog_addf(RL_NOTE, "USB inject %u B", (unsigned)len);
    mcu_write(data, len);
}
#endif

#if CONFIG_EM3378D_USB_CONSOLE
static void usb_dump_task(void *arg)
{
    (void)arg;

    if (!usb_serial_jtag_is_driver_installed()) {
        usb_serial_jtag_driver_config_t cfg = {
            .tx_buffer_size = 4096,
            .rx_buffer_size = 256,
        };
        if (usb_serial_jtag_driver_install(&cfg) == ESP_OK) {
            usb_serial_jtag_vfs_use_driver();
            ramlog_addf(RL_NOTE, "usb-jtag driver installed");
        } else {
            ramlog_addf(RL_NOTE, "usb-jtag driver install failed");
        }
    }

    char line[USB_LINE_MAX];
    size_t line_len = 0;
    uint32_t last_hint_ms = 0;
    while (1) {
        uint8_t c;
        int n = usb_serial_jtag_read_bytes(&c, 1, pdMS_TO_TICKS(400));
        if (n > 0) {
            if (c == '\n' || c == '\r') {
                line[line_len] = '\0';
                usb_handle_line(line);
                line_len = 0;
            } else if (line_len < sizeof(line) - 1) {
                line[line_len++] = (char)c;
            }
        }
        uint32_t t = now_ms();
        if (t - last_hint_ms >= 10000) {
            last_hint_ms = t;
            ramlog_hint();
            ramlog_maybe_autodump();
        }
    }
}
#endif

/* Set while an OTA owns the LED, so console traffic cannot overwrite the phase
 * colour with its activity flicker. */
static volatile bool s_led_held;

static void led_write(uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_led) {
        return;
    }
    led_strip_set_pixel(s_led, 0, r, g, b);
    led_strip_refresh(s_led);
}

/* Activity indication: silently ignored while an OTA holds the LED. */
static void led_set(uint8_t r, uint8_t g, uint8_t b)
{
    if (s_led_held) {
        return;
    }
    led_write(r, g, b);
}

/* Always wins. hold=true keeps it that way until a hold=false call. */
static void led_override(uint8_t r, uint8_t g, uint8_t b, bool hold)
{
    s_led_held = hold;
    led_write(r, g, b);
}

static void led_init(void)
{
    led_strip_config_t strip_config = {
        .strip_gpio_num = PIN_RGB,
        .max_leds = 1,
    };
    led_strip_rmt_config_t rmt_config = {
        .resolution_hz = 10 * 1000 * 1000,
        .flags.with_dma = false,
    };
    ESP_ERROR_CHECK(led_strip_new_rmt_device(&strip_config, &rmt_config, &s_led));
    led_strip_clear(s_led);
}

static void nready_set(int level)
{
    gpio_set_level(PIN_NREADY, level);
    s_nready_level = level;
}

/* The bare Lierda module manual says high means linked, but the installed
 * station interface was verified live: GPIO11 low makes the icon solid. */
static void nlink_set(bool associated)
{
    s_nlink_level = associated ? 0 : 1;
    gpio_set_level(PIN_NLINK, s_nlink_level);
}

static void lierda_pins_init(void)
{
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << PIN_NREADY) | (1ULL << PIN_NLINK),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));
    nready_set(1);
    nlink_set(false);
    ramlog_addf(RL_PIN, "nReady=1 nLink=1 (reset)");
}

static void lierda_pins_module_up(void)
{
    nready_set(0);
    nlink_set(false);
    ramlog_addf(RL_PIN, "nReady=0 nLink=1 (module up, associating)");
    ESP_LOGI(TAG, "nReady=0 nLink=1 (module up, associating)");
}

static void lierda_pins_associated(void)
{
    nlink_set(true);
    ramlog_addf(RL_PIN, "nLink=0 (associated)");
    ESP_LOGI(TAG, "nLink=0 (associated)");
}

static void wifi_link_changed(bool connected)
{
    s_wifi_connected = connected;
    if (connected) {
        lierda_pins_associated();
    } else {
        nlink_set(false);
        ramlog_addf(RL_PIN, "nLink=1 (disconnected)");
        ESP_LOGI(TAG, "nLink=1 (disconnected)");
    }
}

static void dump_hex(const char *prefix, const uint8_t *data, int len)
{
    char line[3 * 16 + 8];
    int off = 0;

    while (off < len) {
        int n = len - off;
        if (n > 16) {
            n = 16;
        }
        int pos = 0;
        for (int i = 0; i < n; i++) {
            pos += snprintf(line + pos, sizeof(line) - pos, "%02x ", data[off + i]);
        }
        ESP_LOGI(TAG, "%s [%d]: %s", prefix, n, line);
        off += n;
    }
}

static void mcu_write(const void *data, size_t len)
{
    s_stats.tx_bytes += len;
    ramlog_add(RL_TX, data, len);
    dump_hex("tx", (const uint8_t *)data, (int)len);
    uart_write_bytes(MCU_UART, data, len);
}

static void mcu_write_str(const char *s)
{
    ESP_LOGI(TAG, "tx str: %s", s);
    mcu_write(s, strlen(s));
}

static void enter_wait_a(void)
{
    s_state = ST_WAIT_A;
    s_stats.escapes++;
    s_wait_a_deadline_us = esp_timer_get_time() + 3000000;
    ramlog_addf(RL_NOTE, "state WAIT_A, sent 'a'");
    mcu_write("a", 1);
    led_set(16, 8, 0);
    ESP_LOGI(TAG, "+++ -> sent 'a', waiting for confirm 'a'");
}

static void enter_at(void)
{
    s_state = ST_AT;
    ramlog_addf(RL_NOTE, "state AT");
    mcu_write_str("+ok\r\n\r\n");
    led_set(0, 0, 16);
    ESP_LOGI(TAG, "AT command mode");
}

static void enter_data(void)
{
    s_state = ST_DATA;
    ramlog_addf(RL_NOTE, "state DATA");
    led_set(0, 12, 0);
    ESP_LOGI(TAG, "transparent / data mode");
}

static void str_upper(char *s)
{
    for (; *s; s++) {
        *s = (char)toupper((unsigned char)*s);
    }
}

/* What the console sees when the module restarts: nReady and nLink high for
 * `hold_ms`, then the module coming up and, with Wi-Fi up, associating. Used
 * for AT+Z and, with a chosen hold time, by `module-reset` over MQTT. */
static void fake_module_reboot(uint32_t hold_ms, const char *why)
{
    s_status_reply_index = 0;
    s_last_response_len = 0;
    nready_set(1);
    nlink_set(false);
    ramlog_addf(RL_PIN, "nReady=1 nLink=1 (%s)", why);
    vTaskDelay(pdMS_TO_TICKS(hold_ms));
    lierda_pins_module_up();
    if (s_wifi_connected) {
        lierda_pins_associated();
    }
    enter_data();
}

/* USR/Lierda-style replies. Queries get a plausible stub so the MCU proceeds. */
static void handle_at_line(char *line)
{
    while (*line == ' ' || *line == '\t') {
        line++;
    }
    size_t n = strlen(line);
    while (n && (line[n - 1] == ' ' || line[n - 1] == '\t')) {
        line[--n] = '\0';
    }
    if (n == 0) {
        return;
    }

    ramlog_add(RL_AT, line, n);
    ESP_LOGI(TAG, "AT << %s", line);
    s_stats.at_lines++;
    if (s_log_mu) {
        xSemaphoreTake(s_log_mu, portMAX_DELAY);
        snprintf(s_last_at, sizeof(s_last_at), "%s", line);
        xSemaphoreGive(s_log_mu);
    }

    char up[AT_LINE_MAX];
    strncpy(up, line, sizeof(up) - 1);
    up[sizeof(up) - 1] = '\0';
    str_upper(up);

    if (strcmp(up, "AT+ENTM") == 0) {
        mcu_write_str("+ok\r\n\r\n");
        /* Stay in AT until AT+Z (or +++ / a 0xaa data frame). The 500ms
         * drop-to-transparent was racing the MCU's post-ENTM command. */
        s_hold_at_until_us = 0;
        ramlog_addf(RL_NOTE, "AT+ENTM stay in AT until AT+Z");
        ESP_LOGI(TAG, "AT+ENTM: staying in AT until AT+Z");
        return;
    }

    if (strcmp(up, "AT+Z") == 0) {
        mcu_write_str("+ok\r\n\r\n");
        ramlog_addf(RL_NOTE, "AT+Z fake module reboot");
        ESP_LOGI(TAG, "AT+Z: fake module reboot");
        fake_module_reboot(80, "AT+Z reset");
        return;
    }

    if (strcmp(up, "AT") == 0 || strcmp(up, "AT+") == 0) {
        mcu_write_str("+ok\r\n\r\n");
        return;
    }

    if (strcmp(up, "AT+WMODE") == 0) {
        mcu_write_str("+ok=STA\r\n\r\n");
        return;
    }
    if (strcmp(up, "AT+WSLK") == 0) {
        mcu_write_str(s_wifi_connected ? "+ok=Linked\r\n\r\n" :
                                          "+ok=Disconnected\r\n\r\n");
        return;
    }
    if (strcmp(up, "AT+WSLQ") == 0 || strcmp(up, "AT+WSLQ?") == 0) {
        int rssi = weather_bridge_rssi();
        int quality = rssi <= -100 ? 0 : (rssi >= -50 ? 100 : 2 * (rssi + 100));
        char reply[24];
        snprintf(reply, sizeof(reply), "+ok=%d\r\n\r\n", quality);
        mcu_write_str(reply);
        return;
    }
    if (strcmp(up, "AT+WANN") == 0) {
        char ip[16];
        char netmask[16];
        char gateway[16];
        char buf[80];
        if (weather_bridge_ip_info(ip, netmask, gateway, sizeof(ip))) {
            snprintf(buf, sizeof(buf), "+ok=DHCP,%s,%s,%s\r\n\r\n", ip, netmask, gateway);
        } else {
            snprintf(buf, sizeof(buf), "+ok=DHCP,0.0.0.0,0.0.0.0,0.0.0.0\r\n\r\n");
        }
        mcu_write_str(buf);
        return;
    }
    if (strcmp(up, "AT+MAC") == 0 || strcmp(up, "AT+WSMAC") == 0) {
        char mac[16];
        char buf[40];
        format_sta_mac(mac, sizeof(mac));
        snprintf(buf, sizeof(buf), "+ok=%s\r\n\r\n", mac);
        mcu_write_str(buf);
        return;
    }
    if (strcmp(up, "AT+VER") == 0) {
        mcu_write_str("+ok=V1.00_50006\r\n\r\n");
        return;
    }
    if (strcmp(up, "AT+NETP") == 0) {
        mcu_write_str("+ok=UDP,CLIENT,10000,CONNECT.EMAXLIFE.NET\r\n\r\n");
        return;
    }
    if (strcmp(up, "AT+UART") == 0) {
        mcu_write_str("+ok=9600,8,1,NONE,NFC\r\n\r\n");
        return;
    }
    if (strcmp(up, "AT+WSSSID") == 0) {
        char ssid[33];
        char buf[48];
        if (!weather_bridge_ssid(ssid, sizeof(ssid))) {
            snprintf(ssid, sizeof(ssid), "none");
        }
        snprintf(buf, sizeof(buf), "+ok=%s\r\n\r\n", ssid);
        mcu_write_str(buf);
        return;
    }

    /* Set commands (AT+FOO=...) and anything else: ack so the MCU continues. */
    mcu_write_str("+ok\r\n\r\n");
}

static void send_emax_response(const uint8_t *response, size_t len)
{
    if (!response || len == 0 || len > sizeof(s_last_response)) {
        return;
    }
    memcpy(s_last_response, response, len);
    s_last_response_len = len;
    mcu_write(response, len);
}

static void maybe_echo_emax_frame(const uint8_t *frame, int len)
{
    uint8_t response[FRAME_MAX];
    size_t response_len = 0;
    em3378d_request_kind_t kind;

    dump_hex("frame", frame, len);
    kind = em3378d_classify_request(frame, (size_t)len);
    if ((unsigned)kind < sizeof(s_stats.frames) / sizeof(s_stats.frames[0])) {
        s_stats.frames[kind]++;
    }
    s_stats.last_frame_ms = now_ms();
    switch (kind) {
    case EM3378D_REQUEST_PING:
        ramlog_addf(RL_NOTE, "cloud ping reply");
        response_len = em3378d_encode_ping_reply(frame, (size_t)len,
                                                  response, sizeof(response));
        led_set(0, 16, 8);
        break;

    case EM3378D_REQUEST_RETRY:
        if (s_last_response_len) {
            ramlog_addf(RL_NOTE, "ee %02x -> replay %u B", frame[11],
                        (unsigned)s_last_response_len);
            mcu_write(s_last_response, s_last_response_len);
        } else {
            ramlog_addf(RL_NOTE, "ee %02x ignored: no prior response", frame[11]);
        }
        led_set(16, 8, 0);
        return;

    case EM3378D_REQUEST_HANDSHAKE:
        ramlog_addf(RL_NOTE, "02 02 -> 02 02 reply");
        response_len = em3378d_encode_handshake_reply(frame, (size_t)len,
                                                       response, sizeof(response));
        led_set(0, 16, 8);
        break;

    case EM3378D_REQUEST_CURRENT_WEATHER:
    case EM3378D_REQUEST_FORECAST: {
        em3378d_current_weather_t current;
        em3378d_forecast_t forecast;
        if (!weather_bridge_get_weather(&current, &forecast)) {
            ramlog_addf(RL_NOTE, "weather request ignored: no current MQTT data");
            return;
        }
        if (kind == EM3378D_REQUEST_CURRENT_WEATHER) {
            ramlog_addf(RL_NOTE, "MQTT current-weather page");
            response_len = em3378d_encode_current_weather(frame, (size_t)len,
                                                           &current, response,
                                                           sizeof(response));
        } else {
            ramlog_addf(RL_NOTE, "MQTT five-day page");
            response_len = em3378d_encode_forecast(frame, (size_t)len, &forecast,
                                                    response, sizeof(response));
        }
        break;
    }

    case EM3378D_REQUEST_SENSOR_UPLOAD: {
        em3378d_sensor_upload_t upload;
        if (em3378d_decode_sensor_upload(frame, (size_t)len, &upload)) {
            s_stats.last_upload_ms = now_ms();
            ramlog_addf(RL_NOTE, "sensor upload power=%02x wireless=%02x",
                        upload.power_status, upload.wireless_status);
            response_len = em3378d_encode_sensor_ok(frame, (size_t)len,
                                                     response, sizeof(response));
            if (response_len) {
                send_emax_response(response, response_len);
            }
            double bmp_temperature;
            double bmp_pressure;
            bool bmp_valid = bmp388_read(&s_bmp388, &bmp_temperature, &bmp_pressure);
            weather_bridge_publish_sensors(&upload, bmp_valid,
                                           bmp_temperature, bmp_pressure);
        }
        led_set(0, 16, 8);
        return;
    }

    case EM3378D_REQUEST_STATUS: {
        unsigned stage = s_status_reply_index;
        if (s_status_reply_index < 5) {
            s_status_reply_index++;
        }
        response_len = em3378d_encode_status_reply(frame, (size_t)len, stage,
                                                    response, sizeof(response));
        if (response_len) {
            ramlog_addf(RL_NOTE, "57 00 -> %02x %02x", response[10], response[11]);
        }
        break;
    }

    case EM3378D_REQUEST_POLL:
        ramlog_addf(RL_NOTE, "cloud poll reply");
        response_len = em3378d_encode_poll_reply(frame, (size_t)len,
                                                  response, sizeof(response));
        break;

    case EM3378D_REQUEST_INVALID:
        ramlog_addf(RL_NOTE, "frame %d B failed validation", len);
        ESP_LOGI(TAG, "frame %d B failed validation", len);
        return;

    case EM3378D_REQUEST_UNKNOWN:
        ramlog_addf(RL_NOTE, "frame %d B func=%02x subtype=%02x not answered",
                    len, frame[10], frame[11]);
        ESP_LOGI(TAG, "frame %d B not answered", len);
        return;
    }

    if (response_len) {
        send_emax_response(response, response_len);
    }
}

static void uart_logger_task(void *arg)
{
    uint8_t *chunk = malloc(UART_BUF);
    char line[AT_LINE_MAX];
    int line_len = 0;
    int plus_run = 0;
    uint8_t frame[FRAME_MAX];
    int frame_len = 0;
    bool in_frame = false;

    if (!chunk) {
        ESP_LOGE(TAG, "oom");
        vTaskDelete(NULL);
        return;
    }

    uart_config_t cfg = {
        .baud_rate = MCU_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(MCU_UART, UART_BUF * 2, UART_BUF, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(MCU_UART, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(MCU_UART, MCU_UART_TX, MCU_UART_RX,
                                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));

    ramlog_addf(RL_NOTE, "UART1 %d 8N1 RX=GPIO%d TX=GPIO%d",
                MCU_BAUD, MCU_UART_RX, MCU_UART_TX);
    ESP_LOGI(TAG, "UART1 %d 8N1  RX=GPIO%d TX=GPIO%d", MCU_BAUD, MCU_UART_RX, MCU_UART_TX);
    enter_data();

    while (1) {
        int n = uart_read_bytes(MCU_UART, chunk, UART_BUF, pdMS_TO_TICKS(IDLE_FLUSH_MS));

        uint32_t reset_hold_ms = s_module_reset_ms;
        if (reset_hold_ms) {
            s_module_reset_ms = 0;
            ESP_LOGI(TAG, "module-reset over MQTT, hold %lu ms", (unsigned long)reset_hold_ms);
            fake_module_reboot(reset_hold_ms, "MQTT module-reset");
            plus_run = 0;
            line_len = 0;
            in_frame = false;
            frame_len = 0;
        }

        if (s_state == ST_WAIT_A && esp_timer_get_time() > s_wait_a_deadline_us) {
            ramlog_addf(RL_NOTE, "WAIT_A timeout, back to DATA");
            ESP_LOGW(TAG, "no confirm 'a' within 3s, back to data");
            enter_data();
            plus_run = 0;
            line_len = 0;
        }
        if (s_state == ST_AT && s_hold_at_until_us &&
            esp_timer_get_time() > s_hold_at_until_us) {
            s_hold_at_until_us = 0;
            if (line_len == 0 && plus_run == 0) {
                ramlog_addf(RL_NOTE, "ENTM hold expired, back to DATA");
                enter_data();
            }
        }

        if (n <= 0) {
            if (s_state == ST_DATA && in_frame && frame_len > 0) {
                ramlog_addf(RL_NOTE, "idle flush unterminated frame %d B", frame_len);
                ramlog_add(RL_RX, frame, (size_t)frame_len);
                ESP_LOGW(TAG, "idle flush unterminated frame (%d B)", frame_len);
                dump_hex("partial", frame, frame_len);
                in_frame = false;
                frame_len = 0;
            }
            continue;
        }

        ramlog_add(RL_RX, chunk, (size_t)n);
        s_stats.rx_bytes += (uint32_t)n;
        s_stats.rx_chunks++;
        s_stats.last_rx_ms = now_ms();
        dump_hex("rx", chunk, n);
        led_set(0, 0, 16);

        for (int i = 0; i < n; i++) {
            uint8_t b = chunk[i];

            if (s_state == ST_DATA) {
                if (!in_frame) {
                    if (b == '+') {
                        plus_run++;
                        if (plus_run == 3) {
                            plus_run = 0;
                            frame_len = 0;
                            enter_wait_a();
                        }
                        continue;
                    }
                    if (plus_run) {
                        ramlog_addf(RL_NOTE, "loose + run aborted by 0x%02x", b);
                        ESP_LOGI(TAG, "loose '+' run aborted by 0x%02x", b);
                        plus_run = 0;
                    }
                    /* leftover CR/LF after AT+Z, ignore */
                    if (b == '\r' || b == '\n') {
                        continue;
                    }
                    if (b == 0xaa) {
                        in_frame = true;
                        frame_len = 0;
                        frame[frame_len++] = b;
                    } else {
                        ramlog_addf(RL_NOTE, "data 0x%02x", b);
                        ESP_LOGI(TAG, "data 0x%02x '%c'", b,
                                 (b >= 32 && b < 127) ? b : '.');
                    }
                    continue;
                }
                if (frame_len < FRAME_MAX) {
                    frame[frame_len++] = b;
                }

                int expected_len = 0;
                if (frame_len >= 16) {
                    expected_len = 20 + frame[14] + ((int)frame[15] << 8);
                    if (expected_len < 20 || expected_len > FRAME_MAX) {
                        ramlog_addf(RL_NOTE, "invalid declared frame length %d", expected_len);
                        in_frame = false;
                        frame_len = 0;
                        continue;
                    }
                }
                if (expected_len && frame_len == expected_len) {
                    maybe_echo_emax_frame(frame, frame_len);
                    in_frame = false;
                    frame_len = 0;
                } else if (frame_len >= FRAME_MAX) {
                    ramlog_addf(RL_NOTE, "data frame overflow");
                    ESP_LOGW(TAG, "data frame overflow");
                    in_frame = false;
                    frame_len = 0;
                }
                continue;
            }

            if (s_state == ST_WAIT_A) {
                if (b == 'a' || b == 'A') {
                    ramlog_addf(RL_NOTE, "got confirm 'a'");
                    ESP_LOGI(TAG, "got confirm 'a'");
                    enter_at();
                    plus_run = 0;
                    line_len = 0;
                } else if (b == '+') {
                    /* MCU gave up and retried +++. Fall back to HF-style +ok. */
                    plus_run++;
                    if (plus_run >= 3) {
                        ramlog_addf(RL_NOTE, "+++ retry in WAIT_A, +ok directly");
                        ESP_LOGW(TAG, "+++ retry while waiting; trying +ok directly");
                        plus_run = 0;
                        enter_at();
                        line_len = 0;
                    }
                } else {
                    ramlog_addf(RL_NOTE, "unexpected 0x%02x in WAIT_A", b);
                    ESP_LOGW(TAG, "unexpected 0x%02x in WAIT_A, stay", b);
                    plus_run = 0;
                }
                continue;
            }

            /* MCU already in transparent (ping starts with 0xaa) — leave AT. */
            if (b == 0xaa) {
                ramlog_addf(RL_NOTE, "0x%02x while in AT, force DATA", b);
                enter_data();
                plus_run = 0;
                line_len = 0;
                in_frame = true;
                frame_len = 0;
                frame[frame_len++] = b;
                continue;
            }

            /* ST_AT: collect a line. Also watch for another +++. */
            if (b == '+') {
                plus_run++;
                if (plus_run == 3) {
                    plus_run = 0;
                    line_len = 0;
                    ramlog_addf(RL_NOTE, "+++ while in AT mode");
                    ESP_LOGI(TAG, "+++ while in AT mode");
                    enter_wait_a();
                    continue;
                }
            } else {
                if (plus_run) {
                    /* flush buffered '+' into the line */
                    for (int p = 0; p < plus_run && line_len < AT_LINE_MAX - 1; p++) {
                        line[line_len++] = '+';
                    }
                    plus_run = 0;
                }
            }

            if (b == '\r' || b == '\n') {
                if (plus_run) {
                    for (int p = 0; p < plus_run && line_len < AT_LINE_MAX - 1; p++) {
                        line[line_len++] = '+';
                    }
                    plus_run = 0;
                }
                if (line_len > 0) {
                    line[line_len] = '\0';
                    handle_at_line(line);
                    line_len = 0;
                }
                continue;
            }

            if (b != '+' && line_len < AT_LINE_MAX - 1) {
                line[line_len++] = (char)b;
            }
        }
    }
}

/* ---- Debugging over MQTT ----------------------------------------------------
 *
 * Commands arrive on em3378d/debug (see firmware.md, "Debugging over MQTT"):
 *
 *   status               link counters and pin levels -> em3378d/debug/status
 *   dump                 boot events and the ring     -> em3378d/debug/log
 *   tx <hex bytes>       inject bytes toward the console
 *   module-reset [ms]    nReady/nLink high for ms (default 80), as on AT+Z
 *   restart              reboot the bridge
 *
 * Nothing here publishes on its own; every message answers a command. Replies
 * to everything but `status` go to em3378d/debug/log. Commands run in their own
 * task, so a long dump never holds up the MQTT client or the console link: the
 * log lock is taken for one event at a time. */

typedef struct {
    char text[DEBUG_CMD_MAX];
} debug_command_t;

static char s_debug_out[DEBUG_OUT_MAX];
static size_t s_debug_out_len;
static bool s_debug_out_ok;

static void debug_reply(const char *fmt, ...)
{
    char text[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    weather_bridge_debug_publish("log", text);
}

static void debug_out_flush(void)
{
    if (s_debug_out_len && s_debug_out_ok &&
        !weather_bridge_debug_publish("log", s_debug_out)) {
        s_debug_out_ok = false;
    }
    s_debug_out_len = 0;
    s_debug_out[0] = '\0';
}

/* Lines are packed into messages of up to DEBUG_OUT_MAX bytes. */
static void debug_out_line(const char *line)
{
    size_t n = strlen(line);
    if (n > sizeof(s_debug_out) - 2) {
        n = sizeof(s_debug_out) - 2;
    }
    if (s_debug_out_len + n + 2 > sizeof(s_debug_out)) {
        debug_out_flush();
    }
    memcpy(s_debug_out + s_debug_out_len, line, n);
    s_debug_out_len += n;
    s_debug_out[s_debug_out_len++] = '\n';
    s_debug_out[s_debug_out_len] = '\0';
}

static void debug_dump(void)
{
    char line[RAMLOG_LINE_MAX];
    ramlog_ev_t ev;

    xSemaphoreTake(s_log_mu, portMAX_DELAY);
    uint16_t head_n = s_head_n;
    uint16_t n = s_log_n;
    uint32_t total = s_log_total;
    uint32_t dropped = s_log_dropped;
    xSemaphoreGive(s_log_mu);

    s_debug_out_len = 0;
    s_debug_out_ok = true;
    snprintf(line, sizeof(line),
             "== dump t=%lums head=%u/%d ring=%u/%d total=%lu dropped=%lu",
             (unsigned long)now_ms(), (unsigned)head_n, RAMLOG_HEAD,
             (unsigned)n, RAMLOG_SLOTS, (unsigned long)total, (unsigned long)dropped);
    debug_out_line(line);

    debug_out_line("== first events after boot");
    for (uint16_t i = 0; i < head_n && s_debug_out_ok; i++) {
        xSemaphoreTake(s_log_mu, portMAX_DELAY);
        ev = s_head[i];
        xSemaphoreGive(s_log_mu);
        ramlog_format_one(&ev, line, sizeof(line));
        debug_out_line(line);
    }

    /* Event number `seq` (counting from boot) lives in slot seq % RAMLOG_SLOTS
     * until RAMLOG_SLOTS newer ones have been added. The ring keeps moving
     * while it is read; events overwritten before their turn are counted. */
    debug_out_line("== ring, oldest first");
    unsigned overwritten = 0;
    for (uint32_t seq = total - n; seq != total && s_debug_out_ok; seq++) {
        bool gone;
        xSemaphoreTake(s_log_mu, portMAX_DELAY);
        gone = s_log_total - seq > RAMLOG_SLOTS;
        if (!gone) {
            ev = s_log[seq % RAMLOG_SLOTS];
        }
        xSemaphoreGive(s_log_mu);
        if (gone) {
            overwritten++;
            continue;
        }
        ramlog_format_one(&ev, line, sizeof(line));
        debug_out_line(line);
    }
    snprintf(line, sizeof(line), "== end, %u overwritten while dumping", overwritten);
    debug_out_line(line);
    debug_out_flush();
    if (!s_debug_out_ok) {
        ESP_LOGW(TAG, "dump cut short: MQTT publish failed");
    }
}

static const char *reset_reason_name(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_POWERON:   return "power-on";
    case ESP_RST_EXT:       return "external";
    case ESP_RST_SW:        return "software";
    case ESP_RST_PANIC:     return "panic";
    case ESP_RST_INT_WDT:   return "interrupt watchdog";
    case ESP_RST_TASK_WDT:  return "task watchdog";
    case ESP_RST_WDT:       return "watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_BROWNOUT:  return "brownout";
    case ESP_RST_SDIO:      return "sdio";
    case ESP_RST_USB:       return "usb";
    case ESP_RST_JTAG:      return "jtag";
    default:                return "unknown";
    }
}

static void add_age(cJSON *root, const char *name, uint32_t at_ms, uint32_t t)
{
    if (at_ms == 0) {
        cJSON_AddNullToObject(root, name);
    } else {
        cJSON_AddNumberToObject(root, name, (t - at_ms) / 1000);
    }
}

static void debug_status(void)
{
    static const char *const frame_names[] = {
        [EM3378D_REQUEST_INVALID] = "invalid",
        [EM3378D_REQUEST_UNKNOWN] = "unknown",
        [EM3378D_REQUEST_PING] = "ping",
        [EM3378D_REQUEST_RETRY] = "retry",
        [EM3378D_REQUEST_HANDSHAKE] = "handshake",
        [EM3378D_REQUEST_CURRENT_WEATHER] = "current_weather",
        [EM3378D_REQUEST_FORECAST] = "forecast",
        [EM3378D_REQUEST_SENSOR_UPLOAD] = "sensor_upload",
        [EM3378D_REQUEST_STATUS] = "status",
        [EM3378D_REQUEST_POLL] = "poll",
    };
    uint32_t t = now_ms();
    char last_at[sizeof(s_last_at)];
    uint32_t log_total;
    uint32_t log_dropped;
    uint16_t head_n;

    xSemaphoreTake(s_log_mu, portMAX_DELAY);
    memcpy(last_at, s_last_at, sizeof(last_at));
    log_total = s_log_total;
    log_dropped = s_log_dropped;
    head_n = s_head_n;
    xSemaphoreGive(s_log_mu);

    em3378d_current_weather_t current;
    em3378d_forecast_t forecast;
    bool weather_loaded = weather_bridge_get_weather(&current, &forecast);

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return;
    }
    cJSON_AddStringToObject(root, "version", esp_app_get_description()->version);
    cJSON_AddNumberToObject(root, "uptime_s", t / 1000);
    cJSON_AddStringToObject(root, "reset_reason", reset_reason_name(esp_reset_reason()));
    cJSON_AddStringToObject(root, "uart_state",
                            s_state == ST_DATA ? "data" :
                            s_state == ST_WAIT_A ? "wait_a" : "at");
    cJSON_AddNumberToObject(root, "rx_bytes", s_stats.rx_bytes);
    cJSON_AddNumberToObject(root, "rx_chunks", s_stats.rx_chunks);
    cJSON_AddNumberToObject(root, "tx_bytes", s_stats.tx_bytes);
    add_age(root, "last_rx_s_ago", s_stats.last_rx_ms, t);
    add_age(root, "last_frame_s_ago", s_stats.last_frame_ms, t);
    add_age(root, "last_upload_s_ago", s_stats.last_upload_ms, t);
    cJSON *frames = cJSON_AddObjectToObject(root, "frames");
    for (size_t i = 0; i < sizeof(frame_names) / sizeof(frame_names[0]); i++) {
        cJSON_AddNumberToObject(frames, frame_names[i], s_stats.frames[i]);
    }
    cJSON_AddNumberToObject(root, "escapes", s_stats.escapes);
    cJSON_AddNumberToObject(root, "at_lines", s_stats.at_lines);
    cJSON_AddStringToObject(root, "last_at", last_at);
    cJSON_AddNumberToObject(root, "n_ready", s_nready_level);
    cJSON_AddNumberToObject(root, "n_link", s_nlink_level);
    cJSON_AddBoolToObject(root, "wifi_connected", s_wifi_connected);
    cJSON_AddNumberToObject(root, "wifi_rssi_dbm", weather_bridge_rssi());
    cJSON_AddBoolToObject(root, "weather_loaded", weather_loaded);
    cJSON_AddNumberToObject(root, "heap_free", esp_get_free_heap_size());
    cJSON_AddNumberToObject(root, "heap_min", esp_get_minimum_free_heap_size());
    cJSON_AddNumberToObject(root, "log_head", head_n);
    cJSON_AddNumberToObject(root, "log_total", log_total);
    cJSON_AddNumberToObject(root, "log_dropped", log_dropped);

    char *payload = cJSON_PrintUnformatted(root);
    if (payload) {
        weather_bridge_debug_publish("status", payload);
        free(payload);
    }
    cJSON_Delete(root);
}

static void debug_handle(char *command)
{
    while (*command == ' ' || *command == '\t') {
        command++;
    }
    size_t n = strlen(command);
    while (n && (command[n - 1] == ' ' || command[n - 1] == '\t' ||
                 command[n - 1] == '\r' || command[n - 1] == '\n')) {
        command[--n] = '\0';
    }
    ESP_LOGI(TAG, "debug command: %s", command);

    if (strcmp(command, "status") == 0) {
        debug_status();
        return;
    }
    if (strcmp(command, "dump") == 0) {
        debug_dump();
        return;
    }
    if (strncmp(command, "tx ", 3) == 0) {
        uint8_t data[FRAME_MAX];
        size_t len;
        if (!parse_hex_bytes(command + 3, data, sizeof(data), &len)) {
            debug_reply("tx: use space-separated two-digit hex bytes");
            return;
        }
        ramlog_addf(RL_NOTE, "MQTT inject %u B", (unsigned)len);
        mcu_write(data, len);
        debug_reply("tx: %u bytes sent", (unsigned)len);
        return;
    }
    if (strcmp(command, "module-reset") == 0 || strncmp(command, "module-reset ", 13) == 0) {
        unsigned long hold_ms = 80;
        if (command[12] == ' ') {
            char *end;
            hold_ms = strtoul(command + 13, &end, 10);
            if (*end != '\0' || hold_ms < 1 || hold_ms > 10000) {
                debug_reply("module-reset: hold time must be 1..10000 ms");
                return;
            }
        }
        s_module_reset_ms = (uint32_t)hold_ms;
        debug_reply("module-reset: nReady/nLink high for %lu ms", hold_ms);
        return;
    }
    if (strcmp(command, "restart") == 0) {
        debug_reply("restart: rebooting");
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_restart();
    }
    debug_reply("commands: status | dump | tx <hex bytes> | module-reset [ms] | restart");
}

/* In the MQTT task: copy and hand over, never block. */
static void debug_command_received(const char *command)
{
    debug_command_t item;
    snprintf(item.text, sizeof(item.text), "%s", command);
    if (!s_debug_queue || xQueueSend(s_debug_queue, &item, 0) != pdTRUE) {
        ESP_LOGW(TAG, "debug command dropped: queue full");
    }
}

static void debug_task(void *arg)
{
    (void)arg;
    debug_command_t item;
    while (1) {
        if (xQueueReceive(s_debug_queue, &item, portMAX_DELAY) == pdTRUE) {
            debug_handle(item.text);
        }
    }
}

void app_main(void)
{
    ramlog_init();
    ESP_LOGI(TAG, "EM3378D bridge");
    led_init();
    led_set(16, 16, 16);
    lierda_pins_init();
    lierda_pins_module_up();

    bmp388_init(&s_bmp388);
    s_debug_queue = xQueueCreate(4, sizeof(debug_command_t));
    if (s_debug_queue &&
        xTaskCreate(debug_task, "debug", 6144, NULL, 3, NULL) == pdPASS) {
        weather_bridge_set_debug_callback(debug_command_received);
    } else {
        ESP_LOGE(TAG, "debug task not started; MQTT debug commands disabled");
    }
    weather_bridge_start(s_bmp388.present, wifi_link_changed, led_override);

#if CONFIG_EM3378D_USB_CONSOLE
    ESP_LOGI(TAG, "USB-JTAG commands: dump | tx <hex bytes>");
    xTaskCreate(usb_dump_task, "usb_dump", 8192, NULL, 4, NULL);
#endif

    xTaskCreate(uart_logger_task, "mcu_uart", 6144, NULL, 10, NULL);
}
