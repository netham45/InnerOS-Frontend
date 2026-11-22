/* PS5 Mesa-only diagnostic: deps/mesa/build.sh ps5 --driver=radv --profile-dso-alloc.
 * The separate build/mesa/ps5-alloc-site/sysroot prefix is not the production
 * sysroot. Install its DSOs beside the matching profiling compositor, which
 * must export ps5wl_alloc_site_dso_event in .dynsym before loading any DSO.
 * SDK dladdr does not resolve custom-loaded DSOs, and __dlsym rejects
 * RTLD_NEXT: link-time --wrap calls the real SDK entry points directly.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/types.h>

extern void ps5wl_alloc_site_dso_event(void *old_ptr, void *new_ptr,
                                         size_t size, uintptr_t caller,
                                         uintptr_t parent, unsigned op, int flags);
extern void *__real_malloc(size_t);
extern void *__real_calloc(size_t, size_t);
extern void *__real_realloc(void *, size_t);
extern void __real_free(void *);
extern void *__real_mmap(void *, size_t, int, int, int, off_t);
extern int __real_munmap(void *, size_t);

/* Both return addresses precede the event call; the PS5 profile build keeps
 * frame pointers and disables sibling-call elimination in Mesa C/C++ code. */
#define SITE ((uintptr_t)__builtin_return_address(0)), \
             ((uintptr_t)__builtin_return_address(1))

__attribute__((noinline)) void *
__wrap_malloc(size_t size)
{
    void *result = __real_malloc(size);
    if (result)
        ps5wl_alloc_site_dso_event(NULL, result, size, SITE, 0, 0);
    return result;
}

__attribute__((noinline)) void *
__wrap_calloc(size_t count, size_t size)
{
    void *result = __real_calloc(count, size);
    if (result)
        ps5wl_alloc_site_dso_event(NULL, result, count * size, SITE, 0, 0);
    return result;
}

__attribute__((noinline)) void *
__wrap_realloc(void *ptr, size_t size)
{
    void *result = __real_realloc(ptr, size);
    if (result)
        ps5wl_alloc_site_dso_event(ptr, result, size, SITE, 1, 0);
    /* realloc(ptr, 0) may free ptr while returning NULL, depending on libc;
     * that ambiguous case cannot be reported as a successful realloc. */
    return result;
}

__attribute__((noinline)) void
__wrap_free(void *ptr)
{
    __real_free(ptr);
    if (ptr)
        ps5wl_alloc_site_dso_event(ptr, NULL, 0, SITE, 2, 0);
}

__attribute__((noinline)) void *
__wrap_mmap(void *addr, size_t size, int prot, int flags, int fd, off_t offset)
{
    void *result = __real_mmap(addr, size, prot, flags, fd, offset);
    if (result != MAP_FAILED && (flags & MAP_ANON))
        ps5wl_alloc_site_dso_event(NULL, result, size, SITE, 3, flags);
    return result;
}

__attribute__((noinline)) int
__wrap_munmap(void *ptr, size_t size)
{
    int result = __real_munmap(ptr, size);
    if (!result)
        ps5wl_alloc_site_dso_event(ptr, NULL, size, SITE, 4, 0);
    return result;
}
