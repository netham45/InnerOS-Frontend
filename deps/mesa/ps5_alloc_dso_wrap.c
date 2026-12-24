/* PS5 Mesa DSO allocator wrapper, linked into every shared Mesa link by
 * deps/mesa/build.sh ps5 --driver=radv with --profile-dso-alloc and/or
 * --process-alloc (each a separate prefix, never the production sysroot).
 * Link-time --wrap sends the DSO's malloc family here (SDK dladdr does not
 * resolve custom-loaded DSOs and __dlsym rejects RTLD_NEXT, so there is no
 * runtime interposition); the executable entry points named below are strong
 * UND symbols bound by the root loader from the matching payload's .dynsym.
 *
 * PS5WL_DSO_CENSUS=1 (--profile-dso-alloc): every successful operation is
 * reported to ps5wl_alloc_site_dso_event with this wrapper's frame address;
 * the compositor walks the frame-pointer chain from it (the profile build
 * keeps frame pointers and disables sibling-call elimination), so the call
 * site is the allocating Mesa/RADV/Zink function and its callers. Install
 * beside a census compositor (-Dalloc_census=true).
 *
 * PS5WL_DSO_ROUTE=1 (--process-alloc): the heap functions are the payload's
 * process allocator layer (ps5wl_malloc & co., gpu-server/alloc) instead of
 * the SDK allocator, so the executable and the DSOs share one allocator and
 * pointers cross freely between them (the layer routes free/realloc by
 * address; libc and over-limit pointers still go to the SDK allocator).
 * Install beside a -Dprocess_alloc=true compositor. mmap/munmap are wrapped
 * only for the census.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/types.h>

#if !defined(PS5WL_DSO_CENSUS) || !defined(PS5WL_DSO_ROUTE)
#error "define PS5WL_DSO_CENSUS and PS5WL_DSO_ROUTE (0 or 1)"
#endif
#if !PS5WL_DSO_CENSUS && !PS5WL_DSO_ROUTE
#error "the wrapper needs the census, the route, or both"
#endif

#if PS5WL_DSO_ROUTE
/* The executable's heap (compositor/src/backend/ps5/alloc_site.c: blocks of 64 KiB and more from direct memory, the rest from the SDK allocator, free and
 * realloc routed by address).  Weak: a payload that does not export it leaves every DSO allocation on the SDK allocator, which is then also what frees it,
 * so the pair is consistent either way.  The census event (below) is reported after the operation like with the SDK allocator. */
extern void *ps5wl_malloc(size_t) __attribute__((weak));
extern void *ps5wl_calloc(size_t, size_t) __attribute__((weak));
extern void *ps5wl_realloc(void *, size_t) __attribute__((weak));
extern void ps5wl_free(void *) __attribute__((weak));
extern int ps5wl_posix_memalign(void **, size_t, size_t) __attribute__((weak));
extern void *ps5wl_aligned_alloc(size_t, size_t) __attribute__((weak));
extern void *ps5wl_memalign(size_t, size_t) __attribute__((weak));
extern size_t ps5wl_malloc_usable_size(void *) __attribute__((weak));
extern void *__real_malloc(size_t);
extern void *__real_calloc(size_t, size_t);
extern void *__real_realloc(void *, size_t);
extern void __real_free(void *);
extern int __real_posix_memalign(void **, size_t, size_t);
extern void *__real_aligned_alloc(size_t, size_t);
extern void *__real_memalign(size_t, size_t);
extern size_t __real_malloc_usable_size(void *);
static inline void *heap_malloc(size_t n) { return ps5wl_malloc ? ps5wl_malloc(n) : __real_malloc(n); }
static inline void *heap_calloc(size_t c, size_t n) { return ps5wl_calloc ? ps5wl_calloc(c, n) : __real_calloc(c, n); }
static inline void *heap_realloc(void *p, size_t n) { return ps5wl_realloc ? ps5wl_realloc(p, n) : __real_realloc(p, n); }
static inline void heap_free(void *p) { if (ps5wl_free) ps5wl_free(p); else __real_free(p); }
static inline int heap_posix_memalign(void **o, size_t a, size_t n) { return ps5wl_posix_memalign ? ps5wl_posix_memalign(o, a, n) : __real_posix_memalign(o, a, n); }
static inline void *heap_aligned_alloc(size_t a, size_t n) { return ps5wl_aligned_alloc ? ps5wl_aligned_alloc(a, n) : __real_aligned_alloc(a, n); }
static inline void *heap_memalign(size_t a, size_t n) { return ps5wl_memalign ? ps5wl_memalign(a, n) : __real_memalign(a, n); }
#define HEAP(name) heap_##name
#else
extern void *__real_malloc(size_t);
extern void *__real_calloc(size_t, size_t);
extern void *__real_realloc(void *, size_t);
extern void __real_free(void *);
extern int __real_posix_memalign(void **, size_t, size_t);
extern void *__real_aligned_alloc(size_t, size_t);
extern void *__real_memalign(size_t, size_t);
#define HEAP(name) __real_##name
#endif

#if PS5WL_DSO_CENSUS
/* Weak: the heap accounting build ships these DSOs in the production sysroot, where a payload that does not export the census entry points (a probe, a
 * client that loads libvulkan) must still load and simply not report. */
extern void ps5wl_alloc_site_dso_event(void *old_ptr, void *new_ptr, size_t size, uintptr_t frame, unsigned op, int flags) __attribute__((weak));
extern void ps5wl_alloc_site_dso_module(const void *ehdr) __attribute__((weak));
extern const char __ehdr_start;
extern void *__real_mmap(void *, size_t, int, int, int, off_t);
extern int __real_munmap(void *, size_t);

#define FRAME ((uintptr_t)__builtin_frame_address(0))
#define EVENT(old_ptr, new_ptr, size, op, flags) do { if (ps5wl_alloc_site_dso_event) ps5wl_alloc_site_dso_event(old_ptr, new_ptr, size, FRAME, op, flags); } while (0)

__attribute__((constructor)) static void ps5wl_alloc_dso_register(void)
{
    if (ps5wl_alloc_site_dso_module)
        ps5wl_alloc_site_dso_module(&__ehdr_start);
}
#else
#define EVENT(old_ptr, new_ptr, size, op, flags) ((void)0)
#endif

__attribute__((noinline)) void *__wrap_malloc(size_t size)
{
    void *result = HEAP(malloc)(size);
    if (result)
        EVENT(NULL, result, size, 0, 0);
    return result;
}

__attribute__((noinline)) void *__wrap_calloc(size_t count, size_t size)
{
    void *result = HEAP(calloc)(count, size);
    if (result)
        EVENT(NULL, result, count * size, 0, 0);
    return result;
}

__attribute__((noinline)) void *__wrap_realloc(void *ptr, size_t size)
{
    void *result = HEAP(realloc)(ptr, size);
    if (result || size == 0)
        EVENT(ptr, result, size, 1, 0);
    return result;
}

__attribute__((noinline)) void __wrap_free(void *ptr)
{
    if (ptr)
        EVENT(ptr, NULL, 0, 2, 0);
    HEAP(free)(ptr);
}

__attribute__((noinline)) int __wrap_posix_memalign(void **out, size_t alignment, size_t size)
{
    int rc = HEAP(posix_memalign)(out, alignment, size);
    if (!rc)
        EVENT(NULL, *out, size, 0, 0);
    return rc;
}

__attribute__((noinline)) void *__wrap_aligned_alloc(size_t alignment, size_t size)
{
    void *result = HEAP(aligned_alloc)(alignment, size);
    if (result)
        EVENT(NULL, result, size, 0, 0);
    return result;
}

__attribute__((noinline)) void *__wrap_memalign(size_t alignment, size_t size)
{
    void *result = HEAP(memalign)(alignment, size);
    if (result)
        EVENT(NULL, result, size, 0, 0);
    return result;
}

#if PS5WL_DSO_ROUTE
/* A DSO that asks for a block's size must ask the allocator that owns it. */
size_t __wrap_malloc_usable_size(void *ptr)
{
    return ps5wl_malloc_usable_size ? ps5wl_malloc_usable_size(ptr) : __real_malloc_usable_size(ptr);
}

/* C++ operator new / delete.  The SDK's live in libSceLibcInternal beside malloc, on the same mspace behind the same mutex, and they are not malloc/free references
 * the wraps above can reach: ACO's std containers and every other `new` of the Mesa DSOs went straight to that mutex (the compile rings sleep on it).  A `new`
 * aligned to at most 16 bytes is the payload's (ps5wl_cxx_new: its slab or large-block heap); when that returns NULL both heaps are full, and the `new` fails
 * there and then (std::bad_alloc, or NULL for the nothrow forms) instead of taking the SDK's allocator, which would put Mesa's memory beyond the payload's
 * limits.  An over-aligned `new`, or any `new` in a payload without ps5wl_cxx_new, is the SDK's own.  A `delete` first asks whether the block is the payload's
 * (ps5wl_free_owned, so a block of `malloc`
 * deleted by `delete` is freed right too) and otherwise calls the SDK's operator delete, which is what a block of the SDK's operator new needs.  Every delete form the SDK
 * exports is wrapped (a slab block must never reach one of them unwrapped); the census is not told about C++ blocks, as before. */
extern void *ps5wl_cxx_new(size_t) __attribute__((weak));
extern _Bool ps5wl_free_owned(void *) __attribute__((weak));
static inline int cxx_payload(size_t align) { return ps5wl_cxx_new && align <= 16; }
static inline int cxx_owned(void *p) { return ps5wl_free_owned && ps5wl_free_owned(p); }

/* throw std::bad_alloc() from C (Itanium C++ ABI, as libc++ and libstdc++ both implement it): the exception object is the class's vtable pointer
 * (std::exception has no data), which points past the vtable's offset-to-top and typeinfo words.  build.py compiles this file with -fexceptions,
 * so the unwinder can cross this frame. */
extern void *__cxa_allocate_exception(size_t);
extern void __cxa_throw(void *, void *, void (*)(void *)) __attribute__((noreturn));
extern char _ZTISt9bad_alloc[];
extern char _ZTVSt9bad_alloc[];
extern void _ZNSt9bad_allocD1Ev(void *);
__attribute__((noreturn, noinline)) static void cxx_throw_bad_alloc(void)
{
    void **const exception = __cxa_allocate_exception(sizeof(void *));
    *exception = _ZTVSt9bad_alloc + 2 * sizeof(void *);
    __cxa_throw(exception, _ZTISt9bad_alloc, _ZNSt9bad_allocD1Ev);
}

#define CXX_NEW(m) extern void *__real_##m(size_t); \
    void *__wrap_##m(size_t n) { \
        if (!cxx_payload(1)) return __real_##m(n); \
        void *p = ps5wl_cxx_new(n); \
        if (!p) cxx_throw_bad_alloc(); \
        return p; }
#define CXX_NEW_NT(m) extern void *__real_##m(size_t, const void *); \
    void *__wrap_##m(size_t n, const void *nt) { return cxx_payload(1) ? ps5wl_cxx_new(n) : __real_##m(n, nt); }
#define CXX_NEW_AL(m) extern void *__real_##m(size_t, size_t); \
    void *__wrap_##m(size_t n, size_t al) { \
        if (!cxx_payload(al)) return __real_##m(n, al); \
        void *p = ps5wl_cxx_new(n); \
        if (!p) cxx_throw_bad_alloc(); \
        return p; }
#define CXX_NEW_AL_NT(m) extern void *__real_##m(size_t, size_t, const void *); \
    void *__wrap_##m(size_t n, size_t al, const void *nt) { return cxx_payload(al) ? ps5wl_cxx_new(n) : __real_##m(n, al, nt); }
CXX_NEW(_Znwm)
CXX_NEW(_Znam)
CXX_NEW_NT(_ZnwmRKSt9nothrow_t)
CXX_NEW_NT(_ZnamRKSt9nothrow_t)
CXX_NEW_AL(_ZnwmSt11align_val_t)
CXX_NEW_AL(_ZnamSt11align_val_t)
CXX_NEW_AL_NT(_ZnwmSt11align_val_tRKSt9nothrow_t)
CXX_NEW_AL_NT(_ZnamSt11align_val_tRKSt9nothrow_t)

#define CXX_DEL(m) extern void __real_##m(void *); void __wrap_##m(void *p) { if (p && !cxx_owned(p)) __real_##m(p); }
#define CXX_DEL_SZ(m) extern void __real_##m(void *, size_t); void __wrap_##m(void *p, size_t s) { if (p && !cxx_owned(p)) __real_##m(p, s); }
#define CXX_DEL_NT(m) extern void __real_##m(void *, const void *); void __wrap_##m(void *p, const void *nt) { if (p && !cxx_owned(p)) __real_##m(p, nt); }
#define CXX_DEL_SZ_NT(m) extern void __real_##m(void *, size_t, const void *); \
    void __wrap_##m(void *p, size_t s, const void *nt) { if (p && !cxx_owned(p)) __real_##m(p, s, nt); }
#define CXX_DEL_SZ_SZ(m) extern void __real_##m(void *, size_t, size_t); \
    void __wrap_##m(void *p, size_t s, size_t a) { if (p && !cxx_owned(p)) __real_##m(p, s, a); }
CXX_DEL(_ZdlPv)
CXX_DEL(_ZdaPv)
CXX_DEL_SZ(_ZdlPvm)
CXX_DEL_SZ(_ZdaPvm)
CXX_DEL_NT(_ZdlPvRKSt9nothrow_t)
CXX_DEL_NT(_ZdaPvRKSt9nothrow_t)
CXX_DEL_SZ(_ZdlPvSt11align_val_t)      /* (void *, align_val_t) */
CXX_DEL_SZ(_ZdaPvSt11align_val_t)
CXX_DEL_SZ_NT(_ZdlPvSt11align_val_tRKSt9nothrow_t)
CXX_DEL_SZ_NT(_ZdaPvSt11align_val_tRKSt9nothrow_t)
CXX_DEL_SZ_NT(_ZdlPvmRKSt9nothrow_t)
CXX_DEL_SZ_NT(_ZdaPvmRKSt9nothrow_t)
CXX_DEL_SZ_SZ(_ZdlPvmSt11align_val_t)  /* (void *, size_t, align_val_t) */
CXX_DEL_SZ_SZ(_ZdaPvmSt11align_val_t)
#endif

#if PS5WL_DSO_CENSUS
__attribute__((noinline)) void *__wrap_mmap(void *addr, size_t size, int prot, int flags, int fd, off_t offset)
{
    void *result = __real_mmap(addr, size, prot, flags, fd, offset);
    if (result != MAP_FAILED && (flags & MAP_ANON))
        EVENT(NULL, result, size, 3, flags);
    return result;
}

__attribute__((noinline)) int __wrap_munmap(void *ptr, size_t size)
{
    int result = __real_munmap(ptr, size);
    if (!result)
        EVENT(ptr, NULL, size, 4, 0);
    return result;
}
#endif
