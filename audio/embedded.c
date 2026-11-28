/* SPDX-License-Identifier: LGPL-2.1-or-later
 * A PA core, not the daemon entry point: no process-global signal handlers,
 * fork, exec, privilege changes, pid files, autospawn or daemon configuration. */
#include <config.h>
#include <errno.h>
#include <fcntl.h>
#include <ltdl.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <pulse/mainloop.h>
#include <pulse/timeval.h>
#include <pulse/xmalloc.h>
#include <pulsecore/core.h>
#include <pulsecore/core-util.h>
#include <pulsecore/cpu.h>
#include <pulsecore/log.h>
#include <pulsecore/module.h>
#include <pulsecore/random.h>

#ifdef __PS5__
#define AUTH_COOKIE " auth-cookie=" PS5WL_DATA_ROOT "/pulse/cookie"
#else
#define AUTH_COOKIE ""
#endif

int ps5_register_modules(void);

static void check_stop(pa_mainloop_api *api, pa_time_event *event,
                       const struct timeval *now, void *userdata) {
    const atomic_bool *stop = userdata;
    if (atomic_load_explicit(stop, memory_order_acquire)) {
        api->quit(api, 0);
        return;
    }
    struct timeval next = *now;
    pa_timeval_add(&next, 20000);
    api->time_restart(event, &next);
}

#ifdef __PS5__
static int prepare_paths(const char *runtime) {
    const char *dirs[] = {PS5WL_DATA_ROOT, PS5WL_DATA_ROOT "/pulse", runtime};
    for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
        if (mkdir(dirs[i], 0700) < 0 && errno != EEXIST) return -1;
    const char *path = PS5WL_DATA_ROOT "/pulse/machine-id";
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return errno == EEXIST ? 0 : -1;
    unsigned char id[16];
    char text[33];
    static const char hex[] = "0123456789abcdef";
    pa_random(id, sizeof(id));
    for (unsigned i = 0; i < sizeof(id); i++) {
        text[2*i] = hex[id[i] >> 4];
        text[2*i+1] = hex[id[i] & 15];
    }
    text[32] = '\n';
    size_t offset = 0;
    while (offset < sizeof(text)) {
        ssize_t n = write(fd, text + offset, sizeof(text) - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { close(fd); unlink(path); return -1; }
        offset += (size_t)n;
    }
    return close(fd);
}
#endif

int ps5wl_pulse_run(const atomic_bool *stop) {
    pa_mainloop *loop = NULL;
    pa_core *core = NULL;
    pa_time_event *timer = NULL;
    char *native_path = NULL;
    bool ltdl_ready = false;
    int rc = 1;
    pa_log_set_level(PA_LOG_INFO);
#ifdef __PS5__
    const char *dir = getenv("PS5WL_RUNTIME_DIR");
    char socket_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    int n = snprintf(socket_path, sizeof(socket_path), "%s/pulse", dir && *dir ? dir : "/system_tmp");
    if (n < 0 || (size_t)n + sizeof("/native") > sizeof(socket_path) ||
            prepare_paths(socket_path) < 0) goto finish;
    memcpy(socket_path + n, "/native", sizeof("/native"));
    const char *native = socket_path;
#endif
    if (atomic_load_explicit(stop, memory_order_acquire)) return 0;
    if (lt_dlinit() != 0) goto finish;
    ltdl_ready = true;
    if (ps5_register_modules() < 0) goto finish;
    /* Only preopened modules are available. No on-disk PA modules are needed. */
    lt_dlsetsearchpath("/no/ps5wl/modules");
    loop = pa_mainloop_new();
    if (!(core = pa_core_new(pa_mainloop_get_api(loop), true, false, 0))) goto finish;
    core->state = PA_CORE_RUNNING;
    core->exit_idle_time = -1;
    core->default_sample_spec.rate = 48000;
    core->alternate_sample_rate = 48000;
    pa_cpu_init(&core->cpu_info);
#ifndef __PS5__
    /* Host PA follows its normal PULSE_RUNTIME_PATH/XDG_RUNTIME_DIR rules. */
    if (!(native_path = pa_runtime_path("native"))) goto finish;
    const char *native = native_path;
#endif
    char unix_args[640];
    snprintf(unix_args, sizeof(unix_args), "socket=%s auth-anonymous=1" AUTH_COOKIE, native);
    const char *names[] = {"module-ps5-sink", "module-native-protocol-unix",
                           "module-native-protocol-tcp", "module-suspend-on-idle"};
    const char *args[] = {
#ifdef __PS5__
        "",
#else
        "sink_name=ps5 rate=48000 channels=2",
#endif
        unix_args, "listen=0.0.0.0 port=4713 auth-anonymous=1" AUTH_COOKIE, "timeout=3"};
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (atomic_load_explicit(stop, memory_order_acquire)) { rc = 0; goto finish; }
        pa_module *module;
        if (pa_module_load(&module, core, names[i], args[i]) < 0) goto finish;
    }
    pa_log_notice("embedded PulseAudio 17.0 ready pid=%ld unix=%s TCP=0.0.0.0:4713",
                  (long)getpid(), native);
    struct timeval now;
    pa_gettimeofday(&now);
    timer = core->mainloop->time_new(core->mainloop, &now, check_stop, (void *)stop);
    pa_mainloop_run(loop, &rc);
finish:
    if (timer) core->mainloop->time_free(timer);
    if (core) {
        pa_module_unload_all(core);
        pa_core_unref(core);
    }
    if (loop) pa_mainloop_free(loop);
    if (ltdl_ready) lt_dlexit();
    pa_xfree(native_path);
    return rc;
}
