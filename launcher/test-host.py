#!/usr/bin/env python3
"""Offline loader regressions: real Linux ptrace plus PS5 kinfo byte fixtures.

The Linux adapter translates wait/continue/exec events only; it does not model
PS5 firmware, service launch, credentials, or prove console crash recovery.
"""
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
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define PL_FLAG_EXEC 0x10
#define PT_LWPINFO 13
struct ptrace_lwpinfo { int pl_flags; };
static int last_status;
static pid_t native_waitpid(pid_t pid, int *status, int options) {
    pid_t result = waitpid(pid, &last_status, options);
    if (status) *status = last_status;
    return result;
}
static int sys_ptrace(int request, pid_t pid, caddr_t address, int size) {
    assert(request == PT_LWPINFO);
    assert(size == sizeof(struct ptrace_lwpinfo));
    ((struct ptrace_lwpinfo *)address)->pl_flags =
        (unsigned)last_status >> 16 == PTRACE_EVENT_EXEC ? PL_FLAG_EXEC : 0;
    (void)pid;
    return 0;
}
static int pt_continue(pid_t pid, int sig) {
    return ptrace(PTRACE_CONT, pid, NULL, (void *)(intptr_t)sig);
}
#define waitpid native_waitpid
'''
source += function(ROOT / 'vendor/pt.c', 'int\npt_await_exec(pid_t pid)')
source += r'''
#undef waitpid
static unsigned char snapshot[960];
static size_t snapshot_size;
static int sysctl(const int *mib, unsigned count, void *output, size_t *size,
                  const void *input, size_t input_size) {
    (void)mib; (void)count; (void)input; (void)input_size;
    if (output) memcpy(output, snapshot, snapshot_size);
    *size = snapshot_size;
    return 0;
}
#define ps5log(...) ((void)0)
'''
source += function(ROOT / 'hbldr.c', 'static pid_t\nfind_pid(const char* name)')
source += r'''
static void record(size_t index, pid_t pid, const char *name) {
    unsigned char *p = snapshot + index * 480;
    int size = 480;
    memset(p, 0, 480);
    memcpy(p, &size, sizeof(size));
    memcpy(p + 72, &pid, sizeof(pid));
    strcpy((char *)p + 447, name);
}
static void selection_tests(void) {
    snapshot_size = 480;
    record(0, 54, "SceSysCore.elf");
    assert(find_pid("SceSysCore.elf") == 54);
    record(1, 99, "SceSysCore.elf");
    snapshot_size = 960;
    errno = 0;
    assert(find_pid("SceSysCore.elf") == -1 && errno == EBUSY);
    record(0, 99, "SceSysCore.elf");
    record(1, 54, "SceSysCore.elf");
    assert(find_pid("SceSysCore.elf") == -1 && errno == EBUSY);
    record(0, getpid(), "SceSysCore.elf");
    assert(find_pid("SceSysCore.elf") == 54);
    snapshot_size = 480;
    errno = 0;
    assert(find_pid("SceSysCore.elf") == -1 && errno == ESRCH);
    snapshot_size = 1;
    errno = 0;
    assert(find_pid("SceSysCore.elf") == -1 && errno == EINVAL);
    puts("PASS unique parent, both ambiguous orders, self exclusion, missing/truncated records");
}
static int signal_fd;
static void signal_handler(int sig) {
    char c = 's';
    (void)sig;
    if (write(signal_fd, &c, 1) != 1) _exit(2);
}
static void exec_test(int sig, int exits) {
    int pipefd[2], status;
    assert(pipe(pipefd) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(pipefd[0]);
        signal_fd = pipefd[1];
        signal(SIGUSR1, signal_handler);
        if (ptrace(PTRACE_TRACEME, 0, NULL, NULL)) _exit(3);
        raise(SIGSTOP);
        if (exits) _exit(0);
        if (sig) raise(sig);
        execl("/bin/true", "true", NULL);
        _exit(4);
    }
    close(pipefd[1]);
    assert(waitpid(pid, &status, 0) == pid && WIFSTOPPED(status));
    assert(ptrace(PTRACE_SETOPTIONS, pid, NULL, (void *)PTRACE_O_TRACEEXEC) == 0);
    assert(pt_continue(pid, 0) == 0);
    alarm(2); /* The old non-EXEC loop blocks forever on the stopped tracee. */
    int rc = pt_await_exec(pid);
    alarm(0);
    if (exits) {
        assert(rc == -1 && errno == ECHILD);
    } else {
        assert(rc == 0);
        assert(ptrace(PTRACE_DETACH, pid, NULL, NULL) == 0);
        assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    char c;
    assert(read(pipefd[0], &c, 1) == (sig == SIGUSR1 ? 1 : 0));
    close(pipefd[0]);
    printf("PASS real ptrace sig=%d exit-before-exec=%d\n", sig, exits);
}
int main(int argc, char **argv) {
    (void)argv;
    if (argc > 1) selection_tests();
    else {
        exec_test(0, 0);
        exec_test(SIGTRAP, 0);
        exec_test(SIGUSR1, 0);
        exec_test(0, 1);
    }
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='ps5wl-launch-host-') as directory:
    path = Path(directory)
    (path / 'test.c').write_text(source)
    subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', '-Wall',
                    '-Wextra', '-Werror', '-O2', str(path / 'test.c'),
                    '-o', str(path / 'test')], check=True)
    subprocess.run([str(path / 'test')], check=True, timeout=10)
    subprocess.run([str(path / 'test'), 'selection'], check=True, timeout=10)
