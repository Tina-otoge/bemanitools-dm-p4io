#ifndef P4IO_DM_CAPTURE_OUTLOG_H
#define P4IO_DM_CAPTURE_OUTLOG_H

/* Capture output files.

   Capture threads must never block on disk or console I/O, otherwise a slow
   disk (or a click into the console window) could stall a JAMMA sample or a
   serial drain. Every stream therefore appends to a large in-memory buffer
   under a short lock; a dedicated writer thread swaps the buffer out and
   writes it to disk every few milliseconds. If a buffer ever fills up (disk
   stalled for seconds), the overflow is counted and reported in the summary
   instead of blocking. */

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum outlog_stream {
    OUTLOG_SESSION = 0, /* human readable narrative, every log_* line */
    OUTLOG_JAMMA, /* every JAMMA change */
    OUTLOG_SCI, /* every P4IO SCI transfer that carried data */
    OUTLOG_COM, /* every COM port read/write */
    OUTLOG_ACIO, /* every decoded ACIO frame, any bus */
    OUTLOG_DRUM, /* decoded 0x012F drum frames, CSV */
    OUTLOG_COUNT,
};

bool outlog_init(const char *dir);

/* Stops the writer thread after flushing everything. */
void outlog_fini(void);

void outlog_write(enum outlog_stream stream, const char *data, size_t len);

void outlog_printf(enum outlog_stream stream, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

void outlog_vprintf(enum outlog_stream stream, const char *fmt, va_list ap);

/* Bytes that could not be buffered because a buffer was full. Should always
   be 0; reported in the summary. */
uint64_t outlog_dropped_bytes(enum outlog_stream stream);

uint64_t outlog_written_bytes(enum outlog_stream stream);

const char *outlog_dir(void);

/* Microseconds since outlog_init (QueryPerformanceCounter based). */
uint64_t outlog_now_us(void);

/* When enabled, OUTLOG_SESSION lines are also echoed to stdout. Used during
   the discovery phase; disabled while the dashboard is shown. */
void outlog_set_console_echo(bool enabled);

/* util/log writer that timestamps and routes into OUTLOG_SESSION. */
void outlog_log_writer(void *ctx, const char *chars, size_t nchars);

#endif
