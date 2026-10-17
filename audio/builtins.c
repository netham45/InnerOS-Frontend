/* SPDX-License-Identifier: LGPL-2.1-or-later
 * The libltdl preopen loader is the builtin module table. No dlopen or custom
 * symbol-lookup shim is needed; normal PA version/metadata/unload paths apply.
 * Table format: libtool 2.4.7 libltdl/loaders/preopen.c vm_open/vm_sym. */
#include <config.h>
#include <ltdl.h>
#include <string.h>
#include <pulsecore/module.h>
extern int module_ps5_sink_LTX_pa__init(pa_module *);
extern int module_ps5_sink_LTX_pa__get_n_used(pa_module *);
extern void module_ps5_sink_LTX_pa__done(pa_module *);
extern const char * module_ps5_sink_LTX_pa__get_author(void);
extern const char * module_ps5_sink_LTX_pa__get_description(void);
extern const char * module_ps5_sink_LTX_pa__get_usage(void);
extern const char * module_ps5_sink_LTX_pa__get_version(void);
extern bool module_ps5_sink_LTX_pa__load_once(void);
static const lt_dlsymlist module_ps5_sink_symbols[] = {
    {"ps5wl", NULL},
    {"module_ps5_sink.a", NULL},
    {"module_ps5_sink_LTX_pa__init", (void *)module_ps5_sink_LTX_pa__init},
    {"module_ps5_sink_LTX_pa__done", (void *)module_ps5_sink_LTX_pa__done},
    {"module_ps5_sink_LTX_pa__get_author", (void *)module_ps5_sink_LTX_pa__get_author},
    {"module_ps5_sink_LTX_pa__get_description", (void *)module_ps5_sink_LTX_pa__get_description},
    {"module_ps5_sink_LTX_pa__get_usage", (void *)module_ps5_sink_LTX_pa__get_usage},
    {"module_ps5_sink_LTX_pa__get_version", (void *)module_ps5_sink_LTX_pa__get_version},
    {"module_ps5_sink_LTX_pa__load_once", (void *)module_ps5_sink_LTX_pa__load_once},
    {"module_ps5_sink_LTX_pa__get_n_used", (void *)module_ps5_sink_LTX_pa__get_n_used},
    {NULL, NULL}
};
extern int module_native_protocol_unix_LTX_pa__init(pa_module *);
extern void module_native_protocol_unix_LTX_pa__done(pa_module *);
extern const char * module_native_protocol_unix_LTX_pa__get_author(void);
extern const char * module_native_protocol_unix_LTX_pa__get_description(void);
extern const char * module_native_protocol_unix_LTX_pa__get_usage(void);
extern const char * module_native_protocol_unix_LTX_pa__get_version(void);
extern bool module_native_protocol_unix_LTX_pa__load_once(void);
static const lt_dlsymlist module_native_protocol_unix_symbols[] = {
    {"ps5wl", NULL},
    {"module_native_protocol_unix.a", NULL},
    {"module_native_protocol_unix_LTX_pa__init", (void *)module_native_protocol_unix_LTX_pa__init},
    {"module_native_protocol_unix_LTX_pa__done", (void *)module_native_protocol_unix_LTX_pa__done},
    {"module_native_protocol_unix_LTX_pa__get_author", (void *)module_native_protocol_unix_LTX_pa__get_author},
    {"module_native_protocol_unix_LTX_pa__get_description", (void *)module_native_protocol_unix_LTX_pa__get_description},
    {"module_native_protocol_unix_LTX_pa__get_usage", (void *)module_native_protocol_unix_LTX_pa__get_usage},
    {"module_native_protocol_unix_LTX_pa__get_version", (void *)module_native_protocol_unix_LTX_pa__get_version},
    {"module_native_protocol_unix_LTX_pa__load_once", (void *)module_native_protocol_unix_LTX_pa__load_once},
    {NULL, NULL}
};
extern int module_native_protocol_tcp_LTX_pa__init(pa_module *);
extern void module_native_protocol_tcp_LTX_pa__done(pa_module *);
extern const char * module_native_protocol_tcp_LTX_pa__get_author(void);
extern const char * module_native_protocol_tcp_LTX_pa__get_description(void);
extern const char * module_native_protocol_tcp_LTX_pa__get_usage(void);
extern const char * module_native_protocol_tcp_LTX_pa__get_version(void);
extern bool module_native_protocol_tcp_LTX_pa__load_once(void);
static const lt_dlsymlist module_native_protocol_tcp_symbols[] = {
    {"ps5wl", NULL},
    {"module_native_protocol_tcp.a", NULL},
    {"module_native_protocol_tcp_LTX_pa__init", (void *)module_native_protocol_tcp_LTX_pa__init},
    {"module_native_protocol_tcp_LTX_pa__done", (void *)module_native_protocol_tcp_LTX_pa__done},
    {"module_native_protocol_tcp_LTX_pa__get_author", (void *)module_native_protocol_tcp_LTX_pa__get_author},
    {"module_native_protocol_tcp_LTX_pa__get_description", (void *)module_native_protocol_tcp_LTX_pa__get_description},
    {"module_native_protocol_tcp_LTX_pa__get_usage", (void *)module_native_protocol_tcp_LTX_pa__get_usage},
    {"module_native_protocol_tcp_LTX_pa__get_version", (void *)module_native_protocol_tcp_LTX_pa__get_version},
    {"module_native_protocol_tcp_LTX_pa__load_once", (void *)module_native_protocol_tcp_LTX_pa__load_once},
    {NULL, NULL}
};
extern int module_suspend_on_idle_LTX_pa__init(pa_module *);
extern void module_suspend_on_idle_LTX_pa__done(pa_module *);
extern const char * module_suspend_on_idle_LTX_pa__get_author(void);
extern const char * module_suspend_on_idle_LTX_pa__get_description(void);
extern const char * module_suspend_on_idle_LTX_pa__get_usage(void);
extern const char * module_suspend_on_idle_LTX_pa__get_version(void);
extern bool module_suspend_on_idle_LTX_pa__load_once(void);
static const lt_dlsymlist module_suspend_on_idle_symbols[] = {
    {"ps5wl", NULL},
    {"module_suspend_on_idle.a", NULL},
    {"module_suspend_on_idle_LTX_pa__init", (void *)module_suspend_on_idle_LTX_pa__init},
    {"module_suspend_on_idle_LTX_pa__done", (void *)module_suspend_on_idle_LTX_pa__done},
    {"module_suspend_on_idle_LTX_pa__get_author", (void *)module_suspend_on_idle_LTX_pa__get_author},
    {"module_suspend_on_idle_LTX_pa__get_description", (void *)module_suspend_on_idle_LTX_pa__get_description},
    {"module_suspend_on_idle_LTX_pa__get_usage", (void *)module_suspend_on_idle_LTX_pa__get_usage},
    {"module_suspend_on_idle_LTX_pa__get_version", (void *)module_suspend_on_idle_LTX_pa__get_version},
    {"module_suspend_on_idle_LTX_pa__load_once", (void *)module_suspend_on_idle_LTX_pa__load_once},
    {NULL, NULL}
};
int ps5_register_modules(void) {
    if (lt_dlpreload(module_ps5_sink_symbols) != 0) return -1;
    if (lt_dlpreload(module_native_protocol_unix_symbols) != 0) return -1;
    if (lt_dlpreload(module_native_protocol_tcp_symbols) != 0) return -1;
    if (lt_dlpreload(module_suspend_on_idle_symbols) != 0) return -1;
    return 0;
}
bool ps5_builtin_module_exists(const char *name) {
    static const char * const modules[] = {
        "module-ps5-sink", "module-native-protocol-unix",
        "module-native-protocol-tcp", "module-suspend-on-idle"
    };
    for (unsigned i = 0; i < sizeof(modules) / sizeof(modules[0]); i++)
        if (strcmp(name, modules[i]) == 0) return true;
    return false;
}
