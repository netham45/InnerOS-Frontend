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
    snprintf(home, sizeof(home), "%s/home/player", root);
    snprintf(runtime, sizeof(runtime), "%s/run/user/1000", root);
    snprintf(bin, sizeof(bin), "%s/bin", root);
    directories(runtime);
    directories(bin);
    snprintf(getent, sizeof(getent), "%s/getent", bin);
    FILE *stub = fopen(getent, "w");
    assert(stub);
    fprintf(stub, "#!/bin/sh\nprintf 'player:x:1000:1000::%s:/bin/sh\\n'\n", home);
    assert(fclose(stub) == 0 && chmod(getent, 0700) == 0);
    snprintf(steam, sizeof(steam), "%s/.local/share/Steam", home);
    snprintf(logs, sizeof(logs), "%s/logs", steam);
    directories(logs);
    snprintf(ue, sizeof(ue), "%s/steamapps/compatdata/1285190/pfx/drive_c/users/steamuser/AppData/Local/Oak/Saved/Logs", steam);
    directories(ue);
    snprintf(crash, sizeof(crash), "%s/steamapps/compatdata/1285190/pfx/drive_c/users/steamuser/AppData/Local/Oak/Saved/Crashes/Dump/nested", steam);
    directories(crash);
    snprintf(proton, sizeof(proton), "%s/steam-1285190.log", home);
    append(proton, "fatal proton-start\n");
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
    collect(pipefd[0], output, sizeof(output), 2);
    assert(strstr(output, "guest-file ") && strstr(output, "fatal proton-start"));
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
