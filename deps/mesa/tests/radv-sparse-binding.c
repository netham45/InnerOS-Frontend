/* Check real host-model aliases for the PS5 winsys fixed sparse bind path. */
#include "radv_ps5_platform.h"
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #test); return 1; } } while (0)

int main(int argc, char **argv)
{
   if (argc != 2)
      return 2;
   void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   CHECK(library);
   bool (*init)(void) = dlsym(library, "radv_ps5_platform_init");
   CHECK(init && init());
   bool (*alloc)(uint64_t, uint64_t, bool, struct radv_ps5_memory *) = dlsym(library, "radv_ps5_memory_alloc");
   void (*free_bo)(struct radv_ps5_memory *) = dlsym(library, "radv_ps5_memory_free");
   bool (*reserve)(uint64_t, bool, bool, uint64_t, struct radv_ps5_memory *) = dlsym(library, "radv_ps5_vrange_reserve");
   void (*release)(struct radv_ps5_memory *) = dlsym(library, "radv_ps5_vrange_release");
   bool (*bind)(void *, uint64_t, const struct radv_ps5_memory *, uint64_t) = dlsym(library, "radv_ps5_vrange_bind");
   bool (*unbind)(void *, uint64_t) = dlsym(library, "radv_ps5_vrange_unbind");
   CHECK(alloc && free_bo && reserve && release && bind && unbind);

   const uint64_t page = RADV_PS5_PAGE_BYTES;
   struct radv_ps5_memory backing = {0};
   CHECK(alloc(page * 4, page, false, &backing));

   for (unsigned window32 = 0; window32 < 2; window32++) {
      memset(backing.cpu, 0x15, page);
      memset(backing.cpu + page, 0x26, page);
      memset(backing.cpu + 2 * page, 0x37, page);
      struct radv_ps5_memory sparse = {0};
      CHECK(reserve(page * 4, window32 != 0, false, 0, &sparse));
      /* Model independent aperture occupants and overlapping remaps. */
      struct radv_ps5_memory second = {0};
      CHECK(reserve(page * 2, window32 != 0, false, 0, &second));
      CHECK(second.cpu != sparse.cpu);
      CHECK(bind(second.cpu, page, &backing, 2 * page));
      CHECK(second.cpu[0] == 0x37);
      CHECK((uintptr_t)sparse.cpu % page == 0 && sparse.bytes >= 4 * page);
      CHECK(sparse.cpu[0] == 0);
      CHECK(!bind(sparse.cpu + 1, page, &backing, 0));
      CHECK(!bind(sparse.cpu, page - 1, &backing, 0));
      CHECK(!bind(sparse.cpu, page, &backing, 1));
      CHECK(!bind(sparse.cpu, page, &backing, backing.bytes));
      CHECK(!bind(sparse.cpu + sparse.bytes, page, &backing, 0));
      CHECK(!unbind(sparse.cpu + 1, page));
      CHECK(!unbind(sparse.cpu + sparse.bytes, page));
      CHECK(bind(sparse.cpu, 2 * page, &backing, 0));
      CHECK(sparse.cpu[0] == 0x15 && sparse.cpu[page] == 0x26);
      CHECK(bind(sparse.cpu, page, &backing, 0));
      CHECK(unbind(sparse.cpu, page));
      CHECK(sparse.cpu[0] == 0 && second.cpu[0] == 0x37);
      CHECK(bind(sparse.cpu, page, &backing, 0));
      sparse.cpu[page] = 0x48;
      CHECK(backing.cpu[page] == 0x48);
      CHECK(unbind(sparse.cpu + page, page));
      CHECK(sparse.cpu[page] == 0 && backing.cpu[page] == 0x48);
      sparse.cpu[page] = 0x59; /* Unbound writes must never touch BO pages. */
      CHECK(backing.cpu[page] == 0x48);
      CHECK(bind(sparse.cpu + page, page, &backing, 2 * page));
      CHECK(sparse.cpu[page] == 0x37);
      CHECK(bind(sparse.cpu, page, &backing, page));
      CHECK(sparse.cpu[0] == 0x48);
      CHECK(unbind(sparse.cpu, 2 * page));
      CHECK(sparse.cpu[0] == 0 && sparse.cpu[page] == 0);
      release(&sparse);
      CHECK(unbind(second.cpu, page));
      release(&second);
   }
   free_bo(&backing);
   CHECK(dlclose(library) == 0);
   puts("PASS sparse fixed bind/unbind/rebind, scratch and 16-KiB alignment");
   return 0;
}
