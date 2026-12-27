/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The kernel's own log, on disk (I5b). See include/vibeos/logsink.h for why.
 *
 * ---- the three decisions in here that are not obvious ----------------------
 *
 * **No lock on the write path.** The one context that most needs to write is a
 * panic handler, where another core may hold any lock and the scheduler is
 * parked - so a lock here is a way for the last line before a crash to be the
 * line that never arrives. Instead: the sequence number is a single atomic
 * fetch-add, the slot is derived from it, so two cores writing at the same
 * instant get different sequence numbers and therefore different sectors and
 * never touch each other's. The only other shared state is the staging buffer,
 * and there is one per core.
 *
 * **No header update per record.** The obvious design keeps a head pointer in
 * sector 0 and writes it after each record. That is a second thing to lose at
 * exactly the wrong moment, and it doubles the I/O on the path whose latency
 * matters most. Every record carries its own sequence number instead, and the
 * head is *recovered* at attach, by looking for it: a small medium is read
 * whole, a large one where the head can be (log_find_head, #104).
 *
 * **Write-through, never write-back, and never through the block cache.** The
 * last few lines before a crash are the entire point. This is the same
 * ordering contract the barrier in I4 provides, used for the opposite reason:
 * the journal wants ordering so it can batch, this wants it to refuse to.
 *
 * ---- and one that is a trap ------------------------------------------------
 *
 * A record checksum covers its own header including the sequence number, and
 * the reason is narrower than it first looks. It is not what catches a stale
 * slot after a wrap - the reader compares the sequence it got against the one
 * it asked for, and that catches it whatever the checksum covers. The first
 * version of this comment claimed otherwise, and sabotaging the rule was
 * caught by nothing, which is how the claim was found to be wrong.
 *
 * Attach is where it matters. Recovering the head means calling log_valid with
 * no sequence to compare against - there is nothing to compare against yet -
 * so a slot whose sequence bytes were disturbed would be taken at face value,
 * and one flipped high bit would set the next sequence to something enormous
 * for the rest of the life of the medium. The checksum is the only thing
 * between a torn sector and a log that can never wrap correctly again.
 */

#include "vibeos/logsink.h"
#include "vibeos/mbz.h"

#define LOG_MAGIC 0x564C4F47u   /* "VLOG" */

static vibeos_logsink_dev_t g_dev;
static int g_ready;
static uint64_t g_next_seq;
static uint64_t g_capacity;
static vibeos_logsink_stats_t g_stats;
static uint32_t (*g_cpu_id)(void);

/* One per core, so the write path needs no lock. See the note above. */
static uint8_t g_stage[VIBEOS_LOGSINK_MAX_CPUS][VIBEOS_LOGSINK_SECTOR];

static uint32_t log_cpu(void) {
    uint32_t id = g_cpu_id ? g_cpu_id() : 0u;
    return (id < VIBEOS_LOGSINK_MAX_CPUS) ? id : 0u;
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put64(uint8_t *p, uint64_t v) {
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

static uint64_t get64(const uint8_t *p) {
    return (uint64_t)get32(p) | ((uint64_t)get32(p + 4) << 32);
}

/* Not a cryptographic checksum and not trying to be. What it has to catch is a
 * torn sector and a stale slot, and for those a sum over every byte is enough.
 * It covers the sequence number deliberately - see the trap above. */
static uint32_t log_sum(const uint8_t *sec) {
    uint32_t sum = 0x811C9DC5u;
    uint32_t i;
    for (i = 0; i < VIBEOS_LOGSINK_SECTOR; i++) {
        if (i >= 20u && i < 24u) {
            continue;         /* the checksum field itself */
        }
        sum = (sum ^ sec[i]) * 16777619u;
    }
    return sum;
}

/*  0..3   magic
 *  4..11  seq
 * 12..15  len
 * 16..19  reserved
 * 20..23  checksum
 * 24..511 text
 */
static int log_valid(const uint8_t *sec, uint64_t *out_seq, uint32_t *out_len) {
    uint32_t len;

    if (get32(sec) != LOG_MAGIC) {
        return 0;
    }
    len = get32(sec + 12);
    if (len > VIBEOS_LOGSINK_PAYLOAD) {
        return 0;
    }
    if (get32(sec + 20) != log_sum(sec)) {
        return 0;
    }
    if (out_seq) {
        *out_seq = get64(sec + 4);
    }
    if (out_len) {
        *out_len = len;
    }
    return 1;
}

/* How many sectors the scan asks for at once when the medium offers it.
 *
 * Not a tuning knob: it is the difference between a bring-up that reads a 4 MiB
 * medium in a few dozen transfers and one that issues eight thousand. The
 * first version did the latter and the boot wedged - a slow thing during
 * bring-up does not look slow, it looks stopped. */
#define LOG_SCAN_BATCH 32u

/* What looking at a run of slots found. */
typedef struct {
    uint64_t highest;
    uint64_t at;       /* the slot it is in */
    int any;
    int misplaced;     /* a record whose slot is not its sequence's */
} log_seen_t;

/* Look at `n` slots from `i`, at most a batch, and keep the highest record. */
static void log_look(uint64_t i, uint32_t n, log_seen_t *seen) {
    static uint8_t batch[LOG_SCAN_BATCH][VIBEOS_LOGSINK_SECTOR];
    uint8_t sec[VIBEOS_LOGSINK_SECTOR];
    uint32_t k;
    int got_batch = g_dev.read_many && g_dev.read_many(g_dev.ctx, i + 1ull, batch, n) == 0;

    for (k = 0; k < n; k++) {
        const uint8_t *p = got_batch ? batch[k] : sec;
        uint64_t seq = 0;

        if (!got_batch && g_dev.read(g_dev.ctx, i + 1ull + k, sec) != 0) {
            continue;   /* an unreadable slot is not a reason to have no log */
        }
        __atomic_add_fetch(&g_stats.scanned, 1u, __ATOMIC_RELAXED);
        if (!log_valid(p, &seq, 0)) {
            if (get32(p) == LOG_MAGIC) {
                __atomic_add_fetch(&g_stats.bad_records, 1u, __ATOMIC_RELAXED);
                vibeos_mbz_hit(VIBEOS_MBZ_LOGSINK_BAD_RECORD, i + 1ull + k);   /* the sector */
            }
            continue;
        }
        if (seq % g_capacity != i + k) {
            seen->misplaced = 1;
        }
        /* `any` rather than `highest != 0`: a medium holding exactly one
         * record, whose sequence is 0, is indistinguishable from an empty one
         * otherwise - so an empty medium started at 1 and burned sequence 0
         * for the life of the disk. Harmless, and found on the first run of
         * the torture, which is what an independent model is for. */
        if (!seen->any || seq > seen->highest) {
            seen->highest = seq;
            seen->at = i + k;
        }
        seen->any = 1;
    }
}

/* The head of a large medium, without reading it whole (#104): 0, or -1 when
 * what is there does not say where it is.
 *
 * Records fill the slots in order, round and round, so the highest is the last
 * of a run that starts at any record of the newest lap. A batch is looked at
 * in each of LOG_SAMPLES places; the head is at or after the highest seen and
 * before the next place, and halving finds it there. A record missing in the
 * middle - its write failed, or was torn - hides nothing: a place is judged by
 * its whole batch, and a run of them longer than that is a disk failing.
 *
 * Refused, for the pass over everything, when nothing is found - a medium
 * never written - and when a record is not in its sequence's slot, which is
 * one written when the medium had another size. */
#define LOG_SAMPLES 64u

static int log_find_head(log_seen_t *seen) {
    const uint64_t stride = g_capacity / LOG_SAMPLES;
    uint64_t lo, hi, from, j;

    for (j = 0; j < LOG_SAMPLES; j++) {
        log_look(j * stride, LOG_SCAN_BATCH, seen);
    }
    if (!seen->any || seen->misplaced) {
        return -1;
    }
    /* Slots after `from`; a batch is kept inside the medium by the clamp. */
    from = seen->at;
    lo = 0;
    hi = g_capacity - from < 2u * stride ? g_capacity - from : 2u * stride;
    while (hi - lo > LOG_SCAN_BATCH) {
        uint64_t mid = lo + (hi - lo) / 2u, was = seen->highest;
        uint64_t left = g_capacity - (from + mid);

        log_look(from + mid, left < LOG_SCAN_BATCH ? (uint32_t)left : LOG_SCAN_BATCH, seen);
        if (seen->highest > was) {
            lo = seen->at - from;
        } else {
            hi = mid;
        }
    }
    if (from + lo < g_capacity) {
        uint64_t left = g_capacity - (from + lo);

        log_look(from + lo, left < LOG_SCAN_BATCH ? (uint32_t)left : LOG_SCAN_BATCH, seen);
    }
    return seen->misplaced ? -1 : 0;
}

int vibeos_logsink_attach(const vibeos_logsink_dev_t *dev) {
    log_seen_t seen = { 0, 0, 0, 0 };
    uint64_t i;

    g_ready = 0;
    g_next_seq = 0;
    g_capacity = 0;
    if (!dev || !dev->read || !dev->write || dev->sectors < 2ull) {
        return -1;
    }
    g_dev = *dev;
    /* Sector 0 is left alone. There is no header to keep, and a medium whose
     * first sector this module owns is a medium somebody will one day put a
     * partition table on by accident. Records start at 1. */
    g_capacity = dev->sectors - 1ull;

    /* Recover the head by looking. A boot pays some reads; the alternative pays
     * a second write per record and loses everything when that write is the one
     * that does not land. */
    if (g_capacity < 2ull * LOG_SAMPLES * LOG_SCAN_BATCH || log_find_head(&seen) != 0) {
        for (i = 0; i < g_capacity; i += LOG_SCAN_BATCH) {
            log_look(i, g_capacity - i < LOG_SCAN_BATCH ? (uint32_t)(g_capacity - i) : LOG_SCAN_BATCH, &seen);
        }
    }
    g_stats.highest_seq_seen = seen.highest;
    /* Sequence numbers are never reused, across reboots included. That is what
     * lets a reader order records over a wrap and over a reset, and tell "the
     * machine stopped" from "the log wrapped". */
    g_next_seq = seen.any ? seen.highest + 1ull : 0ull;
    g_ready = 1;
    return 0;
}

int vibeos_logsink_write(const char *text, uint32_t len) {
    uint8_t *sec;
    uint64_t seq;
    uint32_t i;

    if (!g_ready || !text) {
        return -1;
    }
    if (len > VIBEOS_LOGSINK_PAYLOAD) {
        /* Truncated rather than refused: half a line is evidence and no line
         * is not. Counted, so a medium that is losing the ends of its records
         * says so instead of quietly shortening them. */
        len = VIBEOS_LOGSINK_PAYLOAD;
        __atomic_add_fetch(&g_stats.truncated, 1u, __ATOMIC_RELAXED);
    }

    seq = (uint64_t)__atomic_fetch_add(&g_next_seq, 1ull, __ATOMIC_SEQ_CST);
    sec = g_stage[log_cpu()];

    for (i = 0; i < VIBEOS_LOGSINK_SECTOR; i++) {
        sec[i] = 0;
    }
    put32(sec, LOG_MAGIC);
    put64(sec + 4, seq);
    put32(sec + 12, len);
    for (i = 0; i < len; i++) {
        sec[VIBEOS_LOGSINK_HEADER + i] = (uint8_t)text[i];
    }
    put32(sec + 20, log_sum(sec));

    if (g_dev.write(g_dev.ctx, (seq % g_capacity) + 1ull, sec) != 0) {
        __atomic_add_fetch(&g_stats.write_failed, 1u, __ATOMIC_RELAXED);
        return -1;
    }
    __atomic_add_fetch(&g_stats.records_written, 1u, __ATOMIC_RELAXED);
    return 0;
}

/* ---- lines from an interrupt (M-300) ---------------------------------------
 *
 * The disks' drivers leave interrupts on while they hold a queue, because
 * nothing in an interrupt used them. A log line did: raised by the timer over a
 * core inside the driver, it spun for a lock that core itself held. Such a line
 * waits here, a few at most, for whoever writes next with nothing under it. */
#define LOG_LATER 32u
#define LOG_LATER_TEXT 256u

/* quota: none - the kernel's own lines, gone at the next drain. */
static struct {
    volatile uint32_t ready;
    uint32_t len;
    char text[LOG_LATER_TEXT];
} g_later[LOG_LATER];
static uint32_t g_later_head;    /* the next ticket to hand out */
static uint32_t g_later_tail;    /* the oldest not written, the drainer's alone */
static volatile uint32_t g_draining;

int vibeos_logsink_defer(const char *text, uint32_t len) {
    uint32_t h = __atomic_load_n(&g_later_head, __ATOMIC_ACQUIRE), i;

    if (!g_ready || !text) {
        return -1;
    }
    do {
        if (h - __atomic_load_n(&g_later_tail, __ATOMIC_ACQUIRE) >= LOG_LATER) {
            __atomic_add_fetch(&g_stats.write_failed, 1u, __ATOMIC_RELAXED);
            return -1;
        }
    } while (!__atomic_compare_exchange_n(&g_later_head, &h, h + 1u, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    len = len < LOG_LATER_TEXT ? len : LOG_LATER_TEXT;
    for (i = 0; i < len; i++) {
        g_later[h % LOG_LATER].text[i] = text[i];
    }
    g_later[h % LOG_LATER].len = len;
    __atomic_store_n(&g_later[h % LOG_LATER].ready, 1u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_stats.deferred, 1u, __ATOMIC_RELAXED);
    return 0;
}

void vibeos_logsink_drain(void) {
    uint32_t t;

    if (__atomic_load_n(&g_later_head, __ATOMIC_ACQUIRE) == __atomic_load_n(&g_later_tail, __ATOMIC_ACQUIRE) ||
        __atomic_exchange_n(&g_draining, 1u, __ATOMIC_ACQUIRE) != 0u) {
        return;
    }
    for (t = g_later_tail; __atomic_load_n(&g_later[t % LOG_LATER].ready, __ATOMIC_ACQUIRE) != 0u; t++) {
        (void)vibeos_logsink_write(g_later[t % LOG_LATER].text, g_later[t % LOG_LATER].len);
        __atomic_store_n(&g_later[t % LOG_LATER].ready, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_later_tail, t + 1u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_draining, 0u, __ATOMIC_RELEASE);
}

int vibeos_logsink_read(uint32_t back, vibeos_logsink_record_t *out) {
    uint8_t sec[VIBEOS_LOGSINK_SECTOR];
    uint64_t seq;
    uint64_t want;
    uint64_t got = 0;
    uint32_t len = 0;
    uint32_t i;

    if (!g_ready || !out) {
        return -1;
    }
    seq = __atomic_load_n(&g_next_seq, __ATOMIC_ACQUIRE);
    if (seq == 0ull || (uint64_t)back + 1ull > seq) {
        return -1;
    }
    want = seq - 1ull - (uint64_t)back;
    if (g_dev.read(g_dev.ctx, (want % g_capacity) + 1ull, sec) != 0) {
        return -1;
    }
    if (!log_valid(sec, &got, &len) || got != want) {
        /* The slot has been overwritten by a later wrap, or never held what
         * was asked for. Reported as a miss rather than as whatever is in the
         * sector - a reader that returns the wrong record is worse than one
         * that returns none. */
        return -1;
    }
    out->seq = got;
    out->len = len;
    for (i = 0; i < VIBEOS_LOGSINK_PAYLOAD; i++) {
        out->text[i] = (i < len) ? sec[VIBEOS_LOGSINK_HEADER + i] : 0u;
    }
    return 0;
}

uint64_t vibeos_logsink_capacity(void) {
    return g_capacity;
}

const vibeos_logsink_stats_t *vibeos_logsink_stats(void) {
    return &g_stats;
}

void vibeos_logsink_set_cpu_id(uint32_t (*fn)(void)) {
    g_cpu_id = fn;
}

void vibeos_logsink_reset(void) {
    uint32_t i;
    g_ready = 0;
    g_next_seq = 0;
    g_capacity = 0;
    g_cpu_id = 0;
    g_later_head = g_later_tail = 0;
    g_draining = 0;
    for (i = 0; i < LOG_LATER; i++) {
        g_later[i].ready = 0;
    }
    for (i = 0; i < sizeof(g_stats) / sizeof(uint64_t); i++) {
        ((uint64_t *)&g_stats)[i] = 0ull;
    }
}
