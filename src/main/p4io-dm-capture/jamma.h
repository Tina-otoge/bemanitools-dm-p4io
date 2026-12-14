#ifndef P4IO_DM_CAPTURE_JAMMA_H
#define P4IO_DM_CAPTURE_JAMMA_H

/* Reads the P4IO JAMMA interrupt endpoint in a dedicated thread, as fast as
   the driver delivers reports, and logs every report that differs from the
   previous one. Per-bit rise/fall counters never reset, so even a pulse that
   lasted a single report is visible in the dashboard and the summary. */

#include <stdbool.h>
#include <stdint.h>

struct p4iodrv_ctx;

struct jamma_stats {
    volatile uint64_t reads;
    volatile uint64_t fails;
    volatile uint64_t changes;
    volatile uint32_t cur[4];
    uint32_t baseline[4];
    volatile uint32_t ever_changed[4];
    volatile uint32_t rises[128];
    volatile uint32_t falls[128];
    /* Longest time between two successful reads, and how often it exceeded
       some thresholds: the honest measure of "could anything be missed". */
    volatile uint32_t max_gap_us;
    volatile uint64_t gaps_over_2ms;
    volatile uint64_t gaps_over_5ms;
    volatile uint64_t gaps_over_20ms;
    volatile uint64_t first_us;
    volatile uint64_t last_us;
    /* Shortest run (in reports) any bit stayed in a non-baseline state. */
    volatile uint32_t shortest_pulse_reads;
};

bool jamma_start(struct p4iodrv_ctx *ctx);

void jamma_stop(void);

const struct jamma_stats *jamma_get_stats(void);

#endif
