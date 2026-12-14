#define LOG_MODULE "dmcap-bus"

#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "p4io-dm-capture/bus.h"
#include "p4io-dm-capture/outlog.h"

#include "util/log.h"

/* Max rx bytes per transfer we ask for (SCI returns at most 58). Kept small
   enough that the hex dump of one read always fits one log line. */
#define BUS_RX_CHUNK 256

/* In poll mode, resend a status request if no answer within this time. */
#define BUS_POLL_RETRY_US 8000

/* In stream mode, fall back to polling if no 0x012F arrived by then. */
#define BUS_STREAM_WAIT_US 700000

/* If an established stream goes quiet this long, send 0x0120 again. */
#define BUS_STREAM_STALL_US 1000000

const char *bus_drum_channel_names[BUS_DRUM_CHANNELS] = {
    "high_tom",
    "low_tom",
    "snare",
    "floor_tom",
    "left_cymbal",
    "right_cymbal",
    "hihat",
    "unk7",
};

const char *bus_evidence_str(enum bus_evidence ev)
{
    switch (ev) {
        case BUS_EV_NOTHING:
            return "nothing";
        case BUS_EV_BYTES:
            return "bytes (not ACIO)";
        case BUS_EV_SYNC:
            return "0xAA sync";
        case BUS_EV_FRAME:
            return "ACIO frame(s)";
        case BUS_EV_NODES:
            return "ACIO nodes";
        default:
            return "?";
    }
}

const char *bus_mode_str(enum bus_mode mode)
{
    switch (mode) {
        case BUS_MODE_RAW:
            return "RAW";
        case BUS_MODE_STREAM:
            return "STREAM";
        case BUS_MODE_POLL:
            return "POLL";
        default:
            return "?";
    }
}

static struct bus_frame_stat *bus_frame_stat_get(
    struct bus *bus, const struct acio_stream_frame *frame, bool echo)
{
    LONG n = bus->nfstats;

    for (LONG i = 0; i < n; i++) {
        struct bus_frame_stat *s = &bus->fstats[i];

        if (s->addr == frame->addr && s->code == frame->code &&
            s->broadcast == frame->broadcast && s->echo == echo) {
            return s;
        }
    }

    if (n >= BUS_MAX_FRAME_STATS) {
        bus->fstats_overflow++;
        return NULL;
    }

    bus->fstats[n].addr = frame->addr;
    bus->fstats[n].code = frame->code;
    bus->fstats[n].broadcast = frame->broadcast;
    bus->fstats[n].echo = echo;
    /* publish only after the entry is filled */
    InterlockedExchange(&bus->nfstats, n + 1);

    return &bus->fstats[n];
}

static void bus_drum_decode(
    struct bus *bus, const struct acio_stream_frame *frame, uint64_t now)
{
    struct bus_drum_stats *d = &bus->drum;
    const uint8_t *p = frame->payload;
    uint16_t val[BUS_DRUM_CHANNELS];
    uint32_t gap = 0;
    uint8_t pedals;
    uint8_t changed;
    char hex[800];

    if (frame->nbytes < BUS_DRUM_PAYLOAD_MIN) {
        d->short_frames++;
        return;
    }

    if (d->have_seq) {
        uint8_t expected = (uint8_t) (d->last_seq + 1);

        if (frame->seq == d->last_seq) {
            d->seq_dupes++;
        } else if (frame->seq != expected) {
            gap = (uint8_t) (frame->seq - expected);
            d->seq_gaps += gap;
            d->seq_gap_events++;
        }
    }

    d->last_seq = frame->seq;
    d->have_seq = true;

    if (d->frames == 0) {
        d->first_us = now;
    } else {
        uint64_t interval = now - d->last_us;

        if (interval > d->max_interval_us) {
            d->max_interval_us = (uint32_t) interval;
        }
    }

    d->last_us = now;

    for (int i = 0; i < BUS_DRUM_CHANNELS; i++) {
        uint16_t raw = (uint16_t) ((p[2 * i] << 8) | p[2 * i + 1]);
        uint16_t v = raw >> 2;
        uint16_t prev = d->cur[i];

        val[i] = v;

        if (d->frames == 0) {
            d->min[i] = v;
            d->max[i] = v;
        } else {
            if (v != prev) {
                d->changes[i]++;
            }
            if (prev == 0 && v != 0) {
                d->onsets[i]++;
            }
        }

        if (v > d->max[i]) {
            d->max[i] = v;
        }
        if (v < d->min[i]) {
            d->min[i] = v;
        }
        if (v > d->window_peak[i]) {
            d->window_peak[i] = v;
        }

        d->cur[i] = v;
    }

    pedals = p[16];
    changed = d->frames == 0 ? 0 : (uint8_t) (pedals ^ d->pedals);

    for (int b = 0; b < 8; b++) {
        if (changed & (1 << b)) {
            if (pedals & (1 << b)) {
                d->pedal_rises[b]++;
            } else {
                d->pedal_falls[b]++;
            }
        }
    }

    d->pedals = pedals;
    d->pedals_ever_set |= pedals;
    d->pedals_ever_clear |= (uint8_t) ~pedals;
    d->frames++;

    outlog_printf(
        OUTLOG_DRUM,
        "%.6f,%s,%02X,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%02X,%s\n",
        now / 1e6,
        bus->t->name,
        frame->addr,
        frame->seq,
        (unsigned) gap,
        val[0],
        val[1],
        val[2],
        val[3],
        val[4],
        val[5],
        val[6],
        val[7],
        pedals,
        acio_stream_hex(frame->payload, frame->nbytes, hex, sizeof(hex)));
}

static void bus_on_frame(void *ctx, const struct acio_stream_frame *frame)
{
    struct bus *bus = ctx;
    uint64_t now = outlog_now_us();
    struct bus_frame_stat *stat;
    bool echo = false;
    char hex[800];

    /* A frame byte-identical to our last request is our own request coming
       back (half duplex bus / loopback), not an answer. */
    if (frame->checksum_ok && bus->last_req_len > 0 &&
        frame->raw_len == bus->last_req_len + 1 &&
        memcmp(frame->raw, bus->last_req, bus->last_req_len) == 0) {
        echo = true;
        bus->echo_frames++;
    }

    if (frame->broadcast) {
        outlog_printf(
            OUTLOG_ACIO,
            "%10.6f %s %s%s addr=%02X BROADCAST n=%3u payload=%s\n",
            now / 1e6,
            bus->t->name,
            frame->checksum_ok ? "OK " : "BAD",
            echo ? " ECHO" : "",
            frame->addr,
            frame->nbytes,
            acio_stream_hex(frame->payload, frame->nbytes, hex, sizeof(hex)));
    } else {
        outlog_printf(
            OUTLOG_ACIO,
            "%10.6f %s %s%s addr=%02X code=%04X seq=%3u n=%3u "
            "payload=%s%s\n",
            now / 1e6,
            bus->t->name,
            frame->checksum_ok ? "OK " : "BAD",
            echo ? " ECHO" : "",
            frame->addr,
            frame->code,
            frame->seq,
            frame->nbytes,
            acio_stream_hex(frame->payload, frame->nbytes, hex, sizeof(hex)),
            frame->checksum_ok ? "" : " (checksum mismatch)");
    }

    stat = bus_frame_stat_get(bus, frame, echo);

    if (stat) {
        size_t n = frame->nbytes < sizeof(stat->last_payload) ?
            frame->nbytes :
            sizeof(stat->last_payload);

        if (frame->checksum_ok) {
            stat->count++;
            memcpy(stat->last_payload, frame->payload, n);
            stat->last_len = (uint8_t) n;
            stat->last_us = now;
        } else {
            stat->bad_checksum++;
        }
    }

    if (!frame->checksum_ok || echo || frame->broadcast) {
        return;
    }

    if (bus->waiting && frame->code == bus->want_code &&
        (bus->want_addr == 0 || (frame->addr & 0x7F) == bus->want_addr)) {
        bus->got = true;
        bus->got_addr = frame->addr;
        bus->got_len = frame->nbytes;
        memcpy(bus->got_payload, frame->payload, frame->nbytes);
    }

    if (frame->code == ACIO_STREAM_CMD_GFDM_STATUS) {
        bus->poll_outstanding = false;
        bus_drum_decode(bus, frame, now);
    }
}

struct bus *bus_create(struct transport *t, const char *label)
{
    struct bus *bus = calloc(1, sizeof(*bus));

    bus->t = t;
    snprintf(bus->label, sizeof(bus->label), "%s", label ? label : t->name);
    acio_stream_parser_init(&bus->parser);
    bus->seq = 1;

    return bus;
}

void bus_destroy(struct bus *bus)
{
    if (!bus) {
        return;
    }

    bus_stop_capture(bus);

    if (bus->t && bus->t->close) {
        bus->t->close(bus->t);
    }

    free(bus);
}

void bus_queue_raw(struct bus *bus, const uint8_t *data, size_t len)
{
    if (bus->txq_len + len > sizeof(bus->txq)) {
        bus->txq_dropped += len;
        log_warning(
            "%s: tx queue full, dropping %u bytes",
            bus->t->name,
            (unsigned) len);
        return;
    }

    memcpy(bus->txq + bus->txq_len, data, len);
    bus->txq_len += len;
}

static size_t bus_pump_once(struct bus *bus)
{
    uint8_t rx[BUS_RX_CHUNK];
    size_t rx_len = 0;
    size_t tx_len =
        bus->txq_len < bus->t->max_tx ? bus->txq_len : bus->t->max_tx;
    bool ok;

    ok = bus->t->xfer(bus->t, bus->txq, tx_len, rx, sizeof(rx), &rx_len);

    /* On failure the bytes may or may not have left; never resend them, the
       raw log shows what happened. */
    if (tx_len) {
        memmove(bus->txq, bus->txq + tx_len, bus->txq_len - tx_len);
        bus->txq_len -= tx_len;
    }

    if (!ok) {
        Sleep(1);
        return 0;
    }

    if (rx_len) {
        acio_stream_parser_feed(&bus->parser, rx, rx_len, bus_on_frame, bus);
    }

    return rx_len;
}

void bus_pump_for(struct bus *bus, uint32_t ms)
{
    uint64_t deadline = outlog_now_us() + (uint64_t) ms * 1000;

    do {
        bus_pump_once(bus);
    } while (outlog_now_us() < deadline || bus->txq_len > 0);
}

static void bus_queue_frame(
    struct bus *bus,
    uint8_t addr,
    uint16_t code,
    const uint8_t *payload,
    uint8_t nbytes)
{
    uint8_t out[600];
    size_t len;
    uint8_t seq = bus->seq++;

    len =
        acio_stream_encode(addr, code, seq, payload, nbytes, out, sizeof(out));

    if (len == 0) {
        log_warning("%s: encoding request failed", bus->t->name);
        return;
    }

    /* Unescaped copy (addr..payload) for echo detection. */
    bus->last_req[0] = addr;
    bus->last_req[1] = (uint8_t) (code >> 8);
    bus->last_req[2] = (uint8_t) (code & 0xFF);
    bus->last_req[3] = seq;
    bus->last_req[4] = nbytes;
    if (nbytes) {
        memcpy(&bus->last_req[5], payload, nbytes);
    }
    bus->last_req_len = 5 + (size_t) nbytes;

    bus_queue_raw(bus, out, len);
}

bool bus_request(
    struct bus *bus,
    uint8_t addr,
    uint16_t code,
    const uint8_t *payload,
    uint8_t nbytes,
    uint32_t timeout_ms)
{
    uint64_t deadline;

    bus->waiting = true;
    bus->got = false;
    bus->want_code = code;
    bus->want_addr = addr;

    bus_queue_frame(bus, addr, code, payload, nbytes);

    deadline = outlog_now_us() + (uint64_t) timeout_ms * 1000;

    while (!bus->got && (outlog_now_us() < deadline || bus->txq_len > 0)) {
        bus_pump_once(bus);
    }

    bus->waiting = false;

    return bus->got;
}

void bus_probe(struct bus *bus, struct bus_probe_result *result)
{
    static const uint8_t sync[16] = {
        0xAA,
        0xAA,
        0xAA,
        0xAA,
        0xAA,
        0xAA,
        0xAA,
        0xAA,
        0xAA,
        0xAA,
        0xAA,
        0xAA,
        0xAA,
        0xAA,
        0xAA,
        0xAA,
    };
    uint8_t assign_payload[1] = {0};
    uint64_t bytes0 = bus->parser.bytes_total;
    uint64_t sof0 = bus->parser.sof_bytes;
    uint64_t ok0 = bus->parser.frames_ok;
    uint64_t bad0 = bus->parser.frames_bad_checksum;
    uint64_t status0 = bus->t->stats.status_nonzero;
    uint64_t xfers0 = bus->t->stats.xfers;
    uint64_t fails0 = bus->t->stats.xfer_failures;

    memset(result, 0, sizeof(*result));

    /* 1) listen: is something already talking? */
    bus_pump_for(bus, 100);
    result->passive_rx_bytes = bus->parser.bytes_total - bytes0;

    /* Not one transfer went through (each one already waited for its full
       timeout): the channel is dead with this setup. Going on would only
       add more timeouts, ~5 s per probe over dozens of probes. */
    if (bus->t->stats.xfers > xfers0 &&
        bus->t->stats.xfer_failures - fails0 == bus->t->stats.xfers - xfers0) {
        result->no_answer = true;
        goto done;
    }

    /* 2) ACIO sync: nodes answer 0xAA with 0xAA */
    bus_queue_raw(bus, sync, sizeof(sync));
    bus_pump_for(bus, 150);

    /* 3) ask for the node count */
    if (bus_request(
            bus,
            0x00,
            ACIO_STREAM_CMD_ASSIGN_ADDRS,
            assign_payload,
            sizeof(assign_payload),
            300) &&
        bus->got_len >= 1) {
        result->node_count = bus->got_payload[0];
    }

    /* let late bytes arrive so they are attributed to this probe */
    bus_pump_for(bus, 30);

done:
    result->rx_bytes = bus->parser.bytes_total - bytes0;
    result->sof_bytes = bus->parser.sof_bytes - sof0;
    result->frames_ok = bus->parser.frames_ok - ok0;
    result->frames_bad = bus->parser.frames_bad_checksum - bad0;
    result->status_nonzero = bus->t->stats.status_nonzero - status0;
    result->last_status = bus->t->stats.last_status;

    if (result->node_count > 0) {
        result->evidence = BUS_EV_NODES;
    } else if (result->frames_ok > 0) {
        result->evidence = BUS_EV_FRAME;
    } else if (result->sof_bytes >= 4) {
        result->evidence = BUS_EV_SYNC;
    } else if (result->rx_bytes > 0) {
        result->evidence = BUS_EV_BYTES;
    } else {
        result->evidence = BUS_EV_NOTHING;
    }

    log_info(
        "%s probe: %s%s | passive %u B, total rx %u B, 0xAA %u, frames ok %u "
        "bad %u, nodes %u, xfers with status!=0: %u (last 0x%02X)",
        bus->t->name,
        bus_evidence_str(result->evidence),
        result->no_answer ? " (NO ANSWER: every transfer failed, probe cut "
                            "short)" :
                            "",
        (unsigned) result->passive_rx_bytes,
        (unsigned) result->rx_bytes,
        (unsigned) result->sof_bytes,
        (unsigned) result->frames_ok,
        (unsigned) result->frames_bad,
        (unsigned) result->node_count,
        (unsigned) result->status_nonzero,
        result->last_status);
}

static bool bus_is_card_reader(const struct bus_node *node)
{
    return node->have_version &&
        (node->type == 0x03000000 || memcmp(node->product, "ICC", 3) == 0);
}

int bus_init_nodes(struct bus *bus, uint8_t node_count)
{
    int candidates = 0;

    if (node_count > BUS_MAX_NODES) {
        log_warning(
            "%s: %u nodes reported, only handling %u",
            bus->t->name,
            node_count,
            BUS_MAX_NODES);
        node_count = BUS_MAX_NODES;
    }

    bus->node_count = node_count;

    for (uint8_t i = 0; i < node_count; i++) {
        struct bus_node *node = &bus->nodes[i];

        node->addr = (uint8_t) (i + 1);

        if (bus_request(
                bus, node->addr, ACIO_STREAM_CMD_GET_VERSION, NULL, 0, 500) &&
            bus->got_len >= 44) {
            const uint8_t *p = bus->got_payload;

            node->have_version = true;
            node->type = ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) |
                ((uint32_t) p[2] << 8) | p[3];
            node->flag = p[4];
            node->major = p[5];
            node->minor = p[6];
            node->revision = p[7];
            memcpy(node->product, p + 8, 4);
            node->product[4] = '\0';
            memcpy(node->date, p + 12, 16);
            node->date[16] = '\0';
            memcpy(node->time, p + 28, 16);
            node->time[16] = '\0';

            for (int c = 0; c < 4; c++) {
                if (node->product[c] < 0x20 || node->product[c] > 0x7E) {
                    node->product[c] = '?';
                }
            }

            log_info(
                "%s node %u: product %s type %08X flag %u version %u.%u.%u "
                "built %.16s %.16s",
                bus->t->name,
                node->addr,
                node->product,
                (unsigned) node->type,
                node->flag,
                node->major,
                node->minor,
                node->revision,
                node->date,
                node->time);
        } else {
            log_warning(
                "%s node %u: GET_VERSION failed (answer len %u)",
                bus->t->name,
                node->addr,
                bus->got ? bus->got_len : 0);
        }
    }

    for (uint8_t i = 0; i < node_count; i++) {
        struct bus_node *node = &bus->nodes[i];

        node->start_up_ok = bus_request(
            bus, node->addr, ACIO_STREAM_CMD_START_UP, NULL, 0, 500);
        node->start_up_status =
            node->start_up_ok && bus->got_len ? bus->got_payload[0] : 0xFF;

        log_info(
            "%s node %u (%s): START_UP %s, status %u",
            bus->t->name,
            node->addr,
            node->have_version ? node->product : "????",
            node->start_up_ok ? "answered" : "NO ANSWER",
            node->start_up_status);
    }

    for (uint8_t i = 0; i < node_count; i++) {
        struct bus_node *node = &bus->nodes[i];

        /* Everything that is not a card reader might be the drum board:
           J32D (drums) and J33I (guitars) are the known ones. */
        node->drum_candidate = !bus_is_card_reader(node);

        if (!node->drum_candidate) {
            continue;
        }

        candidates++;

        bus_request(bus, node->addr, ACIO_STREAM_CMD_CLEAR, NULL, 0, 300);
        log_info(
            "%s node %u (%s): CLEAR %s",
            bus->t->name,
            node->addr,
            node->have_version ? node->product : "????",
            bus->got ? "answered" : "no answer");

        node->gfdm_start_ok = bus_request(
            bus, node->addr, ACIO_STREAM_CMD_GFDM_START, NULL, 0, 300);
        node->gfdm_start_status =
            node->gfdm_start_ok && bus->got_len ? bus->got_payload[0] : 0xFF;

        log_info(
            "%s node %u (%s): 0x0120 (start input stream) %s, status %u",
            bus->t->name,
            node->addr,
            node->have_version ? node->product : "????",
            node->gfdm_start_ok ? "answered" : "NO ANSWER",
            node->gfdm_start_status);
    }

    return candidates;
}

static void bus_set_mode(struct bus *bus, enum bus_mode mode, const char *note)
{
    InterlockedExchange(&bus->mode, mode);
    bus->mode_since_us = outlog_now_us();
    snprintf(bus->mode_note, sizeof(bus->mode_note), "%s", note);
    log_info("%s: capture mode %s: %s", bus->t->name, bus_mode_str(mode), note);
    outlog_printf(
        OUTLOG_ACIO,
        "%10.6f %s MODE %s: %s\n",
        bus->mode_since_us / 1e6,
        bus->t->name,
        bus_mode_str(mode),
        note);
}

static void bus_queue_drum_polls(struct bus *bus)
{
    bool any = false;

    for (uint8_t i = 0; i < bus->node_count; i++) {
        if (bus->nodes[i].drum_candidate) {
            bus_queue_frame(
                bus, bus->nodes[i].addr, ACIO_STREAM_CMD_GFDM_STATUS, NULL, 0);
            any = true;
        }
    }

    if (any) {
        bus->poll_outstanding = true;
        bus->poll_sent_us = outlog_now_us();
        bus->polls_sent++;
    }
}

static void bus_queue_stream_start(struct bus *bus)
{
    for (uint8_t i = 0; i < bus->node_count; i++) {
        if (bus->nodes[i].drum_candidate) {
            bus_queue_frame(
                bus, bus->nodes[i].addr, ACIO_STREAM_CMD_GFDM_START, NULL, 0);
        }
    }
}

static DWORD WINAPI bus_capture_thread(LPVOID param)
{
    struct bus *bus = param;
    uint64_t last_stat = outlog_now_us();
    uint64_t stat_frames = 0;
    bool poll_silence_logged = false;

    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    while (!bus->stop) {
        uint64_t now = outlog_now_us();
        enum bus_mode mode = (enum bus_mode) bus->mode;

        if (mode == BUS_MODE_STREAM) {
            if (bus->drum.frames > 0) {
                bus->stream_seen = true;
            }

            if (!bus->stream_seen &&
                now - bus->mode_since_us > BUS_STREAM_WAIT_US) {
                bus_set_mode(
                    bus,
                    BUS_MODE_POLL,
                    "no unsolicited 0x012F after 0x0120, polling 0x012F");
                continue;
            }

            if (bus->stream_seen &&
                now - bus->drum.last_us > BUS_STREAM_STALL_US &&
                now - bus->mode_since_us > BUS_STREAM_STALL_US) {
                bus->stream_restarts++;
                bus->mode_since_us = now;
                log_warning(
                    "%s: 0x012F stream stalled for 1 s, sending 0x0120 again",
                    bus->t->name);
                bus_queue_stream_start(bus);
            }
        } else if (mode == BUS_MODE_POLL) {
            if (!bus->poll_outstanding ||
                now - bus->poll_sent_us > BUS_POLL_RETRY_US) {
                bus_queue_drum_polls(bus);
            }

            if (!poll_silence_logged && bus->drum.frames == 0 &&
                now - bus->mode_since_us > 3000000) {
                poll_silence_logged = true;
                log_warning(
                    "%s: no 0x012F answer after 3 s of polling either; still "
                    "logging every byte",
                    bus->t->name);
            }
        }

        bus_pump_once(bus);

        if (now - last_stat >= 1000000) {
            outlog_printf(
                OUTLOG_ACIO,
                "%10.6f %s STAT mode=%s xfers=%lu rx_bytes=%lu frames_ok=%lu "
                "frames_bad=%lu junk=%lu drum_frames=%lu (+%lu) seq_gaps=%lu "
                "status!=0=%lu fails=%lu max_xfer_us=%u\n",
                now / 1e6,
                bus->t->name,
                bus_mode_str((enum bus_mode) bus->mode),
                (unsigned long) bus->t->stats.xfers,
                (unsigned long) bus->t->stats.rx_bytes,
                (unsigned long) bus->parser.frames_ok,
                (unsigned long) bus->parser.frames_bad_checksum,
                (unsigned long) bus->parser.junk_bytes,
                (unsigned long) bus->drum.frames,
                (unsigned long) (bus->drum.frames - stat_frames),
                (unsigned long) bus->drum.seq_gaps,
                (unsigned long) bus->t->stats.status_nonzero,
                (unsigned long) bus->t->stats.xfer_failures,
                (unsigned) bus->t->stats.max_xfer_us);
            stat_frames = bus->drum.frames;
            last_stat = now;
        }
    }

    /* drain whatever is still in flight */
    bus_pump_for(bus, 20);

    return 0;
}

bool bus_start_capture(struct bus *bus, enum bus_mode mode)
{
    const char *note;

    switch (mode) {
        case BUS_MODE_STREAM:
            note = "0x0120 sent, waiting for unsolicited 0x012F frames";
            break;
        case BUS_MODE_POLL:
            note = "polling 0x012F";
            break;
        default:
            note = "passive: draining and logging, sending nothing";
            break;
    }

    bus_set_mode(bus, mode, note);
    bus->stop = 0;
    bus->thread = CreateThread(NULL, 0, bus_capture_thread, bus, 0, NULL);

    return bus->thread != NULL;
}

void bus_stop_capture(struct bus *bus)
{
    if (!bus->thread) {
        return;
    }

    InterlockedExchange(&bus->stop, 1);
    WaitForSingleObject(bus->thread, INFINITE);
    CloseHandle(bus->thread);
    bus->thread = NULL;
}
