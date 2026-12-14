#ifndef P4IO_DM_CAPTURE_ACIO_STREAM_H
#define P4IO_DM_CAPTURE_ACIO_STREAM_H

/* Self-contained ACIO framing: encoder for requests and a streaming decoder
   that accepts arbitrary byte chunks (as they come out of a P4IO SCI transfer
   or a COM port read) and emits every complete frame it can find, including
   ones with a bad checksum, so nothing on the wire is silently dropped.

   Wire format (same as aciodrv / spice2x acioemu):

     AA <escaped: addr code_hi code_lo seq nbytes payload[nbytes] checksum>

   Broadcast frames (addr 0x70 / 0xF0) have no code and no seq:

     AA <escaped: addr nbytes payload[nbytes] checksum>

   Escaping: 0xAA and 0xFF inside a frame are sent as FF, ~byte.
   Checksum: 8 bit sum of all unescaped bytes from addr to the end of the
   payload. This file has no Windows dependencies so it can be unit tested on
   any host. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ACIO_STREAM_SOF 0xAA
#define ACIO_STREAM_ESCAPE 0xFF
#define ACIO_STREAM_RESPONSE_FLAG 0x80
#define ACIO_STREAM_BROADCAST 0x70

#define ACIO_STREAM_CMD_ASSIGN_ADDRS 0x0001
#define ACIO_STREAM_CMD_GET_VERSION 0x0002
#define ACIO_STREAM_CMD_START_UP 0x0003
#define ACIO_STREAM_CMD_KEEPALIVE 0x0080
#define ACIO_STREAM_CMD_CLEAR 0x0100

/* GITADORA drum (J32D) / guitar (J33I) node commands, from spice2x's
   emulation of the arena model boards: 0x0120 starts the input stream, the
   node then sends 0x012F status frames on its own. */
#define ACIO_STREAM_CMD_GFDM_START 0x0120
#define ACIO_STREAM_CMD_GFDM_STATUS 0x012F

/* addr + code(2) + seq + nbytes + 255 payload + checksum */
#define ACIO_STREAM_FRAME_MAX 261

struct acio_stream_frame {
    uint8_t addr;
    bool broadcast;
    uint16_t code;
    uint8_t seq;
    uint8_t nbytes;
    const uint8_t *payload;
    bool checksum_ok;
    uint8_t checksum_rx;
    uint8_t checksum_calc;
    /* All unescaped bytes of the frame, from addr up to and including the
       checksum. */
    const uint8_t *raw;
    size_t raw_len;
};

struct acio_stream_parser {
    uint8_t buf[ACIO_STREAM_FRAME_MAX + 8];
    size_t len;
    bool in_frame;
    bool escape;

    /* Statistics, only ever incremented. */
    uint64_t bytes_total;
    uint64_t sof_bytes;
    uint64_t junk_bytes;
    uint64_t frames_ok;
    uint64_t frames_bad_checksum;
    /* Partial frames cut off by a new SOF. */
    uint64_t frames_truncated;
};

typedef void (*acio_stream_frame_cb_t)(
    void *ctx, const struct acio_stream_frame *frame);

void acio_stream_parser_init(struct acio_stream_parser *parser);

void acio_stream_parser_feed(
    struct acio_stream_parser *parser,
    const uint8_t *data,
    size_t len,
    acio_stream_frame_cb_t cb,
    void *ctx);

/* Encode a request frame (with leading SOF) into out. Returns the encoded
   length, or 0 if out is too small. */
size_t acio_stream_encode(
    uint8_t addr,
    uint16_t code,
    uint8_t seq,
    const uint8_t *payload,
    uint8_t nbytes,
    uint8_t *out,
    size_t out_max);

/* Hex helper: writes "AA BB CC" (space separated) into out, always NUL
   terminated, truncating with "..." if needed. Returns out. */
char *
acio_stream_hex(const uint8_t *data, size_t len, char *out, size_t out_max);

#endif
