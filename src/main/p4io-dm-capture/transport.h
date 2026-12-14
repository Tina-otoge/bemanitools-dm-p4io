#ifndef P4IO_DM_CAPTURE_TRANSPORT_H
#define P4IO_DM_CAPTURE_TRANSPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A byte pipe to a serial bus: either one SCI channel of the P4IO (serial
   tunneled through its USB bulk endpoint) or a Windows COM port.

   xfer() sends tx (may be empty) and returns whatever bytes arrived since the
   last call (may be none). It must log every byte in both directions itself
   so that the raw logs are complete even if nothing above it understands the
   data. */

struct transport_stats {
    volatile uint64_t xfers;
    volatile uint64_t xfers_with_rx;
    volatile uint64_t xfer_failures;
    volatile uint64_t tx_bytes;
    volatile uint64_t rx_bytes;
    /* SCI only: responses whose status/error byte was not 0. */
    volatile uint64_t status_nonzero;
    volatile uint8_t last_status;
    /* Longest time one xfer() took, in us. */
    volatile uint32_t max_xfer_us;
};

struct transport {
    char name[48];
    size_t max_tx;
    bool (*xfer)(
        struct transport *t,
        const uint8_t *tx,
        size_t tx_len,
        uint8_t *rx,
        size_t rx_max,
        size_t *rx_len);
    void (*close)(struct transport *t);
    void *impl;
    struct transport_stats stats;
};

#endif
