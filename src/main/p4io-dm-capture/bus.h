#ifndef P4IO_DM_CAPTURE_BUS_H
#define P4IO_DM_CAPTURE_BUS_H

/* An ACIO bus on top of a transport: discovery probe, node setup, and a
   capture thread that keeps draining the transport, logs every byte/frame
   and decodes GITADORA drum (J32D) status frames. */

#include <windows.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "p4io-dm-capture/acio-stream.h"
#include "p4io-dm-capture/transport.h"

#define BUS_MAX_NODES 16
#define BUS_MAX_FRAME_STATS 48
#define BUS_DRUM_CHANNELS 8
#define BUS_DRUM_PAYLOAD_MIN 17

enum bus_evidence {
    BUS_EV_NOTHING = 0, /* not a single byte came back */
    BUS_EV_BYTES, /* bytes, but nothing ACIO-like */
    BUS_EV_SYNC, /* 0xAA sync bytes came back */
    BUS_EV_FRAME, /* at least one valid-checksum ACIO frame */
    BUS_EV_NODES, /* ASSIGN_ADDRS answered: an ACIO bus with nodes */
};

struct bus_probe_result {
    enum bus_evidence evidence;
    uint8_t node_count;
    uint64_t passive_rx_bytes;
    uint64_t rx_bytes;
    uint64_t sof_bytes;
    uint64_t frames_ok;
    uint64_t frames_bad;
    uint64_t status_nonzero;
    uint8_t last_status;
    /* Every transfer of the probe failed (SCI: the P4IO did not answer
       within its timeout). The probe was cut short. */
    bool no_answer;
};

struct bus_node {
    uint8_t addr;
    bool have_version;
    char product[5];
    uint32_t type;
    uint8_t flag;
    uint8_t major;
    uint8_t minor;
    uint8_t revision;
    char date[17];
    char time[17];
    bool start_up_ok;
    uint8_t start_up_status;
    bool drum_candidate;
    bool gfdm_start_ok;
    uint8_t gfdm_start_status;
};

struct bus_frame_stat {
    uint8_t addr;
    uint16_t code;
    bool broadcast;
    bool echo;
    volatile uint64_t count;
    volatile uint64_t bad_checksum;
    volatile uint64_t last_us;
    volatile uint8_t last_len;
    uint8_t last_payload[64];
};

struct bus_drum_stats {
    volatile uint64_t frames;
    volatile uint64_t seq_gaps;
    volatile uint64_t seq_gap_events;
    volatile uint64_t seq_dupes;
    volatile uint64_t short_frames;
    uint8_t last_seq;
    bool have_seq;
    volatile uint64_t first_us;
    volatile uint64_t last_us;
    volatile uint32_t max_interval_us;

    /* 10 bit value = big endian u16 >> 2 (equivalent to spice2x's J32D
       encoding). Raw payload bytes are always logged too. */
    volatile uint16_t cur[BUS_DRUM_CHANNELS];
    volatile uint16_t max[BUS_DRUM_CHANNELS];
    volatile uint16_t min[BUS_DRUM_CHANNELS];
    volatile uint16_t window_peak[BUS_DRUM_CHANNELS];
    volatile uint64_t onsets[BUS_DRUM_CHANNELS];
    volatile uint64_t changes[BUS_DRUM_CHANNELS];

    volatile uint8_t pedals;
    volatile uint8_t pedals_ever_set;
    volatile uint8_t pedals_ever_clear;
    volatile uint64_t pedal_rises[8];
    volatile uint64_t pedal_falls[8];
};

enum bus_mode {
    BUS_MODE_RAW = 0, /* only drain + log, send nothing */
    BUS_MODE_STREAM, /* 0x0120 sent, wait for unsolicited 0x012F */
    BUS_MODE_POLL, /* send 0x012F requests ourselves */
};

struct bus {
    struct transport *t;
    char label[128];

    struct acio_stream_parser parser;
    uint8_t seq;

    uint8_t txq[4096];
    size_t txq_len;
    uint64_t txq_dropped;

    /* request/response matching */
    bool waiting;
    uint16_t want_code;
    uint8_t want_addr;
    bool got;
    uint8_t got_addr;
    uint8_t got_len;
    uint8_t got_payload[256];
    uint8_t last_req[262];
    size_t last_req_len;

    struct bus_node nodes[BUS_MAX_NODES];
    uint8_t node_count;

    struct bus_frame_stat fstats[BUS_MAX_FRAME_STATS];
    volatile LONG nfstats;
    uint64_t fstats_overflow;
    volatile uint64_t echo_frames;

    struct bus_drum_stats drum;

    volatile LONG mode;
    char mode_note[160];
    volatile LONG stop;
    HANDLE thread;
    uint64_t mode_since_us;
    bool poll_outstanding;
    uint64_t poll_sent_us;
    volatile uint64_t polls_sent;
    volatile uint64_t stream_restarts;
    bool stream_seen;
};

struct bus *bus_create(struct transport *t, const char *label);

/* Stops capture if needed and closes the transport. */
void bus_destroy(struct bus *bus);

/* Drain/send for the given time. */
void bus_pump_for(struct bus *bus, uint32_t ms);

/* Queue raw bytes (not framed). */
void bus_queue_raw(struct bus *bus, const uint8_t *data, size_t len);

/* Passive listen, 0xAA sync, ASSIGN_ADDRS. Logs everything. */
void bus_probe(struct bus *bus, struct bus_probe_result *result);

/* Send a request and wait for the matching response frame. */
bool bus_request(
    struct bus *bus,
    uint8_t addr,
    uint16_t code,
    const uint8_t *payload,
    uint8_t nbytes,
    uint32_t timeout_ms);

/* GET_VERSION + START_UP on every node; CLEAR + 0x0120 on drum candidates
   (J32D/J33I or any unknown product). Returns number of drum candidates. */
int bus_init_nodes(struct bus *bus, uint8_t node_count);

bool bus_start_capture(struct bus *bus, enum bus_mode mode);

void bus_stop_capture(struct bus *bus);

const char *bus_evidence_str(enum bus_evidence ev);

const char *bus_mode_str(enum bus_mode mode);

extern const char *bus_drum_channel_names[BUS_DRUM_CHANNELS];

#endif
