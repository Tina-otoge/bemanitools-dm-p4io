#include "p4io-dm-capture/acio-stream.h"

#include <stdio.h>
#include <string.h>

void acio_stream_parser_init(struct acio_stream_parser *parser)
{
    memset(parser, 0, sizeof(*parser));
}

static size_t acio_stream_expected_len(const struct acio_stream_parser *parser)
{
    /* Returns the full frame length (incl. checksum) once enough header bytes
       are known, 0 otherwise. */
    uint8_t addr;

    if (parser->len < 1) {
        return 0;
    }

    addr = parser->buf[0];

    if ((addr & 0x7F) == ACIO_STREAM_BROADCAST) {
        if (parser->len < 2) {
            return 0;
        }

        return 2 + (size_t) parser->buf[1] + 1;
    }

    if (parser->len < 5) {
        return 0;
    }

    return 5 + (size_t) parser->buf[4] + 1;
}

static void acio_stream_emit(
    struct acio_stream_parser *parser, acio_stream_frame_cb_t cb, void *ctx)
{
    struct acio_stream_frame frame;
    uint8_t sum = 0;

    memset(&frame, 0, sizeof(frame));

    for (size_t i = 0; i + 1 < parser->len; i++) {
        sum += parser->buf[i];
    }

    frame.addr = parser->buf[0];
    frame.broadcast = (frame.addr & 0x7F) == ACIO_STREAM_BROADCAST;

    if (frame.broadcast) {
        frame.nbytes = parser->buf[1];
        frame.payload = &parser->buf[2];
    } else {
        frame.code = (uint16_t) ((parser->buf[1] << 8) | parser->buf[2]);
        frame.seq = parser->buf[3];
        frame.nbytes = parser->buf[4];
        frame.payload = &parser->buf[5];
    }

    frame.checksum_rx = parser->buf[parser->len - 1];
    frame.checksum_calc = sum;
    frame.checksum_ok = frame.checksum_rx == frame.checksum_calc;
    frame.raw = parser->buf;
    frame.raw_len = parser->len;

    if (frame.checksum_ok) {
        parser->frames_ok++;
    } else {
        parser->frames_bad_checksum++;
    }

    if (cb) {
        cb(ctx, &frame);
    }
}

void acio_stream_parser_feed(
    struct acio_stream_parser *parser,
    const uint8_t *data,
    size_t len,
    acio_stream_frame_cb_t cb,
    void *ctx)
{
    for (size_t i = 0; i < len; i++) {
        uint8_t b = data[i];
        size_t expected;

        parser->bytes_total++;

        if (b == ACIO_STREAM_SOF) {
            /* A raw SOF always starts a new frame (it can never appear
               escaped inside one). Any partial frame is abandoned. */
            parser->sof_bytes++;

            if (parser->in_frame && parser->len > 0) {
                parser->frames_truncated++;
            }

            parser->in_frame = true;
            parser->len = 0;
            parser->escape = false;
            continue;
        }

        if (!parser->in_frame) {
            parser->junk_bytes++;
            continue;
        }

        if (parser->escape) {
            b = (uint8_t) ~b;
            parser->escape = false;
        } else if (b == ACIO_STREAM_ESCAPE) {
            parser->escape = true;
            continue;
        }

        parser->buf[parser->len++] = b;

        expected = acio_stream_expected_len(parser);

        if (expected != 0 && parser->len >= expected) {
            acio_stream_emit(parser, cb, ctx);

            /* Stay "in frame": a node streaming back-to-back frames might
               not repeat the SOF. Garbage would then show up as bad checksum
               frames, which are counted and logged, not hidden. */
            parser->len = 0;
            parser->in_frame = true;
        } else if (parser->len >= sizeof(parser->buf)) {
            /* Cannot happen with a sane length byte, but never overflow. */
            parser->frames_truncated++;
            parser->len = 0;
            parser->in_frame = false;
        }
    }
}

static size_t acio_stream_put(uint8_t b, uint8_t *out, size_t pos, size_t max)
{
    if (b == ACIO_STREAM_SOF || b == ACIO_STREAM_ESCAPE) {
        if (pos + 2 > max) {
            return 0;
        }

        out[pos++] = ACIO_STREAM_ESCAPE;
        out[pos++] = (uint8_t) ~b;
    } else {
        if (pos + 1 > max) {
            return 0;
        }

        out[pos++] = b;
    }

    return pos;
}

size_t acio_stream_encode(
    uint8_t addr,
    uint16_t code,
    uint8_t seq,
    const uint8_t *payload,
    uint8_t nbytes,
    uint8_t *out,
    size_t out_max)
{
    uint8_t header[5];
    uint8_t sum = 0;
    size_t pos = 0;

    if (out_max < 1) {
        return 0;
    }

    header[0] = addr;
    header[1] = (uint8_t) (code >> 8);
    header[2] = (uint8_t) (code & 0xFF);
    header[3] = seq;
    header[4] = nbytes;

    out[pos++] = ACIO_STREAM_SOF;

    for (size_t i = 0; i < sizeof(header); i++) {
        sum += header[i];
        pos = acio_stream_put(header[i], out, pos, out_max);

        if (pos == 0) {
            return 0;
        }
    }

    for (size_t i = 0; i < nbytes; i++) {
        sum += payload[i];
        pos = acio_stream_put(payload[i], out, pos, out_max);

        if (pos == 0) {
            return 0;
        }
    }

    return acio_stream_put(sum, out, pos, out_max);
}

char *
acio_stream_hex(const uint8_t *data, size_t len, char *out, size_t out_max)
{
    size_t pos = 0;

    if (out_max == 0) {
        return out;
    }

    out[0] = '\0';

    for (size_t i = 0; i < len; i++) {
        /* 3 chars per byte, keep room for "..." and NUL */
        if (pos + 3 + 4 > out_max) {
            if (pos + 4 <= out_max) {
                memcpy(out + pos, "...", 4);
            }
            return out;
        }

        snprintf(out + pos, out_max - pos, i == 0 ? "%02X" : " %02X", data[i]);
        pos += i == 0 ? 2 : 3;
    }

    return out;
}
