/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * @file fake_kline_phy.c
 * @brief The K-line wire and an ECU on it. See fake_kline_phy.h.
 *
 * The 5 baud pattern is read from the TX pin's own edges: a fall after idle
 * starts it, the bits are sampled in the middle of their 198 ms slots, and the
 * stop bit's rising edge closes it. The ECU answers on the same timeline the
 * driver measures, so its windows are the ones kline.c checks.
 */

#include <stdbool.h>
#include <string.h>

#include "freertos/queue.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "fake_clock.h"
#include "fake_kline_phy.h"
#include "pinout.h"

/* The 5 baud slot the driver transmits and the ECU samples (ISO 14230-2: 200
 * ms). */
#define BIT_5BAUD_US 200000
/* One character at 10400 baud: 10 bit times of 96 us, rounded. */
#define BYTE_US 961
/* A pattern lasts its ten slots. Anything later is not one. */
#define PATTERN_MAX_US (10 * BIT_5BAUD_US + 2000)
/* The ECU's own window values, each within the ISO 9141-2 range. */
#define ECU_W1_US 10000
#define ECU_W2_US 10000
#define ECU_W3_US 10000
#define ECU_W4_US 30000
#define ECU_P2_US 25000
#define RING_BYTES 256
#define EXCHANGE_MAX 8
#define FRAME_MAX 32
#define FRAMES_MAX 16
#define PIN_COUNT 64

typedef struct {
    uint8_t data[FRAME_MAX];
    size_t len;
} frame_t;

typedef struct {
    frame_t req;
    frame_t rsp;
    bool used;
} exchange_t;

typedef enum {
    ECU_OFF,
    ECU_WAIT_INV_KB2,
    ECU_COMM,
} ecu_state_t;

static struct {
    /* UART: bytes that have arrived and not been read. */
    uint8_t ring[RING_BYTES];
    unsigned head, count;
    QueueHandle_t uart_q;
    bool uart_installed;

    /* GPIO. */
    int level[PIN_COUNT];
    int dir[PIN_COUNT];
    gpio_isr_t isr;
    void *isr_arg;
    bool isr_enabled;

    /* The TX pin's 5 baud pattern: start time (-1 when idle), and the
     * level changes since, which the ECU samples. */
    int64_t pat_t0;
    struct {
        int level;
        int64_t at_us;
    } changes[24];
    unsigned change_count;
    int tx_level;

    /* ECU. */
    uint8_t address, kb1, kb2;
    bool require_inv_kb2;
    ecu_state_t state;
    int decoded_address;
    frame_t inbound;
    frame_t received[FRAMES_MAX];
    int received_count;
    exchange_t exchanges[EXCHANGE_MAX];
} g;

static int64_t pattern_bit_us(int slot) { return (int64_t)slot * BIT_5BAUD_US; }

/* ------------------------------------------------------------------ *
 * The UART and the wire
 * ------------------------------------------------------------------ */

static void rx_push(uint8_t b) {
    if (g.count == RING_BYTES)
        return;
    g.ring[(g.head + g.count) % RING_BYTES] = b;
    g.count++;
    if (g.uart_q) {
        uart_event_t event = {.type = UART_DATA, .size = 1};
        xQueueSend(g.uart_q, &event, 0);
    }
}

static void arrive(void *arg) { rx_push((uint8_t)(uintptr_t)arg); }

/** A byte the ECU sends, complete at @p end_us. */
static void send_byte_ending_at(int64_t end_us, uint8_t b) {
    fake_clock_at(end_us, arrive, (void *)(uintptr_t)b);
}

/** The ECU's frame: each byte ends one character time after the one before. */
static void send_frame_from(int64_t start_us, const frame_t *f) {
    uint8_t sum = 0;

    for (size_t i = 0; i < f->len; i++) {
        sum += f->data[i];
        send_byte_ending_at(start_us + (int64_t)(i + 1) * BYTE_US, f->data[i]);
    }
    send_byte_ending_at(start_us + (int64_t)(f->len + 1) * BYTE_US, sum);
}

/* ------------------------------------------------------------------ *
 * The ECU
 * ------------------------------------------------------------------ */

static void edge_fire(void *arg) {
    (void)arg;
    if (g.isr && g.isr_enabled)
        g.isr(g.isr_arg);
}

/** The ECU's sync byte, 0x55 at 10400: ten edges, one per bit, with the ISR
 *  the driver armed for them. The byte itself also arrives on the UART, where
 *  the driver discards it. */
static void send_sync(int64_t start_us) {
    for (int k = 0; k < 10; k++)
        fake_clock_at(start_us + (int64_t)k * 1000000 / 10400, edge_fire, NULL);
    send_byte_ending_at(start_us + BYTE_US, 0x55);
}

static void ecu_answer_5baud(int64_t stop_start_us) {
    int64_t sync_start = stop_start_us + BIT_5BAUD_US + ECU_W1_US;
    int64_t kb1_end = sync_start + BYTE_US + ECU_W2_US + BYTE_US;
    int64_t kb2_end = kb1_end + ECU_W3_US + BYTE_US;

    send_sync(sync_start);
    send_byte_ending_at(kb1_end, g.kb1);
    send_byte_ending_at(kb2_end, g.kb2);
    g.inbound.len = 0;
    g.state = ECU_WAIT_INV_KB2;
}

/** Address decoded from the pattern: bits 0 to 7, LSB first, sampled mid-slot.
 */
static int decode_address(void) {
    int address = 0;

    for (int bit = 0; bit < 8; bit++) {
        int64_t at = g.pat_t0 + pattern_bit_us(bit + 1) + BIT_5BAUD_US / 2;
        int level = 0;

        for (unsigned i = 0; i < g.change_count; i++)
            if (g.changes[i].at_us <= at)
                level = g.changes[i].level;
        address |= level << bit;
    }
    return address;
}

static void pattern_add(int level, int64_t at_us) {
    if (g.change_count < sizeof(g.changes) / sizeof(g.changes[0])) {
        g.changes[g.change_count].level = level;
        g.changes[g.change_count].at_us = at_us;
        g.change_count++;
    }
}

static void pattern_end(void) {
    g.pat_t0 = -1;
    g.change_count = 0;
}

/** The TX pin changed level. Called from gpio_set_level(). */
static void tx_edge(int level) {
    int64_t now = fake_clock_now_us();

    if (g.pat_t0 >= 0 && now - g.pat_t0 > PATTERN_MAX_US)
        pattern_end();

    if (g.pat_t0 < 0) {
        if (level == 0 && g.tx_level == 1) {
            g.pat_t0 = now;
            pattern_add(0, now);
            g.state = ECU_OFF;
        }
    } else {
        int64_t stop = g.pat_t0 + pattern_bit_us(9);

        if (level != g.tx_level)
            pattern_add(level, now);
        /* The stop bit's rising edge closes the pattern. Only it lands on
         * slot nine, so falls inside the address never reach this test. */
        if (level == 1 && g.tx_level == 0 && now >= stop - BIT_5BAUD_US / 4 &&
            now <= stop + BIT_5BAUD_US / 4) {
            g.decoded_address = decode_address();
            if (g.decoded_address == g.address)
                ecu_answer_5baud(now);
            pattern_end();
        }
    }
    g.tx_level = level;
}

/** The ECU hears a byte the driver sent on the UART. */
static void ecu_hear(uint8_t b) {
    if (g.state == ECU_WAIT_INV_KB2) {
        if (b == (uint8_t)~g.kb2) {
            /* The tester's inverted key byte: the ECU answers within W4 with
             * its own inverted address. */
            g.state = ECU_COMM;
            send_byte_ending_at(fake_clock_now_us() + ECU_W4_US + BYTE_US,
                                (uint8_t)~g.address);
            return;
        }
        /* Without the inverted key byte an ISO 9141-2 ECU keeps waiting. A
         * model that does not require it starts communication with this byte.
         */
        if (g.require_inv_kb2)
            return;
        g.state = ECU_COMM;
    }
    if (g.state != ECU_COMM)
        return;

    if (g.inbound.len == FRAME_MAX) {
        g.inbound.len = 0;
        return;
    }
    g.inbound.data[g.inbound.len++] = b;

    /* A KWP 14230 frame: format byte, target, source, data, checksum. The
     * length is the format byte's low six bits. */
    size_t total = 4 + (g.inbound.data[0] & 0x3Fu);
    if (g.inbound.len < total)
        return;

    if (g.received_count < FRAMES_MAX) {
        g.received[g.received_count] = g.inbound;
        g.received_count++;
    }

    uint8_t sum = 0;
    for (size_t i = 0; i + 1 < total; i++)
        sum += g.inbound.data[i];
    if (sum != g.inbound.data[total - 1]) {
        g.inbound.len = 0;
        return;
    }

    for (unsigned i = 0; i < EXCHANGE_MAX; i++) {
        exchange_t *x = &g.exchanges[i];
        if (!x->used || x->req.len != total - 1 ||
            memcmp(x->req.data, g.inbound.data, total - 1) != 0)
            continue;
        send_frame_from(fake_clock_now_us() + ECU_P2_US, &x->rsp);
        break;
    }
    g.inbound.len = 0;
}

/* ------------------------------------------------------------------ *
 * Driver entry points: the UART
 * ------------------------------------------------------------------ */

esp_err_t uart_driver_install(uart_port_t port, int rx_size, int tx_size,
                              int queue_size, QueueHandle_t *queue, int flags) {
    (void)port;
    (void)rx_size;
    (void)tx_size;
    (void)flags;
    if (g.uart_installed)
        return ESP_ERR_INVALID_STATE;
    g.uart_q = xQueueCreate(queue_size, sizeof(uart_event_t));
    if (!g.uart_q)
        return ESP_ERR_NO_MEM;
    *queue = g.uart_q;
    g.uart_installed = true;
    return ESP_OK;
}

esp_err_t uart_driver_delete(uart_port_t port) {
    (void)port;
    if (!g.uart_installed)
        return ESP_ERR_INVALID_STATE;
    vQueueDelete(g.uart_q);
    g.uart_q = NULL;
    g.uart_installed = false;
    g.count = 0;
    return ESP_OK;
}

esp_err_t uart_param_config(uart_port_t port, const uart_config_t *cfg) {
    (void)port;
    (void)cfg;
    return ESP_OK;
}

esp_err_t uart_set_pin(uart_port_t port, int tx, int rx, int rts, int cts) {
    (void)port;
    (void)tx;
    (void)rx;
    (void)rts;
    (void)cts;
    return ESP_OK;
}

esp_err_t uart_set_rx_timeout(uart_port_t port, uint8_t threshold) {
    (void)port;
    (void)threshold;
    return ESP_OK;
}

esp_err_t uart_set_rx_full_threshold(uart_port_t port, int threshold) {
    (void)port;
    (void)threshold;
    return ESP_OK;
}

esp_err_t uart_set_baudrate(uart_port_t port, uint32_t baud) {
    (void)port;
    (void)baud;
    return ESP_OK;
}

esp_err_t uart_set_word_length(uart_port_t port, uart_word_length_t bits) {
    (void)port;
    (void)bits;
    return ESP_OK;
}

esp_err_t uart_set_parity(uart_port_t port, uart_parity_t parity) {
    (void)port;
    (void)parity;
    return ESP_OK;
}

esp_err_t uart_flush_input(uart_port_t port) {
    (void)port;
    g.count = 0;
    return ESP_OK;
}

/**
 * @brief Read what has arrived, waiting up to @p wait ms for the first byte.
 *
 * The wait runs the clock forward through the scheduled arrivals, so a byte
 * due inside the window is returned at its own time, and the clock stops there.
 */
int uart_read_bytes(uart_port_t port, void *buf, uint32_t length,
                    TickType_t wait) {
    int64_t end = fake_clock_now_us() + (int64_t)wait * 1000;

    (void)port;
    while (g.count == 0 && wait) {
        int64_t next = fake_clock_next_event_us();

        if (next < 0 || next > end) {
            fake_clock_advance_us(end - fake_clock_now_us());
            break;
        }
        fake_clock_advance_us(next - fake_clock_now_us());
    }

    unsigned n = length < g.count ? (unsigned)length : g.count;
    for (unsigned i = 0; i < n; i++)
        ((uint8_t *)buf)[i] = g.ring[(g.head + i) % RING_BYTES];
    g.head = (g.head + n) % RING_BYTES;
    g.count -= n;
    return (int)n;
}

/** Each byte the driver writes is on the wire at once: it echoes back to the
 *  driver, and the ECU hears it. */
int uart_write_bytes(uart_port_t port, const void *buf, size_t length) {
    const uint8_t *p = buf;

    (void)port;
    for (size_t i = 0; i < length; i++) {
        rx_push(p[i]);
        ecu_hear(p[i]);
    }
    return (int)length;
}

esp_err_t uart_wait_tx_done(uart_port_t port, TickType_t wait) {
    (void)port;
    (void)wait;
    return ESP_OK;
}

/* ------------------------------------------------------------------ *
 * Driver entry points: the pins
 * ------------------------------------------------------------------ */

static bool pin_ok(gpio_num_t pin) { return pin >= 0 && pin < PIN_COUNT; }

esp_err_t gpio_reset_pin(gpio_num_t pin) {
    if (!pin_ok(pin))
        return ESP_ERR_INVALID_ARG;
    g.level[pin] = 1;
    g.dir[pin] = GPIO_MODE_DISABLE;
    return ESP_OK;
}

esp_err_t gpio_set_direction(gpio_num_t pin, gpio_mode_t mode) {
    if (!pin_ok(pin))
        return ESP_ERR_INVALID_ARG;
    g.dir[pin] = mode;
    return ESP_OK;
}

esp_err_t gpio_set_level(gpio_num_t pin, uint32_t value) {
    if (!pin_ok(pin))
        return ESP_ERR_INVALID_ARG;
    g.level[pin] = value ? 1 : 0;
    if (pin == PIN_KLINE_TX)
        tx_edge(g.level[pin]);
    return ESP_OK;
}

esp_err_t gpio_set_intr_type(gpio_num_t pin, gpio_int_type_t type) {
    (void)type;
    return pin_ok(pin) ? ESP_OK : ESP_ERR_INVALID_ARG;
}

esp_err_t gpio_isr_handler_add(gpio_num_t pin, gpio_isr_t isr, void *arg) {
    if (!pin_ok(pin))
        return ESP_ERR_INVALID_ARG;
    if (g.isr)
        return ESP_ERR_INVALID_STATE;
    g.isr = isr;
    g.isr_arg = arg;
    return ESP_OK;
}

esp_err_t gpio_isr_handler_remove(gpio_num_t pin) {
    if (!pin_ok(pin))
        return ESP_ERR_INVALID_ARG;
    g.isr = NULL;
    g.isr_arg = NULL;
    g.isr_enabled = false;
    return ESP_OK;
}

esp_err_t gpio_intr_enable(gpio_num_t pin) {
    if (!pin_ok(pin))
        return ESP_ERR_INVALID_ARG;
    g.isr_enabled = true;
    return ESP_OK;
}

esp_err_t gpio_intr_disable(gpio_num_t pin) {
    if (!pin_ok(pin))
        return ESP_ERR_INVALID_ARG;
    g.isr_enabled = false;
    return ESP_OK;
}

/* ------------------------------------------------------------------ *
 * Test-facing
 * ------------------------------------------------------------------ */

void fake_kline_phy_reset(void) {
    memset(&g, 0, sizeof(g));
    g.level[PIN_KLINE_TX] = 1;
    g.tx_level = 1;
    g.pat_t0 = -1;
    g.address = 0x33;
    g.kb1 = 0x08;
    g.kb2 = 0x08;
    g.require_inv_kb2 = true;
    g.decoded_address = -1;
    g.state = ECU_OFF;
}

void fake_kline_phy_set_ecu(uint8_t address, uint8_t kb1, uint8_t kb2) {
    g.address = address;
    g.kb1 = kb1;
    g.kb2 = kb2;
}

void fake_kline_phy_require_inverse_kb2(bool require) {
    g.require_inv_kb2 = require;
}

void fake_kline_phy_add_exchange(const uint8_t *req, size_t req_len,
                                 const uint8_t *rsp, size_t rsp_len) {
    for (unsigned i = 0; i < EXCHANGE_MAX; i++) {
        exchange_t *x = &g.exchanges[i];
        if (x->used)
            continue;
        if (req_len > FRAME_MAX || rsp_len > FRAME_MAX)
            return;
        memcpy(x->req.data, req, req_len);
        x->req.len = req_len;
        memcpy(x->rsp.data, rsp, rsp_len);
        x->rsp.len = rsp_len;
        x->used = true;
        return;
    }
}

int fake_kline_phy_decoded_address(void) { return g.decoded_address; }

int fake_kline_phy_frames_received(void) { return g.received_count; }

const uint8_t *fake_kline_phy_frame(int index, size_t *len) {
    if (index < 0 || index >= g.received_count) {
        if (len)
            *len = 0;
        return NULL;
    }
    if (len)
        *len = g.received[index].len;
    return g.received[index].data;
}
