/* Host test of ps5wl_census_modules_from_loader: the loader's object list fills the module table (executable and shared objects), pc -> module+offset resolves
 * for code in the executable and in libc, a second call adds nothing, and the heap ledger's module rows are no longer all "other".
 *   cc -std=gnu11 -O1 -Wall -Wextra -Werror -pthread -I common/census -I common/ps5log -o modules-loader common/census/test/modules-loader.c \
 *      common/census/ps5wl_census.c common/census/ps5wl_heap_account.c -ldl && ./modules-loader */
#define _GNU_SOURCE
#include "ps5wl_census.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(void)
{
    const char *name = NULL;
    uintptr_t offset = 0;
    assert(!ps5wl_census_pc_module((uintptr_t)&main, &name, &offset));      /* nothing registered yet */
    const unsigned added = ps5wl_census_modules_from_loader();
    assert(added >= 2);                                                     /* the executable and at least libc */
    assert(ps5wl_census_pc_module((uintptr_t)&main, &name, &offset) && name && offset > 0);
    printf("main -> %s+0x%lx (%u modules)\n", name, (unsigned long)offset, added);
    assert(!strcmp(name, "ps5wl") || strstr(name, "modules-loader"));
    const char *libc_name = NULL;
    uintptr_t libc_offset = 0;
    assert(ps5wl_census_pc_module((uintptr_t)&getppid, &libc_name, &libc_offset) && strstr(libc_name, "libc"));
    printf("getppid -> %s+0x%lx\n", libc_name, (unsigned long)libc_offset);
    assert(ps5wl_census_modules_from_loader() == 0);                        /* already registered by base */
    /* Every registered object has a log line; the executable's (built with --build-id) carries its GNU build id, which must equal the one the file says. */
    {
        char line[192], want[64] = "", cmd[160];
        snprintf(cmd, sizeof(cmd), "readelf -n /proc/%d/exe 2>/dev/null | sed -n 's/.*Build ID: *//p'", (int)getpid());
        FILE *p = popen(cmd, "r");
        if (p) { if (fgets(want, sizeof(want), p)) want[strcspn(want, "\n")] = 0; pclose(p); }
        unsigned lines = 0, exe_with_id = 0;
        for (unsigned i = 0; ps5wl_census_module_line(i, line, sizeof(line)); ++i) {
            lines++;
            assert(!strncmp(line, "census: module name=", 20) && strstr(line, " base=0x") && strstr(line, " end=0x") && strstr(line, " build_id="));
            if (strstr(line, "modules-loader") || strstr(line, "name=ps5wl ")) {
                const char *id = strstr(line, "build_id=") + 9;
                printf("%s\n", line);
                assert(want[0] && !strcmp(id, want));       /* not "-": the note was found and read whole */
                exe_with_id++;
            }
        }
        assert(lines >= added && exe_with_id == 1);
        assert(!ps5wl_census_module_line(lines, line, sizeof(line)));
    }
    assert(!ps5wl_census_pc_module(0x10, &name, &offset));
    struct ps5wl_census_module_row rows[72];
    const unsigned n = ps5wl_census_modules_live(rows, 72);
    assert(n >= added + 1 && !strcmp(rows[n - 1].name, "other"));           /* one row per module, then "other" */
    puts("MODULES_LOADER PASS");
    return 0;
}
