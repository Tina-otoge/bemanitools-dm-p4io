#define LOG_MODULE "dmcap-jamma"

#include <windows.h>

#include <stdio.h>
#include <string.h>

#include "p4iodrv/device.h"

#include "p4io-dm-capture/jamma.h"
#include "p4io-dm-capture/outlog.h"

#include "util/log.h"

static struct p4iodrv_ctx *jamma_ctx;
static HANDLE jamma_thread;
static volatile LONG jamma_stop_flag;
static struct jamma_stats jamma_stats;

/* Read index at which each bit last left its baseline value. */
static uint64_t jamma_pulse_start[128];

static DWORD WINAPI jamma_thread_proc(LPVOID param)
{
    uint32_t prev[4];
    uint32_t cur[4];
    bool have_prev = false;
    uint64_t prev_us = 0;
    uint32_t consecutive_fails = 0;
    uint64_t rate_window_start = 0;
    uint64_t rate_window_reads = 0;
    bool yield = false;

    (void) param;

    /* Keep this thread ahead of everything else in the process so it is never
       late. It is not known whether the driver blocks until the next
       interrupt report or returns the latest state immediately; if reads come
       back faster than 10 kHz (no blocking), yield after each read so a weak
       PC is not starved, which still samples far faster than any pad. */
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    jamma_stats.shortest_pulse_reads = UINT32_MAX;

    outlog_printf(
        OUTLOG_JAMMA,
        "# every JAMMA report that differs from the previous one\n"
        "# t_s read_index j0 j1 j2 j3 | xor0 xor1 xor2 xor3 | bit edges "
        "(+wNbM = bit M of word N went 0->1, - = 1->0)\n");

    while (!jamma_stop_flag) {
        uint64_t now;

        if (!p4iodrv_read_jamma(jamma_ctx, cur)) {
            jamma_stats.fails++;
            consecutive_fails++;

            if (consecutive_fails == 1 || consecutive_fails % 1000 == 0) {
                outlog_printf(
                    OUTLOG_JAMMA,
                    "%10.6f READ FAILED (consecutive %u)\n",
                    outlog_now_us() / 1e6,
                    (unsigned) consecutive_fails);
            }

            Sleep(1);
            continue;
        }

        consecutive_fails = 0;
        now = outlog_now_us();
        jamma_stats.reads++;

        if (now - rate_window_start >= 100000) {
            bool fast = jamma_stats.reads - rate_window_reads > 1000;

            if (fast != yield) {
                yield = fast;
                outlog_printf(
                    OUTLOG_JAMMA,
                    "%10.6f NOTE driver returns > 10k reports/s, yielding "
                    "between reads: %s\n",
                    now / 1e6,
                    yield ? "on" : "off");
            }

            rate_window_start = now;
            rate_window_reads = jamma_stats.reads;
        }

        if (yield) {
            SwitchToThread();
        }

        if (!have_prev) {
            memcpy(prev, cur, sizeof(prev));
            memcpy(jamma_stats.baseline, cur, sizeof(cur));
            jamma_stats.first_us = now;
            have_prev = true;

            for (int w = 0; w < 4; w++) {
                jamma_stats.cur[w] = cur[w];
            }

            outlog_printf(
                OUTLOG_JAMMA,
                "%10.6f %lu %08X %08X %08X %08X | BASELINE\n",
                now / 1e6,
                (unsigned long) jamma_stats.reads,
                cur[0],
                cur[1],
                cur[2],
                cur[3]);
            prev_us = now;
            continue;
        }

        {
            uint32_t gap = (uint32_t) (now - prev_us);

            if (gap > jamma_stats.max_gap_us) {
                jamma_stats.max_gap_us = gap;
            }
            if (gap > 2000) {
                jamma_stats.gaps_over_2ms++;
            }
            if (gap > 5000) {
                jamma_stats.gaps_over_5ms++;
            }
            if (gap > 20000) {
                jamma_stats.gaps_over_20ms++;
            }

            prev_us = now;
        }

        jamma_stats.last_us = now;

        if (memcmp(prev, cur, sizeof(cur)) != 0) {
            char edges[1024];
            size_t pos = 0;
            uint32_t diff[4];

            edges[0] = '\0';

            for (int w = 0; w < 4; w++) {
                diff[w] = prev[w] ^ cur[w];
                jamma_stats.ever_changed[w] |= diff[w];
                jamma_stats.cur[w] = cur[w];

                for (int b = 0; b < 32; b++) {
                    int idx = w * 32 + b;
                    bool now_set;
                    bool base_set;

                    if (!(diff[w] & (1u << b))) {
                        continue;
                    }

                    now_set = (cur[w] >> b) & 1;
                    base_set = (jamma_stats.baseline[w] >> b) & 1;

                    if (now_set) {
                        jamma_stats.rises[idx]++;
                    } else {
                        jamma_stats.falls[idx]++;
                    }

                    if (now_set != base_set) {
                        jamma_pulse_start[idx] = jamma_stats.reads;
                    } else if (jamma_pulse_start[idx] != 0) {
                        uint64_t len =
                            jamma_stats.reads - jamma_pulse_start[idx];

                        if (len < jamma_stats.shortest_pulse_reads) {
                            jamma_stats.shortest_pulse_reads = (uint32_t) len;
                        }
                    }

                    if (pos + 12 < sizeof(edges)) {
                        pos += snprintf(
                            edges + pos,
                            sizeof(edges) - pos,
                            " %cw%db%d",
                            now_set ? '+' : '-',
                            w,
                            b);
                    }
                }
            }

            jamma_stats.changes++;

            outlog_printf(
                OUTLOG_JAMMA,
                "%10.6f %lu %08X %08X %08X %08X | %08X %08X %08X %08X |%s\n",
                now / 1e6,
                (unsigned long) jamma_stats.reads,
                cur[0],
                cur[1],
                cur[2],
                cur[3],
                diff[0],
                diff[1],
                diff[2],
                diff[3],
                edges);

            memcpy(prev, cur, sizeof(prev));
        }
    }

    return 0;
}

bool jamma_start(struct p4iodrv_ctx *ctx)
{
    jamma_ctx = ctx;
    jamma_stop_flag = 0;
    jamma_thread = CreateThread(NULL, 0, jamma_thread_proc, NULL, 0, NULL);

    return jamma_thread != NULL;
}

void jamma_stop(void)
{
    if (!jamma_thread) {
        return;
    }

    InterlockedExchange(&jamma_stop_flag, 1);
    WaitForSingleObject(jamma_thread, INFINITE);
    CloseHandle(jamma_thread);
    jamma_thread = NULL;
}

const struct jamma_stats *jamma_get_stats(void)
{
    return &jamma_stats;
}
