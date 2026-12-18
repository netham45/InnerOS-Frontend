/* Exercise the guest follower command on a host-only synthetic user tree. */
#define _GNU_SOURCE
#include "../src/guest_file_logs.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <time.h>

static void directories(const char *path)
{
    char *copy = strdup(path);
    assert(copy);
    for (char *p = copy + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        assert(mkdir(copy, 0700) == 0 || errno == EEXIST);
        *p = '/';
    }
    assert(mkdir(copy, 0700) == 0 || errno == EEXIST);
    free(copy);
}

static void append(const char *path, const char *text)
{
    FILE *out = fopen(path, "a");
    assert(out);
    assert(fputs(text, out) >= 0);
    assert(fclose(out) == 0);
}

static void path_join(char *dst, size_t size, const char *base, const char *suffix)
{
    int n = snprintf(dst, size, "%s%s", base, suffix);
    assert(n >= 0 && (size_t)n < size);
}

static int collect(int fd, char *buffer, size_t capacity, int seconds)
{
    size_t used = strlen(buffer);
    for (int i = 0; i < seconds * 10; i++) {
        struct pollfd p = { .fd = fd, .events = POLLIN };
        int rc = poll(&p, 1, 100);
        assert(rc >= 0);
        if (rc > 0 && (p.revents & POLLIN)) {
            ssize_t n = read(fd, buffer + used, capacity - used - 1);
            assert(n > 0);
            used += (size_t)n;
            buffer[used] = 0;
        }
    }
    return (int)used;
}

int main(void)
{
    char root[] = "/tmp/ps5wl-guest-files-XXXXXX";
    assert(mkdtemp(root));
    char home[512], runtime[512], bin[512], getent[512];
    char steam[1024], logs[1024], ue[1024], crash[1024], proton[1024];
    path_join(home, sizeof(home), root, "/home/player");
    path_join(runtime, sizeof(runtime), root, "/run/user/1000");
    path_join(bin, sizeof(bin), root, "/bin");
    directories(runtime);
    directories(bin);
    path_join(getent, sizeof(getent), bin, "/getent");
    FILE *stub = fopen(getent, "w");
    assert(stub);
    fprintf(stub, "#!/bin/sh\nprintf 'player:x:1000:1000::%s:/bin/sh\\n'\n", home);
    assert(fclose(stub) == 0 && chmod(getent, 0700) == 0);
    path_join(steam, sizeof(steam), home, "/.local/share/Steam");
    path_join(logs, sizeof(logs), steam, "/logs");
    directories(logs);
    path_join(ue, sizeof(ue), steam, "/steamapps/compatdata/1285190/pfx/drive_c/users/steamuser/AppData/Local/Oak/Saved/Logs");
    directories(ue);
    path_join(crash, sizeof(crash), steam, "/steamapps/compatdata/1285190/pfx/drive_c/users/steamuser/AppData/Local/Oak/Saved/Crashes/Dump/nested");
    directories(crash);
    path_join(proton, sizeof(proton), home, "/steam-1285190.log");
    append(proton, "fatal proton-start\n");
    char old[1200];
    struct timespec stale[2];
    assert(clock_gettime(CLOCK_REALTIME, stale) == 0);
    stale[0].tv_sec -= 3600;
    stale[1] = stale[0];
    for (int i = 0; i < 30; i++) {
        snprintf(old, sizeof(old), "%s/old-%02d.log", ue, i);
        append(old, "fatal stale log\n");
        assert(utimensat(AT_FDCWD, old, stale, 0) == 0);
    }
    path_join(old, sizeof(old), crash, "/minidump.dmp");
    append(old, "binary crash placeholder\n");
    for (int i = 0; i < 50; i++) {
        snprintf(old, sizeof(old), "%s/crash-%02d.dmp", crash, i);
        append(old, "binary crash placeholder\n");
    }
    char *script = strdup(guest_file_logs_argv + sizeof("/bin/sh\0-c"));
    assert(script);
    char *marker = strstr(script, "/run/user/[0-9]*");
    assert(marker);
    char rewritten[8192];
    size_t prefix = (size_t)(marker - script);
    int len = snprintf(rewritten, sizeof(rewritten), "%.*s%s/run/user/[0-9]*%s",
                       (int)prefix, script, root, marker + strlen("/run/user/[0-9]*"));
    assert(len > 0 && (size_t)len < sizeof(rewritten));
    free(script);
    int pipefd[2];
    assert(pipe(pipefd) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        close(pipefd[0]);
        assert(dup2(pipefd[1], STDOUT_FILENO) >= 0);
        assert(dup2(STDOUT_FILENO, STDERR_FILENO) >= 0);
        close(pipefd[1]);
        assert(setpgid(0, 0) == 0);
        char path[1024];
        snprintf(path, sizeof(path), "%s:/usr/bin:/bin", bin);
        assert(setenv("PATH", path, 1) == 0);
        execl("/bin/sh", "sh", "-c", rewritten, (char *)NULL);
        _exit(127);
    }
    close(pipefd[1]);
    char output[32768] = {0};
    collect(pipefd[0], output, sizeof(output), 6);
    if (!strstr(output, "guest-file ") || !strstr(output, "fatal proton-start")) {
        fprintf(stderr, "initial follower output: %s\n", output);
        kill(-child, SIGTERM);
        waitpid(child, NULL, 0);
        abort();
    }
    if (!strstr(output, "guest-file crash artifact:") || !strstr(output, ".dmp")) {
        fprintf(stderr, "missing crash artifact path: %s\n", output);
        kill(-child, SIGTERM);
        waitpid(child, NULL, 0);
        abort();
    }
    assert(!strstr(output, "fatal stale log") && !strstr(output, "binary crash placeholder"));
    char file[1200];
    snprintf(file, sizeof(file), "%s/Launch.log", ue);
    append(file, "Fatal error: device initialization failed\n");
    snprintf(file, sizeof(file), "%s/dump.txt", crash);
    append(file, "unhandled exception in renderer\n");
    snprintf(file, sizeof(file), "%s/console_log.txt", logs);
    append(file, "steam-error-late\n");
    collect(pipefd[0], output, sizeof(output), 7);
    assert(strstr(output, "Fatal error: device initialization failed"));
    assert(strstr(output, "unhandled exception in renderer"));
    assert(strstr(output, "steam-error-late"));
    /* Steam's bootstrap log: the startup/verify lines of one second all come through (the full-checksum verify is the one that costs seconds of reads) */
    snprintf(file, sizeof(file), "%s/bootstrap_log.txt", logs);
    append(file, "[2026-12-18 13:36:17] Startup - Steam Client launched with: 'steam'\n"
                 "[2026-12-18 13:36:17] Checking for update on startup\n"
                 "[2026-12-18 13:36:18] Verifying installation...\n"
                 "[2026-12-18 13:36:18] Verifying all executable checksums\n"
                 "[2026-12-18 13:36:27] Verification complete\n");
    collect(pipefd[0], output, sizeof(output), 7);
    assert(strstr(output, "Checking for update on startup"));
    assert(strstr(output, "Verifying all executable checksums"));
    assert(strstr(output, "Verification complete"));
    assert(strstr(output, "bootstrap_log.txt"));
    int artifact_lines = 0;
    for (const char *p = output; (p = strstr(p, "guest-file crash artifact:")) != NULL; p++)
        artifact_lines++;
    assert(artifact_lines == 8);
    size_t before = strlen(output);
    for (int i = 0; i < 100; i++) append(proton, "line too chatty\n");
    collect(pipefd[0], output, sizeof(output), 1);
    assert(strlen(output) - before < 500); /* one normal line/s, not 100 */
    assert(kill(-child, SIGTERM) == 0);
    assert(waitpid(child, NULL, 0) == child);
    close(pipefd[0]);
    char cleanup[1024];
    snprintf(cleanup, sizeof(cleanup), "rm -rf -- '%s'", root);
    assert(system(cleanup) == 0);
    puts("guest-file-logs: PASS");
}
