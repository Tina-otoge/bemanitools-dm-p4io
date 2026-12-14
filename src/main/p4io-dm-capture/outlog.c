#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "p4io-dm-capture/outlog.h"

#define OUTLOG_BIG_BUFFER (16 * 1024 * 1024)
#define OUTLOG_SMALL_BUFFER (2 * 1024 * 1024)
#define OUTLOG_FLUSH_INTERVAL_MS 20

struct outlog_buffer {
    CRITICAL_SECTION lock;
    char *data;
    size_t len;
    size_t cap;
    char *spare;
    FILE *file;
    uint64_t dropped;
    uint64_t written;
};

static const char *outlog_file_names[OUTLOG_COUNT] = {
    "session.log",
    "jamma.log",
    "sci.log",
    "com.log",
    "acio.log",
    "drum.csv",
};

static struct outlog_buffer outlog_buffers[OUTLOG_COUNT];
static char outlog_directory[MAX_PATH];
static HANDLE outlog_thread;
static volatile LONG outlog_stop;
static volatile LONG outlog_echo;
static bool outlog_ready;
static LARGE_INTEGER outlog_qpc_freq;
static LARGE_INTEGER outlog_qpc_start;
static CRITICAL_SECTION outlog_echo_lock;

uint64_t outlog_now_us(void)
{
    LARGE_INTEGER now;

    QueryPerformanceCounter(&now);

    return (uint64_t) ((now.QuadPart - outlog_qpc_start.QuadPart) * 1000000LL /
                       outlog_qpc_freq.QuadPart);
}

static void outlog_flush_one(struct outlog_buffer *buf)
{
    char *data;
    size_t len;

    EnterCriticalSection(&buf->lock);
    data = buf->data;
    len = buf->len;
    buf->data = buf->spare;
    buf->len = 0;
    buf->spare = data;
    LeaveCriticalSection(&buf->lock);

    if (len > 0 && buf->file) {
        fwrite(data, 1, len, buf->file);
        fflush(buf->file);
        buf->written += len;
    }
}

static DWORD WINAPI outlog_thread_proc(LPVOID param)
{
    (void) param;

    while (!outlog_stop) {
        for (int i = 0; i < OUTLOG_COUNT; i++) {
            outlog_flush_one(&outlog_buffers[i]);
        }

        Sleep(OUTLOG_FLUSH_INTERVAL_MS);
    }

    for (int i = 0; i < OUTLOG_COUNT; i++) {
        outlog_flush_one(&outlog_buffers[i]);
    }

    return 0;
}

bool outlog_init(const char *dir)
{
    char path[MAX_PATH];

    QueryPerformanceFrequency(&outlog_qpc_freq);
    QueryPerformanceCounter(&outlog_qpc_start);
    InitializeCriticalSection(&outlog_echo_lock);

    snprintf(outlog_directory, sizeof(outlog_directory), "%s", dir);

    if (!CreateDirectoryA(dir, NULL) &&
        GetLastError() != ERROR_ALREADY_EXISTS) {
        fprintf(
            stderr,
            "Cannot create output directory %s (error %lu)\n",
            dir,
            GetLastError());
        return false;
    }

    for (int i = 0; i < OUTLOG_COUNT; i++) {
        struct outlog_buffer *buf = &outlog_buffers[i];

        InitializeCriticalSection(&buf->lock);
        buf->cap =
            i == OUTLOG_SESSION ? OUTLOG_SMALL_BUFFER : OUTLOG_BIG_BUFFER;
        buf->data = malloc(buf->cap);
        buf->spare = malloc(buf->cap);

        if (!buf->data || !buf->spare) {
            fprintf(stderr, "Out of memory allocating log buffers\n");
            return false;
        }

        snprintf(path, sizeof(path), "%s\\%s", dir, outlog_file_names[i]);
        buf->file = fopen(path, "wb");

        if (!buf->file) {
            fprintf(stderr, "Cannot create %s\n", path);
            return false;
        }
    }

    outlog_ready = true;
    outlog_thread = CreateThread(NULL, 0, outlog_thread_proc, NULL, 0, NULL);

    return outlog_thread != NULL;
}

void outlog_fini(void)
{
    if (!outlog_ready) {
        return;
    }

    InterlockedExchange(&outlog_stop, 1);
    WaitForSingleObject(outlog_thread, INFINITE);
    CloseHandle(outlog_thread);

    for (int i = 0; i < OUTLOG_COUNT; i++) {
        if (outlog_buffers[i].file) {
            fclose(outlog_buffers[i].file);
            outlog_buffers[i].file = NULL;
        }
    }

    outlog_ready = false;
}

void outlog_write(enum outlog_stream stream, const char *data, size_t len)
{
    struct outlog_buffer *buf;

    if (!outlog_ready || stream >= OUTLOG_COUNT) {
        return;
    }

    buf = &outlog_buffers[stream];

    EnterCriticalSection(&buf->lock);

    if (buf->len + len <= buf->cap) {
        memcpy(buf->data + buf->len, data, len);
        buf->len += len;
    } else {
        buf->dropped += len;
    }

    LeaveCriticalSection(&buf->lock);

    if (stream == OUTLOG_SESSION && outlog_echo) {
        EnterCriticalSection(&outlog_echo_lock);
        fwrite(data, 1, len, stdout);
        fflush(stdout);
        LeaveCriticalSection(&outlog_echo_lock);
    }
}

void outlog_vprintf(enum outlog_stream stream, const char *fmt, va_list ap)
{
    char line[4096];
    int n;

    n = vsnprintf(line, sizeof(line), fmt, ap);

    if (n < 0) {
        return;
    }

    if ((size_t) n >= sizeof(line)) {
        n = sizeof(line) - 1;
        line[n - 1] = '\n';
    }

    outlog_write(stream, line, (size_t) n);
}

void outlog_printf(enum outlog_stream stream, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    outlog_vprintf(stream, fmt, ap);
    va_end(ap);
}

uint64_t outlog_dropped_bytes(enum outlog_stream stream)
{
    uint64_t v;

    EnterCriticalSection(&outlog_buffers[stream].lock);
    v = outlog_buffers[stream].dropped;
    LeaveCriticalSection(&outlog_buffers[stream].lock);

    return v;
}

uint64_t outlog_written_bytes(enum outlog_stream stream)
{
    return outlog_buffers[stream].written;
}

const char *outlog_dir(void)
{
    return outlog_directory;
}

void outlog_set_console_echo(bool enabled)
{
    InterlockedExchange(&outlog_echo, enabled ? 1 : 0);
}

void outlog_log_writer(void *ctx, const char *chars, size_t nchars)
{
    char prefix[32];
    uint64_t now = outlog_now_us();
    int n;

    (void) ctx;

    n = snprintf(
        prefix,
        sizeof(prefix),
        "[%7u.%03u] ",
        (unsigned) (now / 1000000),
        (unsigned) ((now / 1000) % 1000));

    /* Two writes can interleave with another thread's line in the file; keep
       it a single write instead. */
    {
        char line[1024];

        if ((size_t) n + nchars < sizeof(line)) {
            memcpy(line, prefix, n);
            memcpy(line + n, chars, nchars);
            outlog_write(OUTLOG_SESSION, line, n + nchars);
        } else {
            outlog_write(OUTLOG_SESSION, chars, nchars);
        }
    }
}
