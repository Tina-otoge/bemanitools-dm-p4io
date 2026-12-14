#define LOG_MODULE "dmcap-sci"

// clang-format off
// Don't format because the order is important here
#include <windows.h>
#include <setupapi.h>
// clang-format on

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "p4io/cmd.h"
#include "p4io/guid.h"
#include "p4iodrv/device.h"

#include "p4io-dm-capture/acio-stream.h"
#include "p4io-dm-capture/outlog.h"
#include "p4io-dm-capture/sci.h"

#include "util/defs.h"
#include "util/log.h"

/* port byte + 59 tx bytes = 60 byte max P4IO payload */
#define SCI_MAX_TX (P4IO_MAX_PAYLOAD - 1)

struct sci_impl {
    uint8_t port;
    uint32_t idle_sig;
    bool idle_sig_valid;
    uint64_t idle_repeats;
};

/* A P4IO bulk command must be answered in about a millisecond. If nothing
   arrives within this time the device ignored the command (possible with a
   wrong SCI_MNG_OPEN guess): give up instead of hanging forever. */
#define SCI_BULK_TIMEOUT_MS 1000

static struct p4iodrv_ctx *sci_p4io;
static CRITICAL_SECTION sci_lock;
static bool sci_lock_ready;

/* Own bulk handle, opened overlapped so every write/read has a timeout.
   p4iodrv's handle is synchronous: a command the device never answers would
   block forever. */
static HANDLE sci_bulk = INVALID_HANDLE_VALUE;
static HANDLE sci_bulk_event;
static uint8_t sci_bulk_seq = 0x80;
static uint64_t sci_timeouts;
static uint64_t sci_resyncs;
static bool sci_bulk_ever_ok;

static const uint32_t sci_bauds[5] = {9600, 19200, 38400, 57600, 115200};

static HANDLE sci_open_bulk_overlapped(void)
{
    HANDLE handle = INVALID_HANDLE_VALUE;
    HDEVINFO set;
    SP_DEVICE_INTERFACE_DATA iface;
    PSP_DEVICE_INTERFACE_DETAIL_DATA_W detail = NULL;
    DWORD size = 0;
    wchar_t path[MAX_PATH + 16];

    set = SetupDiGetClassDevsW(
        &p4io_guid, NULL, NULL, DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);

    if (set == INVALID_HANDLE_VALUE) {
        return INVALID_HANDLE_VALUE;
    }

    iface.cbSize = sizeof(iface);

    if (!SetupDiEnumDeviceInterfaces(set, NULL, &p4io_guid, 0, &iface)) {
        goto out;
    }

    SetupDiGetDeviceInterfaceDetailW(set, &iface, NULL, 0, &size, NULL);
    detail = malloc(size);

    if (!detail) {
        goto out;
    }

    detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

    if (!SetupDiGetDeviceInterfaceDetailW(
            set, &iface, detail, size, NULL, NULL)) {
        goto out;
    }

    _snwprintf(path, lengthof(path), L"%ls\\p4io", detail->DevicePath);
    path[lengthof(path) - 1] = L'\0';

    handle = CreateFileW(
        path,
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL,
        OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED,
        NULL);

out:
    free(detail);
    SetupDiDestroyDeviceInfoList(set);

    return handle;
}

void sci_init(struct p4iodrv_ctx *p4io)
{
    sci_p4io = p4io;

    if (!sci_lock_ready) {
        InitializeCriticalSection(&sci_lock);
        sci_lock_ready = true;
    }

    if (sci_bulk == INVALID_HANDLE_VALUE) {
        sci_bulk = sci_open_bulk_overlapped();
        sci_bulk_event = CreateEvent(NULL, TRUE, FALSE, NULL);

        if (sci_bulk == INVALID_HANDLE_VALUE) {
            log_warning(
                "Could not open an overlapped P4IO bulk handle (error %lu); "
                "falling back to p4iodrv (no timeouts: a command the P4IO "
                "never answers would hang the tool)",
                GetLastError());
        } else {
            log_info("Opened own overlapped P4IO bulk handle (1 s timeouts)");
        }
    }
}

void sci_get_counters(uint64_t *timeouts, uint64_t *resyncs, bool *overlapped)
{
    *timeouts = sci_timeouts;
    *resyncs = sci_resyncs;
    *overlapped = sci_bulk != INVALID_HANDLE_VALUE;
}

/* Wait for an overlapped operation; cancel it on timeout. */
static bool sci_wait(OVERLAPPED *ov, DWORD *bytes, bool *timed_out)
{
    DWORD wait = WaitForSingleObject(ov->hEvent, SCI_BULK_TIMEOUT_MS);

    *timed_out = false;

    if (wait != WAIT_OBJECT_0) {
        CancelIo(sci_bulk);
        GetOverlappedResult(sci_bulk, ov, bytes, TRUE);
        *timed_out = true;
        return false;
    }

    return GetOverlappedResult(sci_bulk, ov, bytes, FALSE) != 0;
}

static bool sci_bulk_transfer_overlapped(
    uint8_t cmd,
    const uint8_t *req,
    size_t req_len,
    uint8_t *resp,
    size_t resp_max,
    size_t *resp_len)
{
    uint8_t out[4 + P4IO_MAX_PAYLOAD];
    uint8_t in[128];
    uint8_t seq = sci_bulk_seq++;
    OVERLAPPED ov;
    DWORD n = 0;
    bool timed_out;

    *resp_len = 0;

    out[0] = P4IO_SOF;
    out[1] = cmd;
    out[2] = seq;
    out[3] = (uint8_t) req_len;
    if (req_len) {
        memcpy(out + 4, req, req_len);
    }

    memset(&ov, 0, sizeof(ov));
    ov.hEvent = sci_bulk_event;
    ResetEvent(sci_bulk_event);

    if (!WriteFile(sci_bulk, out, (DWORD) (4 + req_len), NULL, &ov) &&
        GetLastError() != ERROR_IO_PENDING) {
        log_warning("P4IO bulk write failed (%lu)", GetLastError());
        return false;
    }

    if (!sci_wait(&ov, &n, &timed_out)) {
        if (timed_out) {
            sci_timeouts++;
            log_warning("P4IO bulk write of cmd 0x%02X timed out", cmd);
        } else {
            log_warning("P4IO bulk write failed (%lu)", GetLastError());
        }
        return false;
    }

    /* Read until the answer with our seq arrives. A late answer to an
       earlier, timed out command is skipped (resync). */
    for (int attempt = 0; attempt < 4; attempt++) {
        memset(&ov, 0, sizeof(ov));
        ov.hEvent = sci_bulk_event;
        ResetEvent(sci_bulk_event);

        /* 65 bytes: the driver can stall on 64 (see p4iodrv/usb.c) */
        if (!ReadFile(sci_bulk, in, 65, NULL, &ov) &&
            GetLastError() != ERROR_IO_PENDING) {
            log_warning("P4IO bulk read failed (%lu)", GetLastError());
            return false;
        }

        if (!sci_wait(&ov, &n, &timed_out)) {
            if (timed_out) {
                sci_timeouts++;
                log_warning(
                    "P4IO did not answer cmd 0x%02X within %u ms",
                    cmd,
                    SCI_BULK_TIMEOUT_MS);
            } else {
                log_warning("P4IO bulk read failed (%lu)", GetLastError());
            }
            return false;
        }

        if (n < 4 || in[0] != P4IO_SOF) {
            log_warning("P4IO bulk answer malformed (%u bytes)", (unsigned) n);
            continue;
        }

        if (in[2] != seq) {
            sci_resyncs++;
            log_warning(
                "P4IO answer seq %u (cmd 0x%02X) != ours %u, skipping stale "
                "answer",
                in[2],
                in[1],
                seq);
            continue;
        }

        {
            size_t len = in[3];

            if (len > n - 4) {
                len = n - 4;
            }
            if (len > resp_max) {
                len = resp_max;
            }

            memcpy(resp, in + 4, len);
            *resp_len = len;
        }

        return true;
    }

    return false;
}

/* All SCI-related bulk traffic goes through here. */
static bool sci_bulk_transfer(
    uint8_t cmd,
    const uint8_t *req,
    size_t req_len,
    uint8_t *resp,
    size_t resp_max,
    size_t *resp_len)
{
    bool ok;

    EnterCriticalSection(&sci_lock);

    if (sci_bulk != INVALID_HANDLE_VALUE) {
        uint64_t timeouts_before = sci_timeouts;

        ok = sci_bulk_transfer_overlapped(
            cmd, req, req_len, resp, resp_max, resp_len);

        if (ok) {
            sci_bulk_ever_ok = true;
        } else if (!sci_bulk_ever_ok && sci_timeouts == timeouts_before) {
            /* Hard error on the very first use: the driver probably does not
               support overlapped I/O. Use p4iodrv's synchronous path. */
            log_warning(
                "Overlapped P4IO bulk I/O does not work with this driver, "
                "falling back to p4iodrv (no timeouts)");
            CloseHandle(sci_bulk);
            sci_bulk = INVALID_HANDLE_VALUE;
            ok = p4iodrv_cmd_raw(
                sci_p4io, cmd, req, req_len, resp, resp_max, resp_len);
        }
    } else {
        ok = p4iodrv_cmd_raw(
            sci_p4io, cmd, req, req_len, resp, resp_max, resp_len);
    }

    LeaveCriticalSection(&sci_lock);

    return ok;
}

static bool sci_xfer(
    struct transport *t,
    const uint8_t *tx,
    size_t tx_len,
    uint8_t *rx,
    size_t rx_max,
    size_t *rx_len)
{
    struct sci_impl *impl = t->impl;
    uint8_t req[P4IO_MAX_PAYLOAD];
    uint8_t resp[P4IO_MAX_PAYLOAD];
    size_t resp_len = 0;
    size_t data_len = 0;
    uint8_t status = 0;
    bool unusual = false;
    uint64_t t0;
    uint64_t t1;
    uint32_t dt;
    bool ok;
    char tx_hex[200];
    char resp_hex[200];

    *rx_len = 0;

    if (tx_len > SCI_MAX_TX) {
        tx_len = SCI_MAX_TX;
    }

    req[0] = impl->port;

    if (tx_len) {
        memcpy(req + 1, tx, tx_len);
    }

    memset(resp, 0, sizeof(resp));

    t0 = outlog_now_us();
    ok = sci_bulk_transfer(
        P4IO_CMD_SCI_UPDATE, req, 1 + tx_len, resp, sizeof(resp), &resp_len);
    t1 = outlog_now_us();

    dt = (uint32_t) (t1 - t0);

    if (dt > t->stats.max_xfer_us) {
        t->stats.max_xfer_us = dt;
    }

    t->stats.xfers++;

    if (!ok) {
        t->stats.xfer_failures++;
        outlog_printf(
            OUTLOG_SCI,
            "%10.6f SCI%u FAIL tx[%u]=%s\n",
            t0 / 1e6,
            impl->port,
            (unsigned) tx_len,
            acio_stream_hex(tx, tx_len, tx_hex, sizeof(tx_hex)));
        return false;
    }

    t->stats.tx_bytes += tx_len;

    if (resp_len >= 2) {
        status = resp[1];
        data_len = resp_len - 2;

        if (resp[0] != impl->port) {
            unusual = true;
        }
    } else {
        unusual = true;
    }

    if (data_len > rx_max) {
        data_len = rx_max;
    }

    if (data_len) {
        memcpy(rx, resp + 2, data_len);
        t->stats.xfers_with_rx++;
        t->stats.rx_bytes += data_len;
    }

    *rx_len = data_len;
    t->stats.last_status = status;

    if (status != 0) {
        t->stats.status_nonzero++;
    }

    if (tx_len == 0 && data_len == 0) {
        /* Idle poll. Logging every one would be thousands of identical lines
           per second; log only when the idle response changes. */
        uint32_t sig = ((uint32_t) resp_len << 16) |
            ((uint32_t) (resp_len >= 1 ? resp[0] : 0) << 8) | status;

        if (impl->idle_sig_valid && impl->idle_sig == sig) {
            impl->idle_repeats++;
            return true;
        }

        outlog_printf(
            OUTLOG_SCI,
            "%10.6f SCI%u IDLE resp[%u]=%s (previous idle response repeated "
            "%lu times)%s\n",
            t0 / 1e6,
            impl->port,
            (unsigned) resp_len,
            acio_stream_hex(resp, resp_len, resp_hex, sizeof(resp_hex)),
            (unsigned long) impl->idle_repeats,
            unusual ? " UNUSUAL" : "");

        impl->idle_sig = sig;
        impl->idle_sig_valid = true;
        impl->idle_repeats = 0;

        return true;
    }

    /* Log the full response including port and status byte, so the next
       person can re-interpret the framing if our assumption is wrong. */
    outlog_printf(
        OUTLOG_SCI,
        "%10.6f SCI%u tx[%u]=%s | resp[%u]=%s%s\n",
        t0 / 1e6,
        impl->port,
        (unsigned) tx_len,
        acio_stream_hex(tx, tx_len, tx_hex, sizeof(tx_hex)),
        (unsigned) resp_len,
        acio_stream_hex(resp, resp_len, resp_hex, sizeof(resp_hex)),
        unusual ? " UNUSUAL" : "");

    return true;
}

static void sci_close(struct transport *t)
{
    free(t->impl);
    free(t);
}

struct transport *sci_transport_create(uint8_t port)
{
    struct transport *t = calloc(1, sizeof(*t));
    struct sci_impl *impl = calloc(1, sizeof(*impl));

    impl->port = port;

    snprintf(t->name, sizeof(t->name), "P4IO-SCI%u", port);
    t->max_tx = SCI_MAX_TX;
    t->xfer = sci_xfer;
    t->close = sci_close;
    t->impl = impl;

    return t;
}

bool sci_command(
    uint8_t cmd,
    const uint8_t *payload,
    size_t len,
    uint8_t *resp,
    size_t resp_max,
    size_t *resp_len)
{
    uint8_t local_resp[P4IO_MAX_PAYLOAD];
    size_t n = 0;
    bool ok;
    char req_hex[200];
    char resp_hex[200];
    uint64_t t0 = outlog_now_us();

    memset(local_resp, 0, sizeof(local_resp));

    ok = sci_bulk_transfer(
        cmd, payload, len, local_resp, sizeof(local_resp), &n);

    outlog_printf(
        OUTLOG_SCI,
        "%10.6f CMD 0x%02X req[%u]=%s -> %s resp[%u]=%s\n",
        t0 / 1e6,
        cmd,
        (unsigned) len,
        acio_stream_hex(payload, len, req_hex, sizeof(req_hex)),
        ok ? "ok" : "FAILED",
        (unsigned) n,
        acio_stream_hex(local_resp, n, resp_hex, sizeof(resp_hex)));

    if (resp && resp_max) {
        memcpy(resp, local_resp, n < resp_max ? n : resp_max);
    }

    if (resp_len) {
        *resp_len = ok ? n : 0;
    }

    return ok;
}

size_t
sci_open_candidates(uint8_t port, struct sci_open_candidate *out, size_t max)
{
    size_t n = 0;

#define SCI_ADD(...)                                                   \
    do {                                                               \
        if (n < max) {                                                 \
            snprintf(out[n].label, sizeof(out[n].label), __VA_ARGS__); \
            n++;                                                       \
        }                                                              \
    } while (0)

    /* 0: no open command at all (maybe the port is live after INIT) */
    if (n < max) {
        out[n].len = 0;
    }
    SCI_ADD("no SCI_MNG_OPEN sent");

    /* 1: port index only */
    if (n < max) {
        out[n].payload[0] = port;
        out[n].len = 1;
    }
    SCI_ADD("[port]");

    /* 2..6: port + rate code. libdevice's p4io_sci_setparam maps the five
       rates 9600..115200 to something; an index is the simplest guess.
       Fastest rates first, ACIO usually runs at 57600 or 115200. */
    for (int code = 4; code >= 0; code--) {
        if (n < max) {
            out[n].payload[0] = port;
            out[n].payload[1] = (uint8_t) code;
            out[n].len = 2;
        }
        SCI_ADD("[port, code %d] (%u baud if indexed)", code, sci_bauds[code]);
    }

    /* 7..11: port + baud as 32 bit little endian */
    for (int i = 4; i >= 0; i--) {
        uint32_t b = sci_bauds[i];

        if (n < max) {
            out[n].payload[0] = port;
            out[n].payload[1] = (uint8_t) (b & 0xFF);
            out[n].payload[2] = (uint8_t) ((b >> 8) & 0xFF);
            out[n].payload[3] = (uint8_t) ((b >> 16) & 0xFF);
            out[n].payload[4] = (uint8_t) ((b >> 24) & 0xFF);
            out[n].len = 5;
        }
        SCI_ADD("[port, %u as u32 LE]", b);
    }

    /* 12..16: port + baud as 32 bit big endian */
    for (int i = 4; i >= 0; i--) {
        uint32_t b = sci_bauds[i];

        if (n < max) {
            out[n].payload[0] = port;
            out[n].payload[1] = (uint8_t) ((b >> 24) & 0xFF);
            out[n].payload[2] = (uint8_t) ((b >> 16) & 0xFF);
            out[n].payload[3] = (uint8_t) ((b >> 8) & 0xFF);
            out[n].payload[4] = (uint8_t) (b & 0xFF);
            out[n].len = 5;
        }
        SCI_ADD("[port, %u as u32 BE]", b);
    }

#undef SCI_ADD

    return n;
}

static int sci_hex_digit(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

size_t sci_parse_hex(const char *str, uint8_t *out, size_t max)
{
    size_t n = 0;

    while (*str) {
        int hi;
        int lo;

        if (isspace((unsigned char) *str) || *str == ',' || *str == ':' ||
            *str == '-') {
            str++;
            continue;
        }

        hi = sci_hex_digit(str[0]);
        lo = str[1] ? sci_hex_digit(str[1]) : -1;

        if (hi < 0 || lo < 0 || n >= max) {
            return 0;
        }

        out[n++] = (uint8_t) ((hi << 4) | lo);
        str += 2;
    }

    return n;
}
