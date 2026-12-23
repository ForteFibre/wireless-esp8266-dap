/**
 * @file status.c
 * @brief Shared state for the StickS3 screen.
 */
#include "main/status.h"

#include <stdatomic.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_timer.h"

#define UART_RING_SIZE 1024

static atomic_bool dap_client;
static atomic_bool uart_client;
/* esp_timer microseconds / 1000 of the last DAP command; 0 = never. */
static atomic_uint_fast32_t last_swd_ms;

static portMUX_TYPE uart_lock = portMUX_INITIALIZER_UNLOCKED;
static uint8_t uart_ring[UART_RING_SIZE];
static size_t uart_head;  /* next write position */
static size_t uart_count; /* valid bytes, up to UART_RING_SIZE */
static uint32_t uart_seq;

static uint32_t now_ms(void)
{
    /* +1 so that 0 keeps meaning "never" during the first millisecond. */
    return (uint32_t)(esp_timer_get_time() / 1000) + 1U;
}

void status_set_dap_client(bool connected)
{
    atomic_store(&dap_client, connected);
}

void status_set_uart_client(bool connected)
{
    atomic_store(&uart_client, connected);
}

void status_note_swd_activity(void)
{
    atomic_store(&last_swd_ms, now_ms());
}

void status_note_uart_rx(const uint8_t *data, size_t len)
{
    if (data == NULL || len == 0) {
        return;
    }

    portENTER_CRITICAL(&uart_lock);
    for (size_t i = 0; i < len; i++) {
        uart_ring[uart_head] = data[i];
        uart_head = (uart_head + 1) % UART_RING_SIZE;
    }
    uart_count = (uart_count + len > UART_RING_SIZE) ? UART_RING_SIZE : uart_count + len;
    uart_seq++;
    portEXIT_CRITICAL(&uart_lock);
}

bool status_dap_client(void)
{
    return atomic_load(&dap_client);
}

bool status_uart_client(void)
{
    return atomic_load(&uart_client);
}

uint32_t status_ms_since_swd(void)
{
    const uint32_t last = atomic_load(&last_swd_ms);

    return (last == 0) ? UINT32_MAX : (now_ms() - last);
}

uint32_t status_uart_tail(char *buf, size_t size, int max_lines)
{
    static uint8_t snap[UART_RING_SIZE];
    size_t n;
    uint32_t seq;

    if (size == 0) {
        return 0;
    }

    portENTER_CRITICAL(&uart_lock);
    n = uart_count;
    for (size_t i = 0; i < n; i++) {
        snap[i] = uart_ring[(uart_head + UART_RING_SIZE - n + i) % UART_RING_SIZE];
    }
    seq = uart_seq;
    portEXIT_CRITICAL(&uart_lock);

    /* Drop a trailing newline so the last line shown is the last with text. */
    while (n > 0 && (snap[n - 1] == '\n' || snap[n - 1] == '\r')) {
        n--;
    }

    /* Walk back max_lines line breaks. */
    size_t start = n;
    int lines = 0;
    while (start > 0) {
        if (snap[start - 1] == '\n') {
            if (++lines >= max_lines) {
                break;
            }
        }
        start--;
    }

    size_t out = 0;
    for (size_t i = start; i < n && out + 1 < size; i++) {
        const uint8_t c = snap[i];
        if (c == '\r') {
            continue;
        }
        buf[out++] = (c == '\n' || (c >= 0x20 && c < 0x7F)) ? (char)c : '.';
    }
    buf[out] = '\0';

    return seq;
}
