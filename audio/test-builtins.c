/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Runs the production preload table with actual PA modules, substituting the
 * upstream null sink for PS5 hardware output. No mock protocol or loader. */
#include <config.h>
#include <signal.h>
#include <stdio.h>
#include <ltdl.h>
#include <pulse/mainloop.h>
#include <pulse/mainloop-signal.h>
#include <pulsecore/core.h>
#include <pulsecore/cpu.h>
#include <pulsecore/module.h>
#include <pulsecore/log.h>
int ps5_register_modules(void);
bool ps5_builtin_module_exists(const char *);
static void stop(pa_mainloop_api *api, pa_signal_event *event, int sig, void *unused) {
    (void)event; (void)sig; (void)unused;
    api->quit(api, 0);
}
int main(int argc, char **argv) {
    if (argc != 3) return 2;
    pa_log_set_level(PA_LOG_INFO);
    if (lt_dlinit() || ps5_register_modules()) return 1;
    if (!ps5_builtin_module_exists("module-ps5-sink") || ps5_builtin_module_exists("absent")) return 1;
    /* A deliberately nonexistent search path proves the preload loader wins. */
    lt_dlsetsearchpath("/no/ps5wl/modules/here");
    pa_mainloop *mainloop = pa_mainloop_new();
    pa_core *core = pa_core_new(pa_mainloop_get_api(mainloop), true, false, 0);
    if (!core) return 1;
    core->state = PA_CORE_RUNNING;
    core->exit_idle_time = -1;
    pa_cpu_init(&core->cpu_info);
    pa_module *module;
    char unix_args[512], tcp_args[128];
    snprintf(unix_args, sizeof(unix_args), "socket=%s auth-anonymous=1", argv[1]);
    snprintf(tcp_args, sizeof(tcp_args), "listen=127.0.0.1 port=%s auth-anonymous=1", argv[2]);
    if (pa_module_load(&module, core, "module-ps5-sink", "sink_name=ps5-test rate=48000 channels=2") < 0 ||
        pa_module_load(&module, core, "module-native-protocol-unix", unix_args) < 0 ||
        pa_module_load(&module, core, "module-native-protocol-tcp", tcp_args) < 0 ||
        pa_module_load(&module, core, "module-suspend-on-idle", "timeout=3") < 0) return 1;
    pa_signal_init(pa_mainloop_get_api(mainloop));
    pa_signal_new(SIGTERM, stop, NULL);
    int rc = 0;
    pa_mainloop_run(mainloop, &rc);
    pa_module_unload_all(core);
    pa_core_unref(core);
    pa_signal_done();
    pa_mainloop_free(mainloop);
    lt_dlexit();
    return rc;
}
