/* Host test of the C++ operator new / delete wrappers of the Mesa DSOs (deps/mesa/ps5_alloc_dso_wrap.c) with the router and the slab behind them.  The wrap names are
 * the ones deps/mesa/build.py hands to the linker (read by run-slab-cxx.sh); the C++ runtime is linked statically, as libc++.a is on the console, so everything it
 * allocates passes the wraps; the real operator new behind the wrap plays the SDK's.  Build and run: common/bigheap/test/run-slab-cxx.sh */
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <new>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <stdint.h>
#include <unistd.h>

extern "C" {
#include "ps5wl_bigheap.h"
#include "ps5wl_slab.h"
void *__real_malloc(size_t);          /* glibc's malloc behind the wrap: what the SDK's operator new hands out (slab_cxx_sdk.cpp) */
void *__real_memalign(size_t, size_t);
void __real_free(void *);
}
#include <sys/mman.h>
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0     /* FreeBSD: no page is reserved before it is touched anyway */
#endif

/* The slab's spans and the router's page heap here: glibc for the spans, an mmap page heap for the rest (the console uses its page heaps for both). */
static void *span_alloc(size_t bytes) { return __real_memalign(bytes, bytes); }
static const struct ps5wl_slab_spans spans = { span_alloc, __real_free };
static int pg_reserve(size_t len, void **base)
{
	char *raw = (char *)mmap(NULL, len + PS5WL_BIGHEAP_UNIT, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (raw == MAP_FAILED) return -1;
	*base = (void *)(((uintptr_t)raw + PS5WL_BIGHEAP_UNIT - 1) & ~(uintptr_t)(PS5WL_BIGHEAP_UNIT - 1));
	return 0;
}
static int pg_commit(void *at, size_t len, uint64_t *cookie)
{
	*cookie = 0;
	return mmap(at, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == at ? 0 : -1;
}
static int pg_decommit(void *at, size_t len, uint64_t)
{
	return mmap(at, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == at ? 0 : -1;
}
static const struct ps5wl_bigheap_backend pages = { pg_reserve, pg_commit, pg_decommit, nullptr };
extern "C" void ps5wl_heap_route_start(void)
{
	(void)ps5wl_bigheap_init(ps5wl_bigheap_flexible, &pages, 256ull << 20, 256ull << 20);
}
extern "C" bool ps5wl_heap_route_wait(size_t, uint64_t *) { return false; }

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); _exit(1); } } while (0)

static bool slab_owned(const void *p) { return ps5wl_slab_usable(p) != 0; }

struct alignas(64) Wide { char bytes[64]; };
struct Small { int a; long b; };

static void sc_forms(void)
{
	char *a = new char[100];
	CHECK(slab_owned(a));
	delete[] a;
	Small *s = new Small{1, 2};
	CHECK(slab_owned(s) && s->a == 1 && s->b == 2);
	delete s;                                                    /* sized delete: -fsized-deallocation */
	char *mid = new char[4096];
	CHECK(slab_owned(mid) && ps5wl_slab_usable(mid) == 4096);    /* a large slab class (ACO / NIR vectors and chunks) */
	delete[] mid;
	char *top = new char[50000];
	CHECK(slab_owned(top));                                      /* up to 56 KiB */
	delete[] top;
	char *big = new char[70000];
	CHECK(!slab_owned(big));                                     /* above the top class (the large-block heap is off here): the SDK's operator new */
	delete[] big;
	int *nt = new (std::nothrow) int[10];
	CHECK(nt && slab_owned(nt));
	delete[] nt;
	Wide *w = new Wide;                                          /* aligned new: over 16 bytes is not the slab's */
	CHECK(!slab_owned(w) && ((uintptr_t)w & 63) == 0);
	delete w;
	Wide *wa = new Wide[3];
	CHECK(((uintptr_t)wa & 63) == 0);
	delete[] wa;
	Small *sn = new (std::nothrow) Small;
	CHECK(sn && slab_owned(sn));
	::operator delete(sn, std::nothrow);
	void *al = ::operator new(48, std::align_val_t(16));        /* alignment 16 is the slab's */
	CHECK(slab_owned(al));
	::operator delete(al, std::align_val_t(16));
	void *z = ::operator new(0);
	CHECK(z);
	::operator delete(z);
	delete (int *)nullptr;
	bool thrown = false;
	try { (void)::operator new((size_t)1 << 62); } catch (const std::bad_alloc &) { thrown = true; }
	CHECK(thrown);                                               /* the SDK's operator new keeps its failure semantics */
	CHECK(::operator new((size_t)1 << 62, std::nothrow) == nullptr);
}

static void sc_mixed(void)
{
	/* a block of `new` freed by free(), a block of malloc deleted by delete: both are right, whoever owns it */
	char *n = new char[64];
	CHECK(slab_owned(n));
	free(n);
	char *m = (char *)malloc(64);
	CHECK(slab_owned(m));
	delete[] m;
	char *bm = (char *)malloc(200 * 1024);           /* the large-block heap's, if it were enabled; otherwise the SDK's: delete must be right either way */
	delete[] bm;
	/* a block the SDK's operator new made (here glibc's malloc, unwrapped): the wrapped delete hands it to the SDK's operator delete, not to the slab */
	char *foreign = (char *)__real_malloc(64);
	CHECK(!slab_owned(foreign));
	delete[] foreign;
	/* the C++ runtime is static, like libc++.a on the console: its own allocations (streams, strings) go through the wraps as well */
	std::ostringstream os;
	for (int i = 0; i < 200; i++) os << "block " << i << ' ';
	std::string text = os.str();
	CHECK(text.size() > 1000);
	std::string moved = std::move(text);
	CHECK(moved.size() > 1000);
	struct ps5wl_slab_stats st;
	ps5wl_slab_stats(&st);
	CHECK(st.double_frees == 0);
}

static void sc_containers(void)
{
	std::vector<int> v;
	for (int i = 0; i < 200000; i++) v.push_back(i);
	for (int i = 0; i < 200000; i += 997) CHECK(v[(size_t)i] == i);
	std::map<int, std::string> m;
	for (int i = 0; i < 5000; i++) m[i] = std::string(1 + (size_t)i % 300, 'x');
	std::unordered_map<std::string, std::vector<int>> um;
	for (int i = 0; i < 3000; i++) um["key" + std::to_string(i)].assign((size_t)i % 40, i);
	size_t total = 0;
	for (auto &kv : um) total += kv.second.size();
	CHECK(total > 50000);
	for (int round = 0; round < 20; round++) {
		std::vector<std::string> strs;
		for (int i = 0; i < 2000; i++) strs.emplace_back((size_t)(i % 97), 'a' + (char)(i % 26));
	}
}

static std::atomic<unsigned> failures;
static void storm_worker(unsigned id, std::vector<void *> *handover, std::atomic<int> *slots)
{
	uint64_t seed = 0x9E3779B97F4A7C15ull * (id + 1);
	auto next = [&] { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; };
	std::vector<std::pair<unsigned char *, size_t>> live(256);
	for (unsigned r = 0; r < 200000; r++) {
		auto &e = live[next() % live.size()];
		if (e.first) {
			for (size_t i = 0; i < e.second && i < 16; i++) if (e.first[i] != (unsigned char)(e.second + i)) failures++;
			if ((next() & 3) == 0) {   /* freed by another thread */
				const unsigned x = (unsigned)(next() % handover->size());
				unsigned char *old = (unsigned char *)__atomic_exchange_n(&(*handover)[x], e.first, __ATOMIC_ACQ_REL);
				if (old) delete[] old;
			} else if (next() & 1) {
				delete[] e.first;
			} else {
				::operator delete[](e.first, e.second);
			}
			e.first = nullptr;
		}
		const size_t n = 1 + (next() % 8 == 0 ? next() % 4000 : next() % 300);
		e.first = new unsigned char[n];
		e.second = n;
		for (size_t i = 0; i < n && i < 16; i++) e.first[i] = (unsigned char)(n + i);
	}
	for (auto &e : live) delete[] e.first;
	(void)slots;
}

static void sc_threads(void)
{
	std::vector<void *> handover(64, nullptr);
	std::atomic<int> slots{0};
	std::vector<std::thread> th;
	for (unsigned i = 0; i < 12; i++) th.emplace_back(storm_worker, i, &handover, &slots);
	for (auto &t : th) t.join();
	for (void *p : handover) if (p) delete[] (unsigned char *)p;
	CHECK(failures == 0);
	struct ps5wl_slab_stats st;
	ps5wl_slab_stats(&st);
	fprintf(stderr, "threads: %llu allocs, %llu frees\n", (unsigned long long)st.alloc_n, (unsigned long long)st.free_n);
	CHECK(st.alloc_n - st.free_n == 2 && st.alloc_n > 1000000);   /* the two vectors of this function (the threads, the hand-over slots) are still alive */
	CHECK(st.double_frees == 0 && st.fallback_span == 0);
}

int main(int argc, char **argv)
{
	CHECK(ps5wl_slab_init(256ull << 20, &spans));
	const char *only = argc > 1 ? argv[1] : nullptr;
	struct { const char *name; void (*fn)(); } scenarios[] = {
		{"forms", sc_forms}, {"mixed", sc_mixed}, {"containers", sc_containers}, {"threads", sc_threads},
	};
	for (auto &s : scenarios) {
		if (only && strcmp(only, s.name)) continue;
		s.fn();
		printf("%-11s ok\n", s.name);
		fflush(stdout);
	}
	struct ps5wl_slab_stats st;
	ps5wl_slab_stats(&st);
	printf("slab: %llu allocs %llu frees, %llu spans created, %llu released\n", (unsigned long long)st.alloc_n, (unsigned long long)st.free_n,
	       (unsigned long long)st.span_new, (unsigned long long)st.span_released);
	return 0;
}
