#ifndef P4IO_DM_CAPTURE_SCI_H
#define P4IO_DM_CAPTURE_SCI_H

/* P4IO SCI (serial communication interface) channels.

   What is known (spice2x's DDR P4IO emulation, which games accept):

     SCI_UPDATE (0x21) request:  [port, tx bytes...]          (<= 59 tx)
     SCI_UPDATE (0x21) response: [port, status, rx bytes...]  (<= 58 rx)

   What is NOT known: the payload of SCI_MNG_OPEN (0x20, game side
   p4io_sci_setparam(index, baud, ...)) and of SCI_MNG_BREAK (0x24). The
   capture tool tries a list of candidates and logs every response. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "p4io-dm-capture/transport.h"

struct p4iodrv_ctx;

void sci_init(struct p4iodrv_ctx *p4io);

/* Bulk commands that got no answer within the timeout, stale answers that
   were skipped, and whether the timeout-capable handle is in use. */
void sci_get_counters(uint64_t *timeouts, uint64_t *resyncs, bool *overlapped);

/* Create a transport for SCI channel port. */
struct transport *sci_transport_create(uint8_t port);

/* Send any P4IO bulk command and log request + response to sci.log.
   Returns false on transfer failure. */
bool sci_command(
    uint8_t cmd,
    const uint8_t *payload,
    size_t len,
    uint8_t *resp,
    size_t resp_max,
    size_t *resp_len);

struct sci_open_candidate {
    char label[48];
    uint8_t payload[16];
    size_t len;
};

/* Build the ordered list of SCI_MNG_OPEN payload guesses for a port.
   Index 0 is always "do not send an open command at all". Returns count. */
size_t
sci_open_candidates(uint8_t port, struct sci_open_candidate *out, size_t max);

/* Parse "00 04 00" style hex into bytes. Returns count, 0 on error. */
size_t sci_parse_hex(const char *str, uint8_t *out, size_t max);

#endif
