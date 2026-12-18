/* The SDK's operator new / delete (libSceLibcInternal), emulated for the host test of the wrappers (slab_cxx.cpp): they allocate from the unwrapped allocator (glibc's
 * malloc behind --wrap=malloc) and free to it, so a slab block that reaches one of them unwrapped is a bad free (glibc aborts or corrupts).  These are the symbols the
 * wrapper's __real__Z... resolve to, one per form the SDK exports.  Its own translation unit: a reference to a symbol defined in the same object is not an undefined
 * reference, so --wrap would not rewrite it. */
#include <new>
#include <stddef.h>

extern "C" {
void *__real_malloc(size_t);
void *__real_memalign(size_t, size_t);
void __real_free(void *);
}

static void *sdk_new(size_t n, size_t align, bool nothrow)
{
	void *p = align > 16 ? __real_memalign(align, n ? n : 1) : __real_malloc(n ? n : 1);
	if (!p && !nothrow) throw std::bad_alloc();
	return p;
}
void *operator new(size_t n) { return sdk_new(n, 1, false); }
void *operator new[](size_t n) { return sdk_new(n, 1, false); }
void *operator new(size_t n, const std::nothrow_t &) noexcept { return sdk_new(n, 1, true); }
void *operator new[](size_t n, const std::nothrow_t &) noexcept { return sdk_new(n, 1, true); }
void *operator new(size_t n, std::align_val_t a) { return sdk_new(n, (size_t)a, false); }
void *operator new[](size_t n, std::align_val_t a) { return sdk_new(n, (size_t)a, false); }
void *operator new(size_t n, std::align_val_t a, const std::nothrow_t &) noexcept { return sdk_new(n, (size_t)a, true); }
void *operator new[](size_t n, std::align_val_t a, const std::nothrow_t &) noexcept { return sdk_new(n, (size_t)a, true); }
void operator delete(void *p) noexcept { __real_free(p); }
void operator delete[](void *p) noexcept { __real_free(p); }
void operator delete(void *p, size_t) noexcept { __real_free(p); }
void operator delete[](void *p, size_t) noexcept { __real_free(p); }
void operator delete(void *p, const std::nothrow_t &) noexcept { __real_free(p); }
void operator delete[](void *p, const std::nothrow_t &) noexcept { __real_free(p); }
void operator delete(void *p, std::align_val_t) noexcept { __real_free(p); }
void operator delete[](void *p, std::align_val_t) noexcept { __real_free(p); }
void operator delete(void *p, size_t, std::align_val_t) noexcept { __real_free(p); }
void operator delete[](void *p, size_t, std::align_val_t) noexcept { __real_free(p); }
void operator delete(void *p, std::align_val_t, const std::nothrow_t &) noexcept { __real_free(p); }
void operator delete[](void *p, std::align_val_t, const std::nothrow_t &) noexcept { __real_free(p); }
extern "C" {   /* the nonstandard sized nothrow forms the SDK also exports */
void _ZdlPvmRKSt9nothrow_t(void *p, size_t, const void *) { __real_free(p); }
void _ZdaPvmRKSt9nothrow_t(void *p, size_t, const void *) { __real_free(p); }
}
