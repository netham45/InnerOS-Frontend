/* Host-model fixed mapping regression: bind, unbind and rebind actual BO pages. */
#include "radv_ps5_platform.h"
#include <dlfcn.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); return 1; } } while (0)

int main(int argc, char **argv)
{
   if (argc != 2)
      return 2;
   void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   CHECK(lib);
   bool (*alloc)(uint64_t, uint64_t, bool, struct radv_ps5_memory *) = dlsym(lib, "radv_ps5_memory_alloc");
   void (*free_mem)(struct radv_ps5_memory *) = dlsym(lib, "radv_ps5_memory_free");
   bool (*reserve)(uint64_t, bool, bool, uint64_t, struct radv_ps5_memory *) = dlsym(lib, "radv_ps5_vrange_reserve");
   void (*release)(struct radv_ps5_memory *) = dlsym(lib, "radv_ps5_vrange_release");
   bool (*bind)(void *, uint64_t, const struct radv_ps5_memory *, uint64_t) = dlsym(lib, "radv_ps5_vrange_bind");
   bool (*unbind)(void *, uint64_t) = dlsym(lib, "radv_ps5_vrange_unbind");
   CHECK(alloc && free_mem && reserve && release && bind && unbind);

   const uint64_t page = RADV_PS5_PAGE_BYTES;
   struct radv_ps5_memory bo = {0};
   CHECK(alloc(page * 4, page, false, &bo));
   memset(bo.cpu, 0x31, page);
   memset(bo.cpu + page, 0x42, page);
   memset(bo.cpu + page * 2, 0x53, page);

   for (unsigned window = 0; window != 2; window++) {
      struct radv_ps5_memory sparse = {0};
      CHECK(reserve(page * 4, window != 0, false, 0, &sparse));
      CHECK((uintptr_t)sparse.cpu % page == 0 && sparse.bytes >= page * 4);
      CHECK(!bind(sparse.cpu + 1, page, &bo, 0));
      CHECK(!bind(sparse.cpu, page - 1, &bo, 0));
      CHECK(!bind(sparse.cpu, page, &bo, 1));
      CHECK(!bind(sparse.cpu, page, &bo, bo.bytes));
      CHECK(!bind(sparse.cpu + sparse.bytes, page, &bo, 0));
      CHECK(!unbind(sparse.cpu + 1, page));
      CHECK(!unbind(sparse.cpu, page - 1));
      CHECK(!unbind(sparse.cpu + sparse.bytes, page));
      CHECK(sparse.cpu[0] == 0);
      CHECK(bind(sparse.cpu, page * 2, &bo, 0));
      CHECK(sparse.cpu[0] == 0x31 && sparse.cpu[page] == 0x42);
      sparse.cpu[page] = 0x71;
      CHECK(bo.cpu[page] == 0x71);
      CHECK(unbind(sparse.cpu + page, page));
      CHECK(sparse.cpu[page] == 0 && bo.cpu[page] == 0x71);
      sparse.cpu[page] = 0x93; /* Scratch absorbs stores; BO is unaffected. */
      CHECK(bo.cpu[page] == 0x71);
      CHECK(bind(sparse.cpu + page, page, &bo, page * 2));
      CHECK(sparse.cpu[page] == 0x53);
      CHECK(bind(sparse.cpu, page, &bo, page));
      CHECK(sparse.cpu[0] == 0x71);
      CHECK(unbind(sparse.cpu, page * 2));
      CHECK(sparse.cpu[0] == 0 && sparse.cpu[page] == 0);
      release(&sparse);
   }
   free_mem(&bo);
   CHECK(dlclose(lib) == 0);
   puts("PASS sparse bind/unbind/rebind, scratch and page alignment");
   return 0;
}
