/* Native trace-format fixture; memfd keeps captures off host /tmp and disk. */
#define _GNU_SOURCE
#include "ps5wl_gpu_trace_writer.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#define FIRST_HASH "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
#define SECOND_HASH "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210"
#define MESSAGE_BYTES (2u * PS5WL_GPU_TRACE_MAX_CHUNK + 120u)

static void trace_notice(void *opaque, const char *message)
{
    (void)opaque;
    fprintf(stderr, "trace: %s\n", message);
}

static int read_exact(int fd, void *buffer, size_t size)
{
    unsigned char *p = buffer;
    while (size) {
        ssize_t n = read(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

static int chunked_message(void)
{
    int fd = memfd_create("ps5wl-trace-chunk-test", MFD_CLOEXEC);
    if (fd < 0) return -1;
    unsigned char *original = malloc(MESSAGE_BYTES);
    unsigned char *found = malloc(MESSAGE_BYTES);
    if (!original || !found) goto fail;
    for (size_t i = 0; i < MESSAGE_BYTES; ++i) original[i] = (unsigned char)i;
    int writer_fd = dup(fd);
    if (writer_fd < 0) goto fail;
    struct ps5wl_gpu_trace_writer *writer = ps5wl_gpu_trace_start_fd(writer_fd,
        3u * MESSAGE_BYTES, FIRST_HASH, SECOND_HASH, trace_notice, NULL);
    if (!writer) { close(writer_fd); goto fail; }
    ps5wl_gpu_trace_emit(writer, 3, PS5WL_GPU_TRACE_OPEN, 0, 0,
                         0, 0, NULL, 0, NULL, 0);
    ps5wl_gpu_trace_emit(writer, 3, PS5WL_GPU_TRACE_REQUEST, 0x207,
                         PS5WL_GPU_TRACE_TO_GPUD, 0, 0,
                         original, 8, original + 8, MESSAGE_BYTES - 8);
    ps5wl_gpu_trace_emit(writer, 3, PS5WL_GPU_TRACE_CLOSE, 0, 0,
                         0, 0, NULL, 0, NULL, 0);
    ps5wl_gpu_trace_finish(writer);
    if (lseek(fd, 0, SEEK_SET) != 0) goto fail;
    struct ps5wl_gpu_trace_file header;
    if (read_exact(fd, &header, sizeof(header)) ||
        memcmp(header.magic, PS5WL_GPU_TRACE_MAGIC, 8) ||
        header.version != PS5WL_GPU_TRACE_VERSION) goto fail;
    size_t seen = 0;
    for (unsigned row = 1; row <= 6; ++row) {
        struct ps5wl_gpu_trace_record record;
        if (read_exact(fd, &record, sizeof(record)) || record.sequence != row ||
            record.monotonic_ns < header.started_monotonic_ns ||
            record.payload_bytes > PS5WL_GPU_TRACE_MAX_CHUNK) goto fail;
        if (row == 1 || row == 5) {
            if (record.kind != (row == 1 ? PS5WL_GPU_TRACE_OPEN : PS5WL_GPU_TRACE_CLOSE) ||
                record.connection_id != 3 || record.payload_bytes) goto fail;
        } else if (row >= 2 && row <= 4) {
            if (record.kind != PS5WL_GPU_TRACE_REQUEST || record.command != 0x207 ||
                record.connection_id != 3 || record.object != MESSAGE_BYTES ||
                record.offset != seen || record.payload_bytes > MESSAGE_BYTES - seen ||
                !!(record.flags & PS5WL_GPU_TRACE_CHUNK_BEGIN) != (row == 2) ||
                !!(record.flags & PS5WL_GPU_TRACE_CHUNK_END) != (row == 4)) goto fail;
            if (read_exact(fd, found + seen, record.payload_bytes)) goto fail;
            seen += record.payload_bytes;
        } else if (record.kind != PS5WL_GPU_TRACE_END || record.connection_id ||
                   record.flags || record.payload_bytes) goto fail;
    }
    unsigned char extra;
    int ok = seen == MESSAGE_BYTES && !memcmp(original, found, seen) &&
             read(fd, &extra, 1) == 0;
    free(original);
    free(found);
    close(fd);
    return ok ? 0 : -1;
fail:
    free(original);
    free(found);
    close(fd);
    return -1;
}

static int capped_file(void)
{
    int fd = memfd_create("ps5wl-trace-cap-test", MFD_CLOEXEC);
    if (fd < 0) return -1;
    int writer_fd = dup(fd);
    if (writer_fd < 0) { close(fd); return -1; }
    struct ps5wl_gpu_trace_writer *writer = ps5wl_gpu_trace_start_fd(writer_fd,
        sizeof(struct ps5wl_gpu_trace_file) + 3 * sizeof(struct ps5wl_gpu_trace_record),
        FIRST_HASH, SECOND_HASH, trace_notice, NULL);
    if (!writer) { close(writer_fd); close(fd); return -1; }
    ps5wl_gpu_trace_emit(writer, 3, PS5WL_GPU_TRACE_OPEN, 0, 0,
                         0, 0, NULL, 0, NULL, 0);
    uint32_t request[2] = {0, 1};
    ps5wl_gpu_trace_emit(writer, 3, PS5WL_GPU_TRACE_REQUEST, 1,
                         PS5WL_GPU_TRACE_TO_GPUD, 0, 0,
                         request, sizeof(request), NULL, 0);
    ps5wl_gpu_trace_finish(writer);
    if (lseek(fd, sizeof(struct ps5wl_gpu_trace_file) +
                 sizeof(struct ps5wl_gpu_trace_record), SEEK_SET) < 0) {
        close(fd);
        return -1;
    }
    struct ps5wl_gpu_trace_record terminal;
    int ok = !read_exact(fd, &terminal, sizeof(terminal)) &&
             terminal.kind == PS5WL_GPU_TRACE_INCOMPLETE && terminal.sequence == 2;
    close(fd);
    return ok ? 0 : -1;
}

static int tcp_stream(void)
{
    uint16_t port = 37727;
    struct ps5wl_gpu_trace_writer *writer = NULL;
    for (; port < 37737 && !writer; ++port) {
        writer = ps5wl_gpu_trace_start_tcp(port, 4096, FIRST_HASH, SECOND_HASH,
                                           trace_notice, NULL);
        if (!writer && errno != EADDRINUSE) return -1;
    }
    if (!writer) return -1;
    struct sockaddr_in addr = {
        .sin_family = AF_INET, .sin_port = htons(port - 1),
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { ps5wl_gpu_trace_finish(writer); return -1; }
    int connected = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    ps5wl_gpu_trace_emit(writer, 1, PS5WL_GPU_TRACE_OPEN, 0, 0, 0, 0, NULL, 0, NULL, 0);
    ps5wl_gpu_trace_finish(writer);
    struct ps5wl_gpu_trace_file header;
    struct ps5wl_gpu_trace_record open_record, end_record;
    int ok = !connected && !read_exact(fd, &header, sizeof(header)) &&
             !memcmp(header.magic, PS5WL_GPU_TRACE_MAGIC, 8) &&
             !read_exact(fd, &open_record, sizeof(open_record)) &&
             open_record.kind == PS5WL_GPU_TRACE_OPEN &&
             !read_exact(fd, &end_record, sizeof(end_record)) &&
             end_record.kind == PS5WL_GPU_TRACE_END;
    close(fd);
    return ok ? 0 : -1;
}

static void trace_absent_notice(void *opaque, const char *message)
{
    int *incomplete = opaque;
    if (strstr(message, "PC not connected") &&
        strstr(message, "dropped_records=1") &&
        strstr(message, "dropped_bytes=64"))
        *incomplete = 1;
}

static int tcp_without_pc(void)
{
    uint16_t port = 37737;
    int incomplete = 0;
    struct ps5wl_gpu_trace_writer *writer = NULL;
    for (; port < 37747 && !writer; ++port) {
        writer = ps5wl_gpu_trace_start_tcp(port, 4096, FIRST_HASH, SECOND_HASH,
                                           trace_absent_notice, &incomplete);
        if (!writer && errno != EADDRINUSE) return -1;
    }
    if (!writer) return -1;
    uint64_t request = 7;
    ps5wl_gpu_trace_emit(writer, 1, PS5WL_GPU_TRACE_REQUEST, 3,
                         PS5WL_GPU_TRACE_TO_GPUD, 0, 0,
                         &request, sizeof(request), NULL, 0);
    ps5wl_gpu_trace_finish(writer);
    return incomplete ? 0 : -1;
}

int main(void)
{
    int fd = memfd_create("ps5wl-trace-hash-test", MFD_CLOEXEC);
    if (fd < 0) return 1;
    errno = 0;
    struct ps5wl_gpu_trace_writer *bad = ps5wl_gpu_trace_start_fd(fd,
        1024, "not-a-hash", SECOND_HASH, NULL, NULL);
    int invalid = !bad && errno == EINVAL;
    if (bad) ps5wl_gpu_trace_finish(bad);
    close(fd);
    int chunks = chunked_message();
    int capped = capped_file();
    int tcp = tcp_stream();
    int absent = tcp_without_pc();
    if (!invalid || chunks || capped || tcp || absent) {
        fprintf(stderr, "ps5 wire trace writer test FAILED invalid=%d chunks=%d capped=%d tcp=%d absent=%d\n",
                invalid, chunks, capped, tcp, absent);
        return 1;
    }
    puts("ps5 wire trace writer test PASS");
    return 0;
}
