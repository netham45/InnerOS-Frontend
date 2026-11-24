#define _GNU_SOURCE
#include "flight.h"

#include "ps5log.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define HEADER_BYTES 4096u
#define FATAL_SLOTS 16u
#define FATAL_SLOT_BYTES 4096u
#define QUEUE_BYTES (4u * 1024u * 1024u)
#define STAGE_BYTES (1u * 1024u * 1024u)
#define MAX_PAYLOAD 4000u
#define REC_HDR 12u
#define MAGIC_REC 0xF17Eu
#define MAGIC_PAD 0xF17Fu
#define MAGIC_FATAL 0xF17Du
#define SYNC_INTERVAL_MS 2000

struct file_header {
    char magic[8];                 /* "PS5FLT01" */
    uint32_t header_bytes, ring_bytes;
    uint32_t fatal_slots, fatal_slot_bytes;
    uint32_t next_seq, pad0;
    uint64_t write_off;            /* bytes written to the ring since the file was created (ring position = write_off % ring_bytes) */
    uint64_t dropped;              /* lines dropped because the queue was full */
    uint64_t start_mono_ms;        /* monotonic ms of this run's start, and the wall clock (ms since the epoch) at that moment */
    uint64_t start_wall_ms;
    uint64_t runs;
    uint64_t last_sync_mono_ms;
};

static int fd = -1;
static uint32_t ring_bytes;
static uint64_t ring_laps;            /* recorder thread only */
static uint32_t ring_pos;             /* recorder thread only */
static uint32_t next_seq;             /* recorder thread only */
static uint64_t start_mono_ms, start_wall_ms, runs;
static void (*tick_fn)(void);
static atomic_ullong fatal_counter;

/* queue: [u16 len][bytes] entries in a byte ring */
static pthread_mutex_t qmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t qcv = PTHREAD_COND_INITIALIZER;
static unsigned char *queue;
static size_t qhead, qtail, qused;
static bool recorder_waiting, flush_requested;
static atomic_ullong dropped;
static unsigned char *stage;
static size_t stage_used;
static bool dirty;
static uint64_t last_sync_ms, last_tick_ms;
static uint64_t reported_dropped;

static uint64_t mono_ms(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return 0;
    return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
}

static uint32_t crc_table[256];
static void crc_init(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[i] = c;
    }
}
static uint32_t crc32_update(uint32_t crc, const void *data, size_t n)
{
    const unsigned char *p = data;
    crc = ~crc;
    while (n--)
        crc = crc_table[(crc ^ *p++) & 0xff] ^ (crc >> 8);
    return ~crc;
}

static void put_le16(unsigned char *p, uint32_t v) { p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); }
static void put_le32(unsigned char *p, uint32_t v) { put_le16(p, v & 0xffff); put_le16(p + 2, v >> 16); }
static uint32_t get_le16(const unsigned char *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t get_le32(const unsigned char *p) { return get_le16(p) | get_le16(p + 2) << 16; }

/* the record header covers seq, len and the payload */
static size_t encode(unsigned char *out, uint32_t magic, uint32_t seq, const void *payload, size_t len)
{
    put_le16(out, magic);
    put_le16(out + 2, (uint32_t)len);
    put_le32(out + 4, seq);
    uint32_t crc = crc32_update(0, out + 2, 6);
    crc = crc32_update(crc, payload, len);
    put_le32(out + 8, crc);
    if (len)
        memcpy(out + REC_HDR, payload, len);
    return REC_HDR + len;
}

static bool write_all(const void *buf, size_t n, off_t off)
{
    const unsigned char *p = buf;
    while (n) {
        ssize_t w = pwrite(fd, p, n, off);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        p += w;
        n -= (size_t)w;
        off += w;
    }
    return true;
}

static void sync_file(void)
{
#ifdef __FreeBSD__
    (void)fsync(fd);
#else
    (void)fdatasync(fd);
#endif
}

static void write_header(void)
{
    unsigned char block[HEADER_BYTES] = {0};
    struct file_header h;
    memset(&h, 0, sizeof(h));
    memcpy(h.magic, "PS5FLT01", 8);
    h.header_bytes = HEADER_BYTES;
    h.ring_bytes = ring_bytes;
    h.fatal_slots = FATAL_SLOTS;
    h.fatal_slot_bytes = FATAL_SLOT_BYTES;
    h.next_seq = next_seq;
    h.write_off = ring_laps * ring_bytes + ring_pos;
    h.dropped = atomic_load(&dropped);
    h.start_mono_ms = start_mono_ms;
    h.start_wall_ms = start_wall_ms;
    h.runs = runs;
    h.last_sync_mono_ms = mono_ms();
    memcpy(block, &h, sizeof(h));
    (void)write_all(block, sizeof(block), 0);
}

/* ---- the ring: records are contiguous, a record never spans the end (a pad record fills the rest) ---- */
static void stage_flush(void)
{
    if (!stage_used)
        return;
    /* the stage holds bytes for the ring starting at ring_pos - stage_used (never across the end) */
    (void)write_all(stage, stage_used, (off_t)(HEADER_BYTES + ring_pos - stage_used));
    stage_used = 0;
    dirty = true;
}

static void ring_put(uint32_t magic, const void *payload, size_t len)
{
    const size_t need = REC_HDR + len;
    if (ring_pos + need > ring_bytes) {
        const size_t rest = ring_bytes - ring_pos;
        if (stage_used + rest > STAGE_BYTES)
            stage_flush();
        if (rest >= REC_HDR) {
            static const unsigned char zeros[4096];
            encode(stage + stage_used, MAGIC_PAD, next_seq++, zeros, rest - REC_HDR);
        } else {
            memset(stage + stage_used, 0, rest);
        }
        stage_used += rest;
        ring_pos = ring_bytes;
        stage_flush();
        ring_pos = 0;
        ring_laps++;
    }
    if (stage_used + need > STAGE_BYTES)
        stage_flush();
    encode(stage + stage_used, magic, next_seq++, payload, len);
    stage_used += need;
    ring_pos += (uint32_t)need;
}

/* ---- finding the end of what an earlier run wrote ---- */
static void scan_existing(void)
{
    unsigned char *buf = malloc(ring_bytes);
    if (!buf)
        return;
    size_t got = 0;
    while (got < ring_bytes) {
        ssize_t r = pread(fd, buf + got, ring_bytes - got, (off_t)(HEADER_BYTES + got));
        if (r <= 0)
            break;
        got += (size_t)r;
    }
    bool have = false;
    uint32_t best_seq = 0, best_end = 0;
    for (size_t pos = 0; pos + REC_HDR <= got;) {
        unsigned char *q = memchr(buf + pos, 0x7E, got - pos - REC_HDR + 1);
        if (!q)
            break;
        pos = (size_t)(q - buf);
        const uint32_t magic = get_le16(buf + pos), len = get_le16(buf + pos + 2);
        if ((magic == MAGIC_REC || magic == MAGIC_PAD) && len <= (magic == MAGIC_PAD ? 4096u : MAX_PAYLOAD) && pos + REC_HDR + len <= got) {
            const uint32_t seq = get_le32(buf + pos + 4);
            uint32_t crc = crc32_update(0, buf + pos + 2, 6);
            crc = crc32_update(crc, buf + pos + REC_HDR, len);
            if (crc == get_le32(buf + pos + 8)) {
                /* the newest record has the highest sequence (serial-number arithmetic, so a wrap of the 32-bit counter is fine) */
                if (!have || (int32_t)(seq - best_seq) > 0) {
                    have = true;
                    best_seq = seq;
                    best_end = (uint32_t)(pos + REC_HDR + len);
                }
                pos += REC_HDR + len;
                continue;
            }
        }
        pos++;
    }
    free(buf);
    if (have) {
        next_seq = best_seq + 1;
        ring_pos = best_end >= ring_bytes ? 0 : best_end;
        if (best_end >= ring_bytes)
            ring_laps++;
    }
}

/* ---- the queue ---- */
static void q_put(const void *src, size_t n)
{
    const unsigned char *s = src;
    const size_t first = QUEUE_BYTES - qtail < n ? QUEUE_BYTES - qtail : n;
    memcpy(queue + qtail, s, first);
    memcpy(queue, s + first, n - first);
    qtail = (qtail + n) % QUEUE_BYTES;
}
static void q_get(void *dst, size_t n)
{
    unsigned char *d = dst;
    const size_t first = QUEUE_BYTES - qhead < n ? QUEUE_BYTES - qhead : n;
    memcpy(d, queue + qhead, first);
    memcpy(d + first, queue, n - first);
    qhead = (qhead + n) % QUEUE_BYTES;
}

static bool urgent_line(const char *line, size_t len)
{
    static const char *const keys[] = { "HALT", "FATAL", "WATCHDOG", "core: dead", "dead_reason", "event loop ended", "terminate call" };
    (void)len;
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
        if (strstr(line, keys[i]))
            return true;
    return false;
}

/* drains the queue into the ring; the caller holds no lock */
static void drain_to_ring(void)
{
    unsigned char line[MAX_PAYLOAD + 2];
    for (;;) {
        pthread_mutex_lock(&qmu);
        if (!qused) {
            pthread_mutex_unlock(&qmu);
            break;
        }
        unsigned char h[2];
        q_get(h, 2);
        const size_t n = get_le16(h);
        q_get(line, n);
        qused -= n + 2;
        pthread_mutex_unlock(&qmu);
        ring_put(MAGIC_REC, line, n);
    }
    const uint64_t d = atomic_load(&dropped);
    if (d != reported_dropped) {
        char note[96];
        const int n = snprintf(note, sizeof(note), "[%llu ms] flight: %llu line(s) dropped so far (recorder behind)\n", (unsigned long long)mono_ms(), (unsigned long long)d);
        reported_dropped = d;
        ring_put(MAGIC_REC, note, (size_t)n);
    }
    stage_flush();
}

static void do_sync(void)
{
    write_header();
    sync_file();
    dirty = false;
    last_sync_ms = mono_ms();
}

static void sink(const char *line, size_t len)
{
    if (!queue)
        return;
    if (len > MAX_PAYLOAD)
        len = MAX_PAYLOAD;
    const bool urgent = urgent_line(line, len);
    pthread_mutex_lock(&qmu);
    if (qused + len + 2 > QUEUE_BYTES) {
        atomic_fetch_add(&dropped, 1);
        if (urgent)
            flush_requested = true;
        if (recorder_waiting)
            pthread_cond_signal(&qcv);
        pthread_mutex_unlock(&qmu);
        return;
    }
    unsigned char h[2];
    put_le16(h, (uint32_t)len);
    q_put(h, 2);
    q_put(line, len);
    qused += len + 2;
    if (urgent)
        flush_requested = true;
    if (recorder_waiting)
        pthread_cond_signal(&qcv);
    pthread_mutex_unlock(&qmu);
#ifdef PS5WL_FLIGHT_MUTANT_SYNC
    /* mutant: the producer writes to the disk itself (a slow disk stalls every logger) */
    drain_to_ring();
    do_sync();
#endif
}

/* async-signal-safe: no locks, no allocation; the slot area is overwritten in place and synced at once */
static void fatal_sink(const char *message, size_t length)
{
    if (fd < 0)
        return;
    unsigned char rec[FATAL_SLOT_BYTES];
    unsigned char payload[FATAL_SLOT_BYTES - REC_HDR];
    if (length > sizeof(payload) - 16)
        length = sizeof(payload) - 16;
    const uint64_t ms = mono_ms();
    for (int i = 0; i < 8; i++) {
        payload[i] = (unsigned char)(ms >> (8 * i));
        payload[8 + i] = (unsigned char)(runs >> (8 * i));
    }
    memcpy(payload + 16, message, length);
    const unsigned long long n = atomic_fetch_add(&fatal_counter, 1);
    const size_t total = encode(rec, MAGIC_FATAL, (uint32_t)n, payload, 16 + length);
    (void)pwrite(fd, rec, total, (off_t)(HEADER_BYTES + ring_bytes + (n % FATAL_SLOTS) * FATAL_SLOT_BYTES));
#ifdef __FreeBSD__
    (void)fsync(fd);
#else
    (void)fdatasync(fd);
#endif
}

static void *recorder(void *unused)
{
    (void)unused;
    last_sync_ms = last_tick_ms = mono_ms();
    for (;;) {
        pthread_mutex_lock(&qmu);
        if (!qused && !flush_requested) {
            struct timespec deadline;
            clock_gettime(CLOCK_REALTIME, &deadline);
            deadline.tv_sec += SYNC_INTERVAL_MS / 1000;
            recorder_waiting = true;
            (void)pthread_cond_timedwait(&qcv, &qmu, &deadline);
            recorder_waiting = false;
        }
        const bool urgent = flush_requested;
        flush_requested = false;
        pthread_mutex_unlock(&qmu);
        drain_to_ring();
        const uint64_t now = mono_ms();
        if (tick_fn && now - last_tick_ms >= SYNC_INTERVAL_MS) {
            last_tick_ms = now;
            tick_fn();
        }
        if (dirty && (urgent || now - last_sync_ms >= SYNC_INTERVAL_MS))
            do_sync();
    }
    return NULL;
}

int ps5log_flight_start(const char *path, size_t bytes)
{
    if (fd >= 0) {
        errno = EALREADY;
        return -1;
    }
    if (!bytes)
        bytes = PS5WL_FLIGHT_DEFAULT_RING;
    if (bytes % 4096 || bytes < 65536 || bytes > (1u << 30)) {
        errno = EINVAL;
        return -1;
    }
    crc_init();
    const off_t total = (off_t)(HEADER_BYTES + bytes + FATAL_SLOTS * FATAL_SLOT_BYTES);
    int f = open(path, O_RDWR | O_CREAT, 0644);
    if (f < 0)
        return -1;
    struct stat st;
    if (fstat(f, &st) != 0) {
        int e = errno;
        close(f);
        errno = e;
        return -1;
    }
    fd = f;
    ring_bytes = (uint32_t)bytes;
    bool reuse = false;
    if (st.st_size == total) {
        unsigned char block[HEADER_BYTES];
        struct file_header h;
        if (pread(fd, block, sizeof(block), 0) == (ssize_t)sizeof(block)) {
            memcpy(&h, block, sizeof(h));
            reuse = !memcmp(h.magic, "PS5FLT01", 8) && h.ring_bytes == ring_bytes && h.header_bytes == HEADER_BYTES;
            if (reuse)
                runs = h.runs;
        }
    }
    if (!reuse) {
        /* created once: written out in full, so the blocks exist and nothing is allocated or renamed afterwards */
        unsigned char *zeros = calloc(1, 1u << 20);
        if (!zeros || ftruncate(fd, 0) != 0) {
            int e = errno ? errno : ENOMEM;
            free(zeros);
            close(fd);
            fd = -1;
            errno = e;
            return -1;
        }
        for (off_t off = 0; off < total;) {
            size_t n = (size_t)(total - off) < (1u << 20) ? (size_t)(total - off) : (1u << 20);
            if (!write_all(zeros, n, off)) {
                int e = errno;
                free(zeros);
                close(fd);
                fd = -1;
                errno = e;
                return -1;
            }
            off += (off_t)n;
        }
        free(zeros);
        sync_file();
        runs = 0;
    } else {
        scan_existing();
    }
    runs++;
    queue = malloc(QUEUE_BYTES);
    stage = malloc(STAGE_BYTES + 2 * 4096);
    if (!queue || !stage) {
        close(fd);
        fd = -1;
        free(queue);
        free(stage);
        queue = NULL;
        errno = ENOMEM;
        return -1;
    }
    struct timespec wall;
    clock_gettime(CLOCK_REALTIME, &wall);
    start_mono_ms = mono_ms();
    start_wall_ms = (uint64_t)wall.tv_sec * 1000 + (uint64_t)wall.tv_nsec / 1000000;
    char marker[160];
    const int n = snprintf(marker, sizeof(marker), "[%llu ms] flight: run %llu starts, ring %u bytes, continuing at seq %u offset %u\n",
                           (unsigned long long)start_mono_ms, (unsigned long long)runs, ring_bytes, next_seq, ring_pos);
    ring_put(MAGIC_REC, marker, (size_t)n);
    stage_flush();
    do_sync();
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    pthread_t th;
    const int rc = pthread_create(&th, &attr, recorder, NULL);
    pthread_attr_destroy(&attr);
    if (rc) {
        errno = rc;
        return -1;
    }
    ps5log_set_sinks(sink, fatal_sink);
    return 0;
}

void ps5log_flight_set_tick(void (*tick)(void)) { tick_fn = tick; }

void ps5log_flight_flush_async(void)
{
    if (!queue)
        return;
    pthread_mutex_lock(&qmu);
    flush_requested = true;
    if (recorder_waiting)
        pthread_cond_signal(&qcv);
    pthread_mutex_unlock(&qmu);
}

uint64_t ps5log_flight_dropped(void) { return atomic_load(&dropped); }
