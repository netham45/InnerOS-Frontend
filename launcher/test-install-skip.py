#!/usr/bin/env python3
"""Host check of the installer's skip path: the real save() from main.c and fs_file_matches() from fs.c run against a temp directory.

An unchanged file must keep its inode and mtime (no create/write/fsync/rename); a missing, differently sized or same-size-different
file must be rewritten with exactly the payload and leave no .new behind."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent


def function(path, signature):
    source = path.read_text()
    start = source.index(signature)
    end = source.index('\n}', start) + 2
    return source[start:end]


source = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "fs.h"
#define INSTALL_STEP(...) ((void)0)
'''
source += function(ROOT / 'main.c', 'static int save(const char *path, const void *data, size_t size)')
source += r'''
static unsigned char *payload;
static void fill(size_t size, unsigned char seed) {
    free(payload);
    payload = malloc(size);
    for (size_t i = 0; i < size; i++) payload[i] = (unsigned char)(seed + i * 131 + (i >> 8));
}
static void slurp(const char *path, unsigned char *out, size_t size) {
    int fd = open(path, O_RDONLY);
    assert(fd >= 0);
    assert((size_t)read(fd, out, size) == size);
    close(fd);
}
static void check_content(const char *path, size_t size) {
    struct stat st;
    assert(stat(path, &st) == 0 && (size_t)st.st_size == size);
    unsigned char *got = malloc(size);
    slurp(path, got, size);
    assert(!memcmp(got, payload, size));
    free(got);
    char tmp[600];
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    assert(access(tmp, F_OK) != 0);
}
int main(int argc, char **argv) {
    assert(argc == 2);
    char path[512];
    snprintf(path, sizeof(path), "%s/lib.so", argv[1]);
    const size_t size = 3 * 65536 + 123; /* several chunks and a partial one */

    fill(size, 1);                                  /* missing: written */
    assert(save(path, payload, size) == 0);
    check_content(path, size);

    struct stat before, after;
    assert(stat(path, &before) == 0);
    usleep(20000);
    assert(save(path, payload, size) == 0);         /* identical: untouched */
    assert(stat(path, &after) == 0);
    assert(before.st_ino == after.st_ino && before.st_mtim.tv_sec == after.st_mtim.tv_sec &&
           before.st_mtim.tv_nsec == after.st_mtim.tv_nsec);
    check_content(path, size);
    puts("PASS identical file is not rewritten (same inode, same mtime)");

    fill(size, 2);                                  /* same size, other bytes: rewritten */
    assert(save(path, payload, size) == 0);
    check_content(path, size);
    puts("PASS same-size different content is rewritten");

    unsigned char *flip = malloc(size);
    memcpy(flip, payload, size);
    flip[size - 1] ^= 0xff;
    free(payload);
    payload = flip;
    assert(save(path, payload, size) == 0);
    check_content(path, size);
    puts("PASS a last-byte difference is rewritten");

    fill(size - 5, 3);                              /* other size: rewritten */
    assert(save(path, payload, size - 5) == 0);
    check_content(path, size - 5);
    fill(size + 7, 4);
    assert(save(path, payload, size + 7) == 0);
    check_content(path, size + 7);
    puts("PASS different sizes are rewritten");
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='ps5wl-install-skip-') as directory:
    path = Path(directory)
    (path / 'test.c').write_text(source)
    subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O2',
                    f'-I{ROOT}', str(path / 'test.c'), str(ROOT / 'fs.c'), '-o', str(path / 'test')], check=True)
    (path / 'out').mkdir()
    subprocess.run([str(path / 'test'), str(path / 'out')], check=True, timeout=20)
