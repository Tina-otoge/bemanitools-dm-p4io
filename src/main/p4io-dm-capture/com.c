#define LOG_MODULE "dmcap-com"

#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "p4io-dm-capture/acio-stream.h"
#include "p4io-dm-capture/com.h"
#include "p4io-dm-capture/outlog.h"

#include "util/log.h"

#define COM_MAX_TX 512

struct com_impl {
    HANDLE handle;
    char name[16];
    uint32_t baud;
};

size_t com_enumerate(struct com_port_info *out, size_t max)
{
    HKEY key;
    size_t n = 0;

    if (RegOpenKeyExA(
            HKEY_LOCAL_MACHINE,
            "HARDWARE\\DEVICEMAP\\SERIALCOMM",
            0,
            KEY_READ,
            &key) != ERROR_SUCCESS) {
        log_warning("No HARDWARE\\DEVICEMAP\\SERIALCOMM key: no COM ports?");
        return 0;
    }

    for (DWORD index = 0; n < max; index++) {
        char value_name[128];
        BYTE data[64];
        DWORD value_name_len = sizeof(value_name);
        DWORD data_len = sizeof(data) - 1;
        DWORD type;
        LONG res = RegEnumValueA(
            key,
            index,
            value_name,
            &value_name_len,
            NULL,
            &type,
            data,
            &data_len);

        if (res == ERROR_NO_MORE_ITEMS) {
            break;
        }

        if (res != ERROR_SUCCESS || type != REG_SZ) {
            continue;
        }

        data[data_len] = '\0';

        snprintf(out[n].name, sizeof(out[n].name), "%s", (const char *) data);
        snprintf(out[n].device, sizeof(out[n].device), "%s", value_name);
        n++;
    }

    RegCloseKey(key);

    return n;
}

static bool com_xfer(
    struct transport *t,
    const uint8_t *tx,
    size_t tx_len,
    uint8_t *rx,
    size_t rx_max,
    size_t *rx_len)
{
    struct com_impl *impl = t->impl;
    DWORD n = 0;
    uint64_t t0 = outlog_now_us();
    uint64_t t1;
    uint32_t dt;
    char hex[1600];

    *rx_len = 0;
    t->stats.xfers++;

    if (tx_len) {
        DWORD written = 0;

        if (!WriteFile(impl->handle, tx, (DWORD) tx_len, &written, NULL)) {
            t->stats.xfer_failures++;
            outlog_printf(
                OUTLOG_COM,
                "%10.6f %s WRITE FAILED err=%lu\n",
                t0 / 1e6,
                t->name,
                GetLastError());
            return false;
        }

        t->stats.tx_bytes += written;
        outlog_printf(
            OUTLOG_COM,
            "%10.6f %s tx[%u]=%s\n",
            t0 / 1e6,
            t->name,
            (unsigned) written,
            acio_stream_hex(tx, written, hex, sizeof(hex)));
    }

    /* Timeouts are set up so this returns as soon as any byte is there, or
       after ~2 ms with nothing. The driver buffers everything in between, so
       no byte is lost while we are busy elsewhere. */
    if (!ReadFile(impl->handle, rx, (DWORD) rx_max, &n, NULL)) {
        DWORD errors = 0;
        COMSTAT comstat;

        ClearCommError(impl->handle, &errors, &comstat);
        t->stats.xfer_failures++;
        outlog_printf(
            OUTLOG_COM,
            "%10.6f %s READ FAILED err=%lu comm_errors=0x%lX\n",
            t0 / 1e6,
            t->name,
            GetLastError(),
            errors);
        return false;
    }

    t1 = outlog_now_us();
    dt = (uint32_t) (t1 - t0);

    if (dt > t->stats.max_xfer_us) {
        t->stats.max_xfer_us = dt;
    }

    if (n > 0) {
        DWORD errors = 0;
        COMSTAT comstat;

        /* Overruns/framing errors at the UART are reported here. A framing
           error storm is also a strong hint that the baud rate is wrong. */
        if (ClearCommError(impl->handle, &errors, &comstat) && errors) {
            t->stats.status_nonzero++;
            t->stats.last_status = (uint8_t) errors;
        }

        t->stats.xfers_with_rx++;
        t->stats.rx_bytes += n;
        outlog_printf(
            OUTLOG_COM,
            "%10.6f %s rx[%u]=%s%s\n",
            t1 / 1e6,
            t->name,
            (unsigned) n,
            acio_stream_hex(rx, n, hex, sizeof(hex)),
            errors ? " (UART error flags set)" : "");
    }

    *rx_len = n;

    return true;
}

static void com_close(struct transport *t)
{
    struct com_impl *impl = t->impl;

    if (impl->handle != INVALID_HANDLE_VALUE) {
        CloseHandle(impl->handle);
    }

    free(impl);
    free(t);
}

struct transport *com_transport_open(const char *name, uint32_t baud)
{
    char path[64];
    HANDLE handle;
    COMMTIMEOUTS ct;
    DCB dcb;
    struct transport *t;
    struct com_impl *impl;

    snprintf(path, sizeof(path), "\\\\.\\%s", name);

    handle = CreateFileA(
        path,
        GENERIC_READ | GENERIC_WRITE,
        0,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL);

    if (handle == INVALID_HANDLE_VALUE) {
        log_warning(
            "%s: cannot open (error %lu, in use by another program?)",
            name,
            GetLastError());
        return NULL;
    }

    SetupComm(handle, 0x10000, 0x10000);
    PurgeComm(
        handle, PURGE_TXABORT | PURGE_RXABORT | PURGE_TXCLEAR | PURGE_RXCLEAR);

    memset(&dcb, 0, sizeof(dcb));
    dcb.DCBlength = sizeof(dcb);

    if (!GetCommState(handle, &dcb)) {
        log_warning("%s: GetCommState failed (%lu)", name, GetLastError());
        CloseHandle(handle);
        return NULL;
    }

    /* Same line settings as aciodrv. */
    dcb.BaudRate = baud;
    dcb.fBinary = TRUE;
    dcb.fParity = FALSE;
    dcb.fOutxCtsFlow = FALSE;
    dcb.fOutxDsrFlow = FALSE;
    dcb.fDtrControl = DTR_CONTROL_ENABLE;
    dcb.fDsrSensitivity = FALSE;
    dcb.fOutX = FALSE;
    dcb.fInX = FALSE;
    dcb.fErrorChar = FALSE;
    dcb.fNull = FALSE;
    dcb.fRtsControl = RTS_CONTROL_ENABLE;
    dcb.fAbortOnError = FALSE;
    dcb.ByteSize = 8;
    dcb.Parity = NOPARITY;
    dcb.StopBits = ONESTOPBIT;

    if (!SetCommState(handle, &dcb)) {
        log_warning(
            "%s: SetCommState(%u baud) failed (%lu)",
            name,
            (unsigned) baud,
            GetLastError());
        CloseHandle(handle);
        return NULL;
    }

    /* ReadFile returns immediately when bytes are buffered, otherwise waits
       at most ReadTotalTimeoutConstant ms for the first byte. */
    ct.ReadIntervalTimeout = MAXDWORD;
    ct.ReadTotalTimeoutMultiplier = MAXDWORD;
    ct.ReadTotalTimeoutConstant = 2;
    ct.WriteTotalTimeoutMultiplier = 0;
    ct.WriteTotalTimeoutConstant = 200;

    if (!SetCommTimeouts(handle, &ct)) {
        log_warning("%s: SetCommTimeouts failed (%lu)", name, GetLastError());
        CloseHandle(handle);
        return NULL;
    }

    EscapeCommFunction(handle, SETDTR);
    EscapeCommFunction(handle, SETRTS);

    t = calloc(1, sizeof(*t));
    impl = calloc(1, sizeof(*impl));

    impl->handle = handle;
    impl->baud = baud;
    snprintf(impl->name, sizeof(impl->name), "%s", name);

    snprintf(t->name, sizeof(t->name), "%s@%u", name, (unsigned) baud);
    t->max_tx = COM_MAX_TX;
    t->xfer = com_xfer;
    t->close = com_close;
    t->impl = impl;

    outlog_printf(
        OUTLOG_COM, "%10.6f %s OPENED\n", outlog_now_us() / 1e6, t->name);

    return t;
}
