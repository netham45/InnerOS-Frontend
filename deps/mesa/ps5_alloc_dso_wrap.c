/* PS5 Mesa-only diagnostic: deps/mesa/build.sh ps5 --driver=radv --profile-dso-alloc.
 * The separate build/mesa/ps5-alloc-site/sysroot prefix is not the production
 * sysroot. Install its DSOs beside the matching census compositor
 * (-Dalloc_site_profile=true or -Dalloc_census=true), which must export
 * ps5wl_alloc_site_dso_event/_module in .dynsym before loading any DSO.
 * SDK dladdr does not resolve custom-loaded DSOs, and __dlsym rejects
 * RTLD_NEXT: link-time --wrap calls the real SDK entry points directly.
 *
 * Every successful operation is reported with this wrapper's frame address;
 * the compositor walks the frame-pointer chain from it (the profile build
 * keeps frame pointers and disables sibling-call elimination), so the call
 * site is the allocating Mesa/RADV/Zink function and its callers.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/types.h>

extern void ps5wl_alloc_site_dso_event(void *old_ptr, void *new_ptr, size_t size, uintptr_t frame, unsigned op, int flags);
extern void ps5wl_alloc_site_dso_module(const void *ehdr);
extern const char __ehdr_start;
extern void *__real_malloc(size_t);
extern void *__real_calloc(size_t, size_t);
extern void *__real_realloc(void *, size_t);
extern void __real_free(void *);
extern int __real_posix_memalign(void **, size_t, size_t);
extern void *__real_aligned_alloc(size_t, size_t);
extern void *__real_memalign(size_t, size_t);
extern void *__real_mmap(void *, size_t, int, int, int, off_t);
extern int __real_munmap(void *, size_t);

#define FRAME ((uintptr_t)__builtin_frame_address(0))

__attribute__((constructor)) static void ps5wl_alloc_dso_register(void)
{
    ps5wl_alloc_site_dso_module(&__ehdr_start);
}

__attribute__((noinline)) void *__wrap_malloc(size_t size)
{
    void *result = __real_malloc(size);
    if (result)
        ps5wl_alloc_site_dso_event(NULL, result, size, FRAME, 0, 0);
    return result;
}

__attribute__((noinline)) void *__wrap_calloc(size_t count, size_t size)
{
    void *result = __real_calloc(count, size);
    if (result)
        ps5wl_alloc_site_dso_event(NULL, result, count * size, FRAME, 0, 0);
    return result;
}

__attribute__((noinline)) void *__wrap_realloc(void *ptr, size_t size)
{
    void *result = __real_realloc(ptr, size);
    if (result || size == 0)
        ps5wl_alloc_site_dso_event(ptr, result, size, FRAME, 1, 0);
    return result;
}

__attribute__((noinline)) void __wrap_free(void *ptr)
{
    if (ptr)
        ps5wl_alloc_site_dso_event(ptr, NULL, 0, FRAME, 2, 0);
    __real_free(ptr);
}

__attribute__((noinline)) int __wrap_posix_memalign(void **out, size_t alignment, size_t size)
{
    int rc = __real_posix_memalign(out, alignment, size);
    if (!rc)
        ps5wl_alloc_site_dso_event(NULL, *out, size, FRAME, 0, 0);
    return rc;
}

__attribute__((noinline)) void *__wrap_aligned_alloc(size_t alignment, size_t size)
{
    void *result = __real_aligned_alloc(alignment, size);
    if (result)
        ps5wl_alloc_site_dso_event(NULL, result, size, FRAME, 0, 0);
    return result;
}

__attribute__((noinline)) void *__wrap_memalign(size_t alignment, size_t size)
{
    void *result = __real_memalign(alignment, size);
    if (result)
        ps5wl_alloc_site_dso_event(NULL, result, size, FRAME, 0, 0);
    return result;
}

__attribute__((noinline)) void *__wrap_mmap(void *addr, size_t size, int prot, int flags, int fd, off_t offset)
{
    void *result = __real_mmap(addr, size, prot, flags, fd, offset);
    if (result != MAP_FAILED && (flags & MAP_ANON))
        ps5wl_alloc_site_dso_event(NULL, result, size, FRAME, 3, flags);
    return result;
}

__attribute__((noinline)) int __wrap_munmap(void *ptr, size_t size)
{
    int result = __real_munmap(ptr, size);
    if (!result)
        ps5wl_alloc_site_dso_event(ptr, NULL, size, FRAME, 4, 0);
    return result;
}
