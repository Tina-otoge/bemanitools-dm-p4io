/* p4io-dm-capture - find and record everything the DrumMania IO sends.

   1. Opens the P4IO and records every JAMMA report change (whole session).
   2. Scans each P4IO SCI channel (serial tunneled over USB) for an ACIO bus,
      trying several SCI_MNG_OPEN payload guesses (the real one is unknown).
   3. Scans every COM port at common baud rates for an ACIO bus.
   4. On every bus found: enumerates nodes, starts them, starts the GITADORA
      drum input stream (0x0120) or polls drum status (0x012F).
   5. Captures until Q/ESC: every byte, every frame, every JAMMA change goes
      to files through buffered writers; the console shows a dashboard that
      is redrawn in place (no cls), with counters that never reset.
   6. Writes summary.txt for the next person/agent.

   See README.md in this directory. */

#define LOG_MODULE "dmcap"

// clang-format off
// Don't format because the order is important here
#include <windows.h>
#include <mmsystem.h>
// clang-format on

#include <conio.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "p4io/cmd.h"
#include "p4iodrv/device.h"

#include "p4io-dm-capture/bus.h"
#include "p4io-dm-capture/com.h"
#include "p4io-dm-capture/jamma.h"
#include "p4io-dm-capture/outlog.h"
#include "p4io-dm-capture/sci.h"

#include "util/defs.h"
#include "util/log.h"

#ifndef ENABLE_QUICK_EDIT_MODE
#define ENABLE_QUICK_EDIT_MODE 0x0040
#endif
#ifndef ENABLE_EXTENDED_FLAGS
#define ENABLE_EXTENDED_FLAGS 0x0080
#endif

#define MAX_BUSES 24
#define MAX_SCAN_RECORDS 512
#define MAX_SCI_PORTS 8
#define MAX_BAUDS 8
#define DASH_INTERVAL_MS 200

struct options {
    char out_dir[MAX_PATH];
    bool no_p4io;
    bool no_jamma;
    bool no_sci;
    bool no_com;
    bool no_wait;
    uint8_t sci_ports[MAX_SCI_PORTS];
    size_t n_sci_ports;
    uint8_t sci_open[16];
    size_t sci_open_len;
    bool sci_open_set;
    bool sci_no_reset;
    char com_ports[COM_MAX_PORTS][16];
    size_t n_com_ports;
    uint32_t bauds[MAX_BAUDS];
    size_t n_bauds;
    uint32_t duration_s;
};

struct scan_record {
    char transport[48];
    char candidate[80];
    struct bus_probe_result probe;
};

struct bus_dash_prev {
    uint64_t xfers;
    uint64_t rx_bytes;
    uint64_t drum_frames;
};

static struct options opts;
static struct scan_record scan_records[MAX_SCAN_RECORDS];
static size_t n_scan_records;
static struct bus *buses[MAX_BUSES];
static size_t n_buses;
static struct bus_dash_prev dash_prev[MAX_BUSES];
static volatile LONG stop_requested;
static struct p4iodrv_ctx *p4io;
static uint64_t capture_start_us;
static SYSTEMTIME start_time;

/* ------------------------------------------------------------------------ */
/* helpers                                                                   */
/* ------------------------------------------------------------------------ */

static HANDLE shutdown_done;

static BOOL WINAPI ctrl_handler(DWORD type)
{
    InterlockedExchange(&stop_requested, 1);

    /* Closing the console window kills the process as soon as this handler
       returns: hold it until main has written the summary (Windows allows
       about 5 s). Ctrl+C just asks main to stop. */
    if (type == CTRL_CLOSE_EVENT || type == CTRL_LOGOFF_EVENT ||
        type == CTRL_SHUTDOWN_EVENT) {
        WaitForSingleObject(shutdown_done, 4500);
    }

    return TRUE;
}

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* printf to console and session.log */
static void say(const char *fmt, ...)
{
    char buf[2048];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    log_info("%s", buf);
}

static void record_scan(
    const char *transport,
    const char *candidate,
    const struct bus_probe_result *probe)
{
    struct scan_record *r;

    if (n_scan_records >= MAX_SCAN_RECORDS) {
        return;
    }

    r = &scan_records[n_scan_records++];
    snprintf(r->transport, sizeof(r->transport), "%s", transport);
    snprintf(r->candidate, sizeof(r->candidate), "%s", candidate);
    r->probe = *probe;
}

static bool add_bus(struct bus *bus)
{
    if (n_buses >= MAX_BUSES) {
        log_warning("Too many buses, ignoring %s", bus->label);
        return false;
    }

    buses[n_buses++] = bus;
    return true;
}

static void usage(const char *argv0)
{
    printf(
        "p4io-dm-capture, build " __DATE__ " " __TIME__
        " gitrev " STRINGIFY(GITREV) "\n"
        "\n"
        "Finds and records everything the DrumMania IO sends: P4IO JAMMA,\n"
        "P4IO SCI serial channels and COM ports, with ACIO drum (J32D)\n"
        "decoding. All data goes to files; the console shows a dashboard.\n"
        "\n"
        "Usage: %s [options]\n"
        "\n"
        "  --out DIR           output directory (default dmcap-DATE-TIME)\n"
        "  --duration SEC      stop capture automatically after SEC seconds\n"
        "  --no-wait           do not wait for ENTER at start and end\n"
        "  --no-p4io           do not touch the P4IO at all\n"
        "  --no-jamma          do not read JAMMA\n"
        "  --no-sci            do not scan P4IO SCI channels\n"
        "  --sci-ports LIST    SCI channels to scan, default 0,1,2,3\n"
        "  --sci-open HEX      only try this SCI_MNG_OPEN payload, e.g. \"00 04\"\n"
        "  --sci-no-reset      never send SCI_MNG_BREAK / reset bytes\n"
        "  --no-com            do not scan COM ports\n"
        "  --com LIST          only these COM ports, e.g. COM1,COM3\n"
        "  --bauds LIST        COM baud rates, default 115200,57600,38400,"
        "19200,9600\n"
        "\n"
        "Stop with Q or ESC (or Ctrl+C). Then send the whole output folder.\n",
        argv0);
}

static size_t parse_u32_list(const char *s, uint32_t *out, size_t max)
{
    size_t n = 0;

    while (*s && n < max) {
        char *end;
        unsigned long v = strtoul(s, &end, 10);

        if (end == s) {
            break;
        }

        out[n++] = (uint32_t) v;
        s = end;

        while (*s == ',' || *s == ' ') {
            s++;
        }
    }

    return n;
}

static bool parse_args(int argc, char **argv)
{
    static const uint32_t default_bauds[] = {115200, 57600, 38400, 19200, 9600};

    memset(&opts, 0, sizeof(opts));

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *next = i + 1 < argc ? argv[i + 1] : NULL;

        if (!strcmp(a, "--help") || !strcmp(a, "-h") || !strcmp(a, "/?")) {
            return false;
        } else if (!strcmp(a, "--out") && next) {
            snprintf(opts.out_dir, sizeof(opts.out_dir), "%s", next);
            i++;
        } else if (!strcmp(a, "--duration") && next) {
            opts.duration_s = (uint32_t) strtoul(next, NULL, 10);
            i++;
        } else if (!strcmp(a, "--no-wait")) {
            opts.no_wait = true;
        } else if (!strcmp(a, "--no-p4io")) {
            opts.no_p4io = true;
        } else if (!strcmp(a, "--no-jamma")) {
            opts.no_jamma = true;
        } else if (!strcmp(a, "--no-sci")) {
            opts.no_sci = true;
        } else if (!strcmp(a, "--sci-no-reset")) {
            opts.sci_no_reset = true;
        } else if (!strcmp(a, "--sci-ports") && next) {
            uint32_t ports[MAX_SCI_PORTS];
            size_t n = parse_u32_list(next, ports, MAX_SCI_PORTS);

            for (size_t k = 0; k < n; k++) {
                opts.sci_ports[k] = (uint8_t) ports[k];
            }
            opts.n_sci_ports = n;
            i++;
        } else if (!strcmp(a, "--sci-open") && next) {
            opts.sci_open_len =
                sci_parse_hex(next, opts.sci_open, sizeof(opts.sci_open));
            opts.sci_open_set = true;

            if (opts.sci_open_len == 0) {
                printf("Invalid --sci-open hex: %s\n", next);
                return false;
            }
            i++;
        } else if (!strcmp(a, "--no-com")) {
            opts.no_com = true;
        } else if (!strcmp(a, "--com") && next) {
            const char *s = next;

            while (*s && opts.n_com_ports < COM_MAX_PORTS) {
                size_t len = strcspn(s, ",");

                if (len > 0 && len < sizeof(opts.com_ports[0])) {
                    memcpy(opts.com_ports[opts.n_com_ports], s, len);
                    opts.com_ports[opts.n_com_ports][len] = '\0';
                    opts.n_com_ports++;
                }

                s += len;
                if (*s == ',') {
                    s++;
                }
            }
            i++;
        } else if (!strcmp(a, "--bauds") && next) {
            opts.n_bauds = parse_u32_list(next, opts.bauds, MAX_BAUDS);
            i++;
        } else {
            printf("Unknown or incomplete option: %s\n\n", a);
            return false;
        }
    }

    if (opts.n_sci_ports == 0) {
        for (uint8_t p = 0; p < 4; p++) {
            opts.sci_ports[opts.n_sci_ports++] = p;
        }
    }

    if (opts.n_bauds == 0) {
        memcpy(opts.bauds, default_bauds, sizeof(default_bauds));
        opts.n_bauds = lengthof(default_bauds);
    }

    if (opts.out_dir[0] == '\0') {
        snprintf(
            opts.out_dir,
            sizeof(opts.out_dir),
            "dmcap-%04u%02u%02u-%02u%02u%02u",
            start_time.wYear,
            start_time.wMonth,
            start_time.wDay,
            start_time.wHour,
            start_time.wMinute,
            start_time.wSecond);
    }

    return true;
}

static void wait_enter(const char *msg)
{
    if (opts.no_wait) {
        return;
    }

    printf("%s", msg);
    fflush(stdout);

    while (!stop_requested) {
        if (_kbhit()) {
            int c = _getch();

            if (c == '\r' || c == '\n') {
                break;
            }
        }

        Sleep(20);
    }

    printf("\n");
}

/* ------------------------------------------------------------------------ */
/* discovery                                                                 */
/* ------------------------------------------------------------------------ */

static void sci_send_open(uint8_t port, const struct sci_open_candidate *c)
{
    (void) port;

    if (c->len == 0) {
        return;
    }

    sci_command(P4IO_CMD_SCI_MNG_OPEN, c->payload, c->len, NULL, 0, NULL);
    Sleep(20);
}

static void sci_reset_line(struct bus *bus, uint8_t port)
{
    static uint8_t zeros[525];
    uint8_t brk[2];

    /* What aciodrv does on a COM port: 525 zero bytes, then a 1.45 s line
       break. Whether SCI_MNG_BREAK takes [port, on/off] is a guess. */
    log_info("%s: trying ACIO line reset (525 zeros + break)", bus->t->name);

    bus_queue_raw(bus, zeros, sizeof(zeros));
    bus_pump_for(bus, 50);

    brk[0] = port;
    brk[1] = 1;
    sci_command(P4IO_CMD_SCI_MNG_BREAK, brk, sizeof(brk), NULL, 0, NULL);
    bus_pump_for(bus, 1450);
    brk[1] = 0;
    sci_command(P4IO_CMD_SCI_MNG_BREAK, brk, sizeof(brk), NULL, 0, NULL);
    bus_pump_for(bus, 1200);
}

static void scan_sci(void)
{
    struct sci_open_candidate candidates[32];

    sci_init(p4io);

    for (size_t pi = 0; pi < opts.n_sci_ports && !stop_requested; pi++) {
        uint8_t port = opts.sci_ports[pi];
        struct transport *t = sci_transport_create(port);
        struct bus *bus = bus_create(t, NULL);
        size_t n;
        int found = -1;
        int best = 0;
        enum bus_evidence best_ev = BUS_EV_NOTHING;

        if (opts.sci_open_set) {
            snprintf(
                candidates[0].label,
                sizeof(candidates[0].label),
                "user --sci-open");
            memcpy(candidates[0].payload, opts.sci_open, opts.sci_open_len);
            candidates[0].len = opts.sci_open_len;
            n = 1;
        } else {
            n = sci_open_candidates(port, candidates, lengthof(candidates));
        }

        say("--- P4IO SCI channel %u: trying %u open variants ---",
            port,
            (unsigned) n);

        for (size_t ci = 0; ci < n && !stop_requested; ci++) {
            struct bus_probe_result res;
            char label[96];

            say("SCI%u [%u/%u] open: %s",
                port,
                (unsigned) (ci + 1),
                (unsigned) n,
                candidates[ci].label);

            sci_send_open(port, &candidates[ci]);
            bus_probe(bus, &res);
            record_scan(t->name, candidates[ci].label, &res);

            if (res.evidence > best_ev) {
                best_ev = res.evidence;
                best = (int) ci;
            }

            if (res.evidence == BUS_EV_NODES) {
                found = (int) ci;
                break;
            }

            if (!opts.sci_no_reset &&
                (res.evidence == BUS_EV_SYNC || res.evidence == BUS_EV_FRAME)) {
                /* something is alive but did not enumerate: reset and retry */
                sci_reset_line(bus, port);
                bus_probe(bus, &res);
                snprintf(
                    label, sizeof(label), "%s + reset", candidates[ci].label);
                record_scan(t->name, label, &res);

                if (res.evidence > best_ev) {
                    best_ev = res.evidence;
                    best = (int) ci;
                }

                if (res.evidence == BUS_EV_NODES) {
                    found = (int) ci;
                    break;
                }
            }
        }

        if (found >= 0) {
            snprintf(
                bus->label,
                sizeof(bus->label),
                "%s (open: %s)",
                t->name,
                candidates[found].label);
            say("SCI%u: ACIO BUS FOUND with open %s, %u node(s)",
                port,
                candidates[found].label,
                (unsigned) scan_records[n_scan_records - 1].probe.node_count);
            bus->node_count = scan_records[n_scan_records - 1].probe.node_count;
            add_bus(bus);
        } else if (best_ev >= BUS_EV_BYTES) {
            /* Keep it as a passive capture channel configured with the most
               promising open, in case the data shows up later. */
            sci_send_open(port, &candidates[best]);
            snprintf(
                bus->label,
                sizeof(bus->label),
                "%s (no ACIO; best: %s -> %s)",
                t->name,
                candidates[best].label,
                bus_evidence_str(best_ev));
            say("SCI%u: no ACIO nodes; best result %s with open %s",
                port,
                bus_evidence_str(best_ev),
                candidates[best].label);
            bus->node_count = 0;
            add_bus(bus);
        } else {
            say("SCI%u: nothing ever came back", port);
            bus_destroy(bus);
        }
    }
}

static void scan_com(void)
{
    struct com_port_info ports[COM_MAX_PORTS];
    size_t n_ports = 0;

    if (opts.n_com_ports > 0) {
        for (size_t i = 0; i < opts.n_com_ports; i++) {
            snprintf(
                ports[i].name, sizeof(ports[i].name), "%s", opts.com_ports[i]);
            snprintf(
                ports[i].device,
                sizeof(ports[i].device),
                "(given on command line)");
        }
        n_ports = opts.n_com_ports;
    } else {
        n_ports = com_enumerate(ports, COM_MAX_PORTS);
    }

    say("--- COM ports: %u found ---", (unsigned) n_ports);

    for (size_t i = 0; i < n_ports; i++) {
        say("  %s = %s", ports[i].name, ports[i].device);
    }

    for (size_t i = 0; i < n_ports && !stop_requested; i++) {
        enum bus_evidence best_ev = BUS_EV_NOTHING;
        uint32_t best_baud = 0;
        bool found = false;

        for (size_t b = 0; b < opts.n_bauds && !stop_requested; b++) {
            struct transport *t =
                com_transport_open(ports[i].name, opts.bauds[b]);
            struct bus *bus;
            struct bus_probe_result res;

            if (!t) {
                record_scan(
                    ports[i].name,
                    "cannot open (in use / missing)",
                    &(struct bus_probe_result){0});
                break;
            }

            bus = bus_create(t, NULL);
            say("%s: probing at %u baud",
                ports[i].name,
                (unsigned) opts.bauds[b]);
            bus_probe(bus, &res);
            record_scan(t->name, "8N1", &res);

            if (res.evidence > best_ev) {
                best_ev = res.evidence;
                best_baud = opts.bauds[b];
            }

            if (res.evidence == BUS_EV_NODES) {
                snprintf(bus->label, sizeof(bus->label), "%s", t->name);
                bus->node_count = res.node_count;
                say("%s: ACIO BUS FOUND, %u node(s)", t->name, res.node_count);
                add_bus(bus);
                found = true;
                break;
            }

            bus_destroy(bus);
        }

        if (!found && best_ev >= BUS_EV_BYTES) {
            /* Something talks on this port but not ACIO as we know it:
               capture it raw at the most promising baud rate. */
            struct transport *t = com_transport_open(ports[i].name, best_baud);

            if (t) {
                struct bus *bus = bus_create(t, NULL);

                snprintf(
                    bus->label,
                    sizeof(bus->label),
                    "%s (no ACIO; %s)",
                    t->name,
                    bus_evidence_str(best_ev));
                bus->node_count = 0;
                add_bus(bus);
                say("%s: no ACIO, will capture raw at %u baud (%s)",
                    ports[i].name,
                    (unsigned) best_baud,
                    bus_evidence_str(best_ev));
            }
        }
    }
}

/* ------------------------------------------------------------------------ */
/* dashboard                                                                 */
/* ------------------------------------------------------------------------ */

#define DASH_MAX_ROWS 80

static HANDLE dash_con;
static int dash_width = 100;
static int dash_rows_prev;
/* last rendered frame, kept for the summary */
static char dash_text[DASH_MAX_ROWS][200];
static int dash_text_rows;

static void dash_setup(void)
{
    CONSOLE_SCREEN_BUFFER_INFO info;
    CONSOLE_CURSOR_INFO cursor;
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode;

    dash_con = GetStdHandle(STD_OUTPUT_HANDLE);

    /* A click into the window (QuickEdit selection) would freeze console
       output; capture threads never write to the console, but disable it
       anyway so the dashboard keeps updating. */
    if (GetConsoleMode(in, &mode)) {
        mode &= ~ENABLE_QUICK_EDIT_MODE;
        mode |= ENABLE_EXTENDED_FLAGS;
        SetConsoleMode(in, mode);
    }

    if (GetConsoleScreenBufferInfo(dash_con, &info)) {
        DWORD written;
        COORD origin = {0, 0};
        DWORD cells = (DWORD) info.dwSize.X * info.dwSize.Y;

        dash_width = info.srWindow.Right - info.srWindow.Left;
        if (dash_width > 160) {
            dash_width = 160;
        }
        if (dash_width < 79) {
            dash_width = 79;
        }

        /* clear once; from here on lines are overwritten in place */
        FillConsoleOutputCharacterA(dash_con, ' ', cells, origin, &written);
        FillConsoleOutputAttribute(
            dash_con, info.wAttributes, cells, origin, &written);
        SetConsoleCursorPosition(dash_con, origin);
    }

    cursor.dwSize = 1;
    cursor.bVisible = FALSE;
    SetConsoleCursorInfo(dash_con, &cursor);
}

static void dash_restore(void)
{
    CONSOLE_CURSOR_INFO cursor;
    COORD pos = {0, (SHORT) dash_rows_prev};

    cursor.dwSize = 20;
    cursor.bVisible = TRUE;
    SetConsoleCursorInfo(dash_con, &cursor);
    SetConsoleCursorPosition(dash_con, pos);
}

static void dash_line(int *row, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void dash_line(int *row, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    int n;
    COORD pos;
    DWORD written;

    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (n < 0) {
        n = 0;
    }
    if (n > dash_width) {
        n = dash_width;
    }

    if (*row < DASH_MAX_ROWS) {
        snprintf(dash_text[*row], sizeof(dash_text[0]), "%.*s", n, buf);
        if (*row + 1 > dash_text_rows) {
            dash_text_rows = *row + 1;
        }
    }

    memset(buf + n, ' ', dash_width - n);

    pos.X = 0;
    pos.Y = (SHORT) *row;
    WriteConsoleOutputCharacterA(dash_con, buf, dash_width, pos, &written);
    (*row)++;
}

static void dash_render(double dt_s)
{
    const struct jamma_stats *js = jamma_get_stats();
    static uint64_t prev_jamma_reads;
    int row = 0;
    double elapsed = (outlog_now_us() - capture_start_us) / 1e6;
    char edges[1024];
    size_t pos = 0;

    dash_line(
        &row,
        "p4io-dm-capture  %6.1fs  output: %s\\   [Q]/[ESC] stop + write "
        "summary",
        elapsed,
        outlog_dir());

    if (p4io && !opts.no_jamma) {
        dash_line(
            &row,
            "JAMMA %5.0f rd/s  worst gap %5.2f ms  gaps>5ms %lu  changes %lu  "
            "now %08X %08X %08X %08X",
            (js->reads - prev_jamma_reads) / dt_s,
            js->max_gap_us / 1000.0,
            (unsigned long) js->gaps_over_5ms,
            (unsigned long) js->changes,
            js->cur[0],
            js->cur[1],
            js->cur[2],
            js->cur[3]);
        prev_jamma_reads = js->reads;

        edges[0] = '\0';
        for (int i = 0; i < 128 && pos + 24 < sizeof(edges); i++) {
            if (js->rises[i] || js->falls[i]) {
                pos += snprintf(
                    edges + pos,
                    sizeof(edges) - pos,
                    " w%db%d:+%u/-%u",
                    i / 32,
                    i % 32,
                    (unsigned) js->rises[i],
                    (unsigned) js->falls[i]);
            }
        }
        dash_line(&row, "  edges since start:%s", pos ? edges : " (none)");
    } else {
        dash_line(&row, "JAMMA not captured");
        dash_line(&row, "%s", "");
    }

    for (size_t bi = 0; bi < n_buses; bi++) {
        struct bus *b = buses[bi];
        struct bus_dash_prev *pv = &dash_prev[bi];
        struct bus_drum_stats *d = &b->drum;
        char nodes[256];
        size_t np = 0;

        dash_line(
            &row,
            "%.*s",
            dash_width,
            "------------------------------------------------------------------"
            "------------------------------------------------------------------"
            "--------------------------------");
        dash_line(
            &row,
            "[%s] %s  xfer %4.0f/s  rx %6.0f B/s  frames ok %lu bad %lu  "
            "junk %lu  status!=0 %lu  fail %lu",
            b->label,
            bus_mode_str((enum bus_mode) b->mode),
            (b->t->stats.xfers - pv->xfers) / dt_s,
            (b->t->stats.rx_bytes - pv->rx_bytes) / dt_s,
            (unsigned long) b->parser.frames_ok,
            (unsigned long) b->parser.frames_bad_checksum,
            (unsigned long) b->parser.junk_bytes,
            (unsigned long) b->t->stats.status_nonzero,
            (unsigned long) b->t->stats.xfer_failures);

        nodes[0] = '\0';
        for (uint8_t i = 0; i < b->node_count && np + 32 < sizeof(nodes); i++) {
            np += snprintf(
                nodes + np,
                sizeof(nodes) - np,
                " %u:%s%s",
                b->nodes[i].addr,
                b->nodes[i].have_version ? b->nodes[i].product : "????",
                b->nodes[i].drum_candidate ? "*" : "");
        }

        dash_line(
            &row,
            "  nodes:%s   %s",
            b->node_count ? nodes : " (none)",
            b->mode_note);

        if (d->frames > 0 || b->mode != BUS_MODE_RAW) {
            dash_line(
                &row,
                "  drum 0x012F: %lu frames (%4.0f/s)  seq gaps %lu  max "
                "interval "
                "%.2f ms  short %lu  polls %lu",
                (unsigned long) d->frames,
                (d->frames - pv->drum_frames) / dt_s,
                (unsigned long) d->seq_gaps,
                d->max_interval_us / 1000.0,
                (unsigned long) d->short_frames,
                (unsigned long) b->polls_sent);
            dash_line(
                &row,
                "  %-12s %5s %5s %5s %6s %7s   %-12s %5s %5s %5s %6s %7s",
                "channel",
                "now",
                "peak",
                "max",
                "onsets",
                "changes",
                "channel",
                "now",
                "peak",
                "max",
                "onsets",
                "changes");

            for (int i = 0; i < 4; i++) {
                int j = i + 4;

                dash_line(
                    &row,
                    "  %-12s %5u %5u %5u %6lu %7lu   %-12s %5u %5u %5u %6lu "
                    "%7lu",
                    bus_drum_channel_names[i],
                    d->cur[i],
                    d->window_peak[i],
                    d->max[i],
                    (unsigned long) d->onsets[i],
                    (unsigned long) d->changes[i],
                    bus_drum_channel_names[j],
                    d->cur[j],
                    d->window_peak[j],
                    d->max[j],
                    (unsigned long) d->onsets[j],
                    (unsigned long) d->changes[j]);
                d->window_peak[i] = 0;
                d->window_peak[j] = 0;
            }

            dash_line(
                &row,
                "  pedals byte now %02X  (b0 bass +%lu/-%lu)  (b1 left "
                "+%lu/-%lu)  "
                "bits ever set %02X",
                d->pedals,
                (unsigned long) d->pedal_rises[0],
                (unsigned long) d->pedal_falls[0],
                (unsigned long) d->pedal_rises[1],
                (unsigned long) d->pedal_falls[1],
                d->pedals_ever_set);
        }

        {
            char fr[512];
            size_t fp = 0;
            LONG nf = b->nfstats;

            fr[0] = '\0';
            for (LONG i = 0; i < nf && fp + 40 < sizeof(fr); i++) {
                struct bus_frame_stat *s = &b->fstats[i];

                if (s->broadcast) {
                    fp += snprintf(
                        fr + fp,
                        sizeof(fr) - fp,
                        " %02X:bcast x%lu",
                        s->addr,
                        (unsigned long) s->count);
                } else {
                    fp += snprintf(
                        fr + fp,
                        sizeof(fr) - fp,
                        " %02X:%04X%s x%lu",
                        s->addr,
                        s->code,
                        s->echo ? "(echo)" : "",
                        (unsigned long) s->count);
                }
            }

            dash_line(&row, "  frame types:%s", nf ? fr : " (none yet)");
        }

        pv->xfers = b->t->stats.xfers;
        pv->rx_bytes = b->t->stats.rx_bytes;
        pv->drum_frames = d->frames;
    }

    if (n_buses == 0) {
        dash_line(&row, "%s", "");
        dash_line(
            &row,
            "No serial channel answered at all. Only JAMMA is being captured.");
    }

    dash_line(&row, "%s", "");
    dash_line(
        &row,
        "Hit every pad and pedal several times (soft and hard), one at a time. "
        "Then press Q.");

    for (int r = row; r < dash_rows_prev; r++) {
        int rr = r;
        dash_line(&rr, "%s", "");
    }

    dash_rows_prev = row;
    dash_text_rows = row;
}

/* ------------------------------------------------------------------------ */
/* summary                                                                   */
/* ------------------------------------------------------------------------ */

static void write_summary(FILE *f)
{
    const struct jamma_stats *js = jamma_get_stats();
    double duration = (outlog_now_us() - capture_start_us) / 1e6;
    bool any_drum = false;

    fprintf(f, "p4io-dm-capture summary\n");
    fprintf(f, "=======================\n\n");
    fprintf(
        f, "build %s %s, gitrev %s\n", __DATE__, __TIME__, STRINGIFY(GITREV));
    fprintf(
        f,
        "started %04u-%02u-%02u %02u:%02u:%02u, capture phase %.1f s\n",
        start_time.wYear,
        start_time.wMonth,
        start_time.wDay,
        start_time.wHour,
        start_time.wMinute,
        start_time.wSecond,
        duration);
    fprintf(f, "P4IO: %s\n", p4io ? "opened" : "NOT OPENED");

    if (p4io && !opts.no_sci) {
        uint64_t timeouts;
        uint64_t resyncs;
        bool overlapped;

        sci_get_counters(&timeouts, &resyncs, &overlapped);
        fprintf(
            f,
            "P4IO SCI bulk path: %s, commands without answer (1 s timeout): "
            "%lu, stale answers skipped: %lu\n",
            overlapped ? "own overlapped handle" : "p4iodrv (no timeouts)",
            (unsigned long) timeouts,
            (unsigned long) resyncs);
    }

    fprintf(f, "\n");

    fprintf(f, "VERDICT\n-------\n");

    for (size_t i = 0; i < n_buses; i++) {
        if (buses[i]->drum.frames > 0) {
            any_drum = true;
            fprintf(
                f,
                "DRUM DATA FOUND: %lu x 0x012F frames on %s (mode %s, seq gaps "
                "%lu)\n",
                (unsigned long) buses[i]->drum.frames,
                buses[i]->label,
                bus_mode_str((enum bus_mode) buses[i]->mode),
                (unsigned long) buses[i]->drum.seq_gaps);
        }
    }

    if (!any_drum) {
        fprintf(f, "No 0x012F drum frames were decoded on any bus.\n");
    }

    {
        int changed_bits = 0;

        for (int i = 0; i < 128; i++) {
            if (js->rises[i] || js->falls[i]) {
                changed_bits++;
            }
        }

        fprintf(
            f,
            "JAMMA: %d bit(s) changed during the session (see JAMMA "
            "section).\n",
            changed_bits);
    }

    fprintf(f, "\nSCAN RESULTS (every probe)\n--------------------------\n");
    fprintf(
        f,
        "%-18s %-44s %-16s %6s %6s %5s %5s %5s %5s %s\n",
        "transport",
        "variant",
        "result",
        "rx B",
        "passiv",
        "0xAA",
        "fr ok",
        "fr bd",
        "nodes",
        "status!=0 (last)");

    for (size_t i = 0; i < n_scan_records; i++) {
        const struct scan_record *r = &scan_records[i];

        fprintf(
            f,
            "%-18s %-44s %-16s %6lu %6lu %5lu %5lu %5lu %5u %lu (0x%02X)\n",
            r->transport,
            r->candidate,
            r->probe.no_answer ? "NO ANSWER (tmo)" :
                                 bus_evidence_str(r->probe.evidence),
            (unsigned long) r->probe.rx_bytes,
            (unsigned long) r->probe.passive_rx_bytes,
            (unsigned long) r->probe.sof_bytes,
            (unsigned long) r->probe.frames_ok,
            (unsigned long) r->probe.frames_bad,
            r->probe.node_count,
            (unsigned long) r->probe.status_nonzero,
            r->probe.last_status);
    }

    fprintf(f, "\nCAPTURED CHANNELS\n-----------------\n");

    if (n_buses == 0) {
        fprintf(f, "(none: no SCI channel or COM port returned any byte)\n");
    }

    for (size_t bi = 0; bi < n_buses; bi++) {
        struct bus *b = buses[bi];
        struct bus_drum_stats *d = &b->drum;
        LONG nf = b->nfstats;

        fprintf(f, "\n[%s]\n", b->label);
        fprintf(
            f,
            "  mode %s (%s)\n",
            bus_mode_str((enum bus_mode) b->mode),
            b->mode_note);
        fprintf(
            f,
            "  transport: xfers %lu, with rx %lu, rx bytes %lu, tx bytes %lu, "
            "failures %lu, status!=0 %lu (last 0x%02X), slowest xfer %u us\n",
            (unsigned long) b->t->stats.xfers,
            (unsigned long) b->t->stats.xfers_with_rx,
            (unsigned long) b->t->stats.rx_bytes,
            (unsigned long) b->t->stats.tx_bytes,
            (unsigned long) b->t->stats.xfer_failures,
            (unsigned long) b->t->stats.status_nonzero,
            b->t->stats.last_status,
            (unsigned) b->t->stats.max_xfer_us);
        fprintf(
            f,
            "  parser: bytes %lu, 0xAA %lu, junk %lu, frames ok %lu, bad "
            "checksum %lu, truncated %lu, echoes of our requests %lu\n",
            (unsigned long) b->parser.bytes_total,
            (unsigned long) b->parser.sof_bytes,
            (unsigned long) b->parser.junk_bytes,
            (unsigned long) b->parser.frames_ok,
            (unsigned long) b->parser.frames_bad_checksum,
            (unsigned long) b->parser.frames_truncated,
            (unsigned long) b->echo_frames);

        for (uint8_t i = 0; i < b->node_count; i++) {
            const struct bus_node *n = &b->nodes[i];

            fprintf(
                f,
                "  node %u: %s type %08X flag %u v%u.%u.%u built '%.16s' "
                "'%.16s' "
                "| START_UP %s status %u | drum candidate %s | 0x0120 %s "
                "status %u\n",
                n->addr,
                n->have_version ? n->product : "(no version)",
                (unsigned) n->type,
                n->flag,
                n->major,
                n->minor,
                n->revision,
                n->date,
                n->time,
                n->start_up_ok ? "ok" : "no answer",
                n->start_up_status,
                n->drum_candidate ? "yes" : "no",
                n->drum_candidate ? (n->gfdm_start_ok ? "ok" : "no answer") :
                                    "-",
                n->gfdm_start_status);
        }

        fprintf(f, "  frame types (addr:code count, last payload):\n");

        for (LONG i = 0; i < nf; i++) {
            struct bus_frame_stat *s = &b->fstats[i];
            char hex[256];

            fprintf(
                f,
                "    %02X:%04X%s%s x%lu (bad checksum %lu) last[%u]=%s\n",
                s->addr,
                s->code,
                s->broadcast ? " broadcast" : "",
                s->echo ? " ECHO-OF-OUR-REQUEST" : "",
                (unsigned long) s->count,
                (unsigned long) s->bad_checksum,
                s->last_len,
                acio_stream_hex(
                    s->last_payload, s->last_len, hex, sizeof(hex)));
        }

        if (d->frames > 0 || d->short_frames > 0) {
            fprintf(
                f,
                "  drum frames %lu, short %lu, seq gaps %lu in %lu events, "
                "dupes %lu, max interval %.2f ms, avg rate %.1f/s\n",
                (unsigned long) d->frames,
                (unsigned long) d->short_frames,
                (unsigned long) d->seq_gaps,
                (unsigned long) d->seq_gap_events,
                (unsigned long) d->seq_dupes,
                d->max_interval_us / 1000.0,
                d->last_us > d->first_us ?
                    (d->frames - 1) / ((d->last_us - d->first_us) / 1e6) :
                    0.0);
            fprintf(
                f,
                "  %-13s %5s %5s %7s %8s   (value = big endian u16 >> 2)\n",
                "channel",
                "min",
                "max",
                "onsets",
                "changes");

            for (int i = 0; i < BUS_DRUM_CHANNELS; i++) {
                fprintf(
                    f,
                    "  %-13s %5u %5u %7lu %8lu\n",
                    bus_drum_channel_names[i],
                    d->min[i],
                    d->max[i],
                    (unsigned long) d->onsets[i],
                    (unsigned long) d->changes[i]);
            }

            fprintf(
                f,
                "  pedals byte: bits ever 1 = %02X, bits ever 0 = %02X\n",
                d->pedals_ever_set,
                d->pedals_ever_clear);

            for (int i = 0; i < 8; i++) {
                if (d->pedal_rises[i] || d->pedal_falls[i]) {
                    fprintf(
                        f,
                        "    bit %d: +%lu / -%lu\n",
                        i,
                        (unsigned long) d->pedal_rises[i],
                        (unsigned long) d->pedal_falls[i]);
                }
            }
        }
    }

    fprintf(f, "\nJAMMA\n-----\n");

    if (!p4io || opts.no_jamma) {
        fprintf(f, "not captured\n");
    } else {
        double span = js->last_us > js->first_us ?
            (js->last_us - js->first_us) / 1e6 :
            0.0;

        fprintf(
            f,
            "reads %lu (%.0f/s), failures %lu, changes %lu\n",
            (unsigned long) js->reads,
            span > 0 ? js->reads / span : 0.0,
            (unsigned long) js->fails,
            (unsigned long) js->changes);
        fprintf(
            f,
            "worst gap between two reads %.2f ms; gaps > 2 ms: %lu, > 5 ms: "
            "%lu, > 20 ms: %lu\n",
            js->max_gap_us / 1000.0,
            (unsigned long) js->gaps_over_2ms,
            (unsigned long) js->gaps_over_5ms,
            (unsigned long) js->gaps_over_20ms);
        fprintf(
            f,
            "baseline %08X %08X %08X %08X, bits that ever changed %08X %08X "
            "%08X %08X\n",
            js->baseline[0],
            js->baseline[1],
            js->baseline[2],
            js->baseline[3],
            js->ever_changed[0],
            js->ever_changed[1],
            js->ever_changed[2],
            js->ever_changed[3]);

        if (js->shortest_pulse_reads != UINT32_MAX) {
            fprintf(
                f,
                "shortest excursion from baseline: %u read(s)\n",
                (unsigned) js->shortest_pulse_reads);
        }

        for (int i = 0; i < 128; i++) {
            if (js->rises[i] || js->falls[i]) {
                fprintf(
                    f,
                    "  word %d bit %2d: baseline %u, rises %u, falls %u\n",
                    i / 32,
                    i % 32,
                    (js->baseline[i / 32] >> (i % 32)) & 1,
                    (unsigned) js->rises[i],
                    (unsigned) js->falls[i]);
            }
        }
    }

    fprintf(f, "\nLOG INTEGRITY\n-------------\n");

    {
        static const char *names[OUTLOG_COUNT] = {
            "session.log",
            "jamma.log",
            "sci.log",
            "com.log",
            "acio.log",
            "drum.csv"};

        for (int i = 0; i < OUTLOG_COUNT; i++) {
            fprintf(
                f,
                "  %-12s written %lu B, dropped %lu B%s\n",
                names[i],
                (unsigned long) outlog_written_bytes((enum outlog_stream) i),
                (unsigned long) outlog_dropped_bytes((enum outlog_stream) i),
                outlog_dropped_bytes((enum outlog_stream) i) ?
                    "  <-- DATA LOST" :
                    "");
        }
    }

    fprintf(f, "\nLAST DASHBOARD FRAME\n--------------------\n");

    for (int r = 0; r < dash_text_rows; r++) {
        fprintf(f, "%s\n", dash_text[r]);
    }

    fprintf(
        f,
        "\nFILES\n-----\n"
        "  summary.txt  this file\n"
        "  session.log  everything the tool did and saw, in order\n"
        "  jamma.log    every JAMMA report that differed from the previous "
        "one\n"
        "  sci.log      every P4IO SCI command and every SCI transfer that "
        "carried data (full raw response incl. port/status bytes)\n"
        "  com.log      every byte written to / read from COM ports\n"
        "  acio.log     every ACIO frame decoded on any channel, plus 1 s STAT "
        "lines\n"
        "  drum.csv     every 0x012F drum status frame, decoded + raw "
        "payload\n");
}

/* ------------------------------------------------------------------------ */
/* main                                                                      */
/* ------------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    char summary_path[MAX_PATH];
    FILE *summary;
    bool drum_bus = false;

    GetLocalTime(&start_time);
    shutdown_done = CreateEvent(NULL, TRUE, FALSE, NULL);

    if (!parse_args(argc, argv)) {
        usage(argv[0]);
        return 1;
    }

    if (!outlog_init(opts.out_dir)) {
        return 1;
    }

    log_to_writer(outlog_log_writer, NULL);
    log_set_level(LOG_LEVEL_MISC);
    outlog_set_console_echo(true);

    SetConsoleCtrlHandler(ctrl_handler, TRUE);

    printf(
        "p4io-dm-capture (gitrev " STRINGIFY(GITREV) ")\n"
        "Output folder: %s\n\n"
        "Before starting:\n"
        "  - Power-cycle the cabinet IO, so the drum board is in its power-on "
        "state.\n"
        "  - Close every other program using the P4IO or COM ports.\n"
        "  - Do NOT touch pads or pedals during the scan (about 1 minute).\n\n"
        "When the dashboard appears: hit every pad and pedal several times,\n"
        "one at a time, soft and hard. Then press Q. Send the whole output\n"
        "folder afterwards.\n\n",
        opts.out_dir);

    wait_enter("Press ENTER to start the scan...");

    timeBeginPeriod(1);
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);

    log_info(
        "p4io-dm-capture build %s %s gitrev %s",
        __DATE__,
        __TIME__,
        STRINGIFY(GITREV));

    for (int i = 0; i < argc; i++) {
        log_info("argv[%d] = %s", i, argv[i]);
    }

    outlog_printf(
        OUTLOG_DRUM,
        "t_s,channel,addr,seq,seq_gap,high_tom,low_tom,snare,floor_tom,"
        "left_cymbal,right_cymbal,hihat,unk7,pedals,payload_hex\n");

    if (!opts.no_p4io) {
        say("--- Opening P4IO ---");
        p4io = p4iodrv_open();

        if (!p4io) {
            log_warning(
                "P4IO not opened (not connected or no driver). Continuing with "
                "COM ports only.");
        }
    }

    if (p4io && !opts.no_jamma) {
        say("Starting JAMMA capture thread (runs for the whole session)");
        jamma_start(p4io);
    }

    if (p4io && !opts.no_sci) {
        scan_sci();
    }

    if (!opts.no_com && !stop_requested) {
        scan_com();
    }

    say("--- Initializing ACIO nodes ---");

    for (size_t i = 0; i < n_buses && !stop_requested; i++) {
        struct bus *b = buses[i];
        enum bus_mode mode = BUS_MODE_RAW;

        if (b->node_count > 0) {
            int candidates = bus_init_nodes(b, b->node_count);

            if (candidates > 0) {
                mode = BUS_MODE_STREAM;
                drum_bus = true;
            }
        }

        bus_start_capture(b, mode);
    }

    if (!drum_bus) {
        log_warning(
            "No drum candidate ACIO node found. Capturing raw on %u "
            "channel(s) + JAMMA anyway; hit the pads, the logs will show "
            "whatever arrives.",
            (unsigned) n_buses);
    }

    say("--- Capture running, starting dashboard ---");
    Sleep(500);

    outlog_set_console_echo(false);
    capture_start_us = outlog_now_us();
    dash_setup();

    {
        uint64_t last = outlog_now_us();

        while (!stop_requested) {
            uint64_t now;
            double dt;

            Sleep(DASH_INTERVAL_MS);

            now = outlog_now_us();
            dt = (now - last) / 1e6;
            last = now;

            dash_render(dt > 0 ? dt : 0.2);

            while (_kbhit()) {
                int c = _getch();

                if (c == 'q' || c == 'Q' || c == 27) {
                    InterlockedExchange(&stop_requested, 1);
                }
            }

            if (opts.duration_s &&
                (now - capture_start_us) / 1000000 >= opts.duration_s) {
                InterlockedExchange(&stop_requested, 1);
            }
        }
    }

    dash_restore();
    printf("\nStopping capture...\n");
    log_info("Stop requested, shutting down capture");

    for (size_t i = 0; i < n_buses; i++) {
        bus_stop_capture(buses[i]);
    }

    jamma_stop();

    snprintf(
        summary_path, sizeof(summary_path), "%s\\summary.txt", opts.out_dir);
    summary = fopen(summary_path, "w");

    if (summary) {
        write_summary(summary);
        fclose(summary);
    }

    write_summary(stdout);

    for (size_t i = 0; i < n_buses; i++) {
        bus_destroy(buses[i]);
    }

    if (p4io) {
        p4iodrv_close(p4io);
    }

    log_info("Done");
    outlog_fini();
    timeEndPeriod(1);
    SetEvent(shutdown_done);

    printf(
        "\nAll data written to %s\\ (send the whole folder)\n", opts.out_dir);
    wait_enter("Press ENTER to exit...");

    return 0;
}
