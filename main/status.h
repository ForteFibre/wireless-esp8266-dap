/**
 * @file status.h
 * @brief What the StickS3 screen shows, written by the tasks that know it.
 *
 * Writers call these from their own tasks; the display task only reads.
 */
#ifndef __STATUS_H__
#define __STATUS_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A DAP client (OpenOCD, pyOCD, Keil) holds the debug socket. */
void status_set_dap_client(bool connected);
/* A client holds the UART bridge socket. */
void status_set_uart_client(bool connected);
/* A DAP command was handled. */
void status_note_swd_activity(void);
/* Bytes the target sent on its UART. */
void status_note_uart_rx(const uint8_t *data, size_t len);

bool status_dap_client(void);
bool status_uart_client(void);
/* Milliseconds since the last DAP command; UINT32_MAX if none yet. */
uint32_t status_ms_since_swd(void);
/*
 * Copy the last complete and partial UART lines, oldest first, separated by
 * '\n', into buf (NUL-terminated). Non-printable bytes become '.'.
 * Returns a counter that changes whenever new bytes arrive.
 */
uint32_t status_uart_tail(char *buf, size_t size, int max_lines);

#endif
