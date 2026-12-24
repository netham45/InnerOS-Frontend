/* Host test of deps/mesa/ps5_alloc_dso_wrap.c's C++ operator new: a `new` the payload's heaps (ps5wl_cxx_new) cannot serve throws
 * std::bad_alloc (the nothrow forms return NULL) instead of falling back to the SDK's operator new; an over-aligned `new` is the SDK's;
 * a `delete` of the payload's block stays the payload's.
 *
 * The test links the wrapper with every --wrap that build.py gives the Mesa DSOs (but mmap/munmap: no census), so the program's own
 * `new` and `delete` go through it and the host C++ runtime plays the SDK's (gcc/libstdc++ share the Itanium C++ ABI the wrapper
 * throws through with the SDK's libc++). On kvmhost, from the frontend root:
 *   N="malloc calloc realloc free posix_memalign aligned_alloc memalign malloc_usable_size _Znwm _Znam _ZnwmRKSt9nothrow_t
 *      _ZnamRKSt9nothrow_t _ZnwmSt11align_val_t _ZnamSt11align_val_t _ZnwmSt11align_val_tRKSt9nothrow_t _ZnamSt11align_val_tRKSt9nothrow_t
 *      _ZdlPv _ZdaPv _ZdlPvm _ZdaPvm _ZdlPvRKSt9nothrow_t _ZdaPvRKSt9nothrow_t _ZdlPvSt11align_val_t _ZdaPvSt11align_val_t
 *      _ZdlPvSt11align_val_tRKSt9nothrow_t _ZdaPvSt11align_val_tRKSt9nothrow_t _ZdlPvmSt11align_val_t _ZdaPvmSt11align_val_t"
 *   (the sized nothrow deletes, which libstdc++ lacks, are stubbed below)
 *   gcc -c -O2 -fPIC -fexceptions -DPS5WL_DSO_CENSUS=0 -DPS5WL_DSO_ROUTE=1 deps/mesa/ps5_alloc_dso_wrap.c -o wrap.o
 *   g++ -O1 -g deps/mesa/tests/ps5-alloc-dso-wrap-new.cpp wrap.o $(for n in $N; do printf -- "-Wl,--wrap=%s " $n; done) -o wrap-new
 *   ./wrap-new */
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>

static int failures;
#define CHECK(c)                                                                                                                           \
   do {                                                                                                                                    \
      if (!(c)) {                                                                                                                          \
         failures++;                                                                                                                       \
         std::printf("FAIL line %d: %s\n", __LINE__, #c);                                                                                \
      }                                                                                                                                    \
   } while (0)

/* The payload's heaps: a pool of 64 KiB, or nothing at all while `full`. */
static bool full;
alignas(16) static unsigned char pool[1 << 16];
static size_t used;

extern "C" {
__attribute__((visibility("default"))) void *
ps5wl_cxx_new(size_t size)
{
   if (full || used + size > sizeof(pool))
      return nullptr;
   void *const p = pool + used;
   used += (size + 15) & ~size_t(15);
   return p;
}
__attribute__((visibility("default"))) bool
ps5wl_free_owned(void *p)
{
   return (unsigned char *)p >= pool && (unsigned char *)p < pool + sizeof(pool);
}
/* The SDK exports these two delete forms; libstdc++ does not, and nothing here calls them. */
void __real__ZdlPvmRKSt9nothrow_t(void *, size_t, const void *) { std::abort(); }
void __real__ZdaPvmRKSt9nothrow_t(void *, size_t, const void *) { std::abort(); }
}

static bool
owned(const void *p)
{
   return ps5wl_free_owned(const_cast<void *>(p));
}

int
main()
{
   /* The payload serves an ordinary new, and its delete stays the payload's (a pool block given to free() would abort). */
   int *const small = new int(7);
   CHECK(owned(small));
   delete small;
   char *const array = new char[3000];
   CHECK(owned(array));
   delete[] array;

   /* Both heaps full: std::bad_alloc, never the SDK's allocator. */
   full = true;
   int thrown = 0;
   try {
      char *const big = new char[1 << 20];
      std::printf("FAIL: new char[1 MiB] returned %p (not the payload's: %d)\n", (void *)big, !owned(big));
      delete[] big;
   } catch (const std::bad_alloc &e) {
      thrown++;
      CHECK(e.what() != nullptr);
   }
   try {
      int *const one = new int(1);
      std::printf("FAIL: new int returned %p\n", (void *)one);
      delete one;
   } catch (const std::bad_alloc &) {
      thrown++;
   }
   CHECK(thrown == 2);
   int *const nothrow = new (std::nothrow) int(2);
   CHECK(nothrow == nullptr);

   /* Over-aligned: the SDK's, full or not. */
   struct alignas(64) wide {
      unsigned char bytes[64];
   };
   wide *const w = new wide();
   CHECK(w && ((uintptr_t)w & 63) == 0 && !owned(w));
   delete w;

   std::printf("ps5-alloc-dso-wrap-new: %d bad_alloc thrown, %s\n", thrown, failures ? "FAILED" : "passed");
   return failures != 0;
}
