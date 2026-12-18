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
    assert(!ps5wl_census_pc_module(0x10, &name, &offset));
    struct ps5wl_census_module_row rows[72];
    const unsigned n = ps5wl_census_modules_live(rows, 72);
    assert(n >= added + 1 && !strcmp(rows[n - 1].name, "other"));           /* one row per module, then "other" */
    puts("MODULES_LOADER PASS");
    return 0;
}
