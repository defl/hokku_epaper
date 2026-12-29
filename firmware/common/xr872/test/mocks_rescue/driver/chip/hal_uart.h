#pragma once
#include <stddef.h>
#include <stdint.h>
typedef enum { UART0_ID = 0 } UART_ID;
typedef struct { int dummy; } UART_T;
static UART_T _mock_uart0;
/* Bytes the host "sends", fed one per Receive_Poll call. */
static const uint8_t *_mock_rx;
static size_t _mock_rx_len, _mock_rx_pos;
static char _mock_tx[256];
static size_t _mock_tx_len;
static inline UART_T *HAL_UART_GetInstance(UART_ID id) { (void)id; return &_mock_uart0; }
static inline int HAL_UART_IsTxEmpty(UART_T *u) { (void)u; return 1; }
static inline int32_t HAL_UART_Transmit_Poll(UART_ID id, const uint8_t *b, int32_t n)
{
    (void)id;
    for (int32_t i = 0; i < n && _mock_tx_len < sizeof(_mock_tx) - 1; i++)
        _mock_tx[_mock_tx_len++] = (char)b[i];
    return n;
}
int32_t HAL_UART_Receive_Poll(UART_ID id, uint8_t *b, int32_t n, uint32_t ms);
