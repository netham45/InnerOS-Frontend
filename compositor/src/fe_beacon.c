/* Frontend beacon: see fe_beacon.h. Runs on the safety watchdog thread. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "fe_beacon.h"
#include "build_identity.h"
#include "ps5log.h"
#include "pf.h"

#include <dirent.h>
#include <dlfcn.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef PS5WL_PS5
#include <signal.h>
/* Sony's sys/proc.h uses stack_t even when this build's SDK signal.h hides its typedef behind __XSI_VISIBLE (as in session_ps5.c). */
#if !__XSI_VISIBLE
typedef struct __stack_t stack_t;
#endif
#include <errno.h>
#include <stddef.h>
#include <sys/sysctl.h>
#include <sys/user.h>
extern int sceKernelAvailableFlexibleMemorySize(size_t *size);
extern int64_t sceKernelGetDirectMemorySize(void);
extern int32_t sceKernelAvailableDirectMemorySize(int64_t search_start, int64_t search_end, size_t alignment, int64_t *physical_start, size_t *available);
#endif

#ifdef PS5WL_PS5

/* One sysctl as a number (4 or 8 bytes), -1 when the console lacks it. Lock-free counters: this cannot wait on a page. */
static int64_t fe_sysctl_read(const char *name) {
	uint64_t value = 0;
	size_t length = sizeof(value);
	if (sysctlbyname(name, &value, &length, NULL, 0) != 0)
		return -1;
	if (length == sizeof(uint32_t))
		return (int64_t)(uint32_t)value;
	return length == sizeof(uint64_t) ? (int64_t)value : -1;
}

/* The kernel keeps the page counters per VM container, `vm.stats.vm0.*` ... `vm.stats.vm10.*` (kernel_1060 0x4c4670); the stock `vm.stats.vm.*` names are not there. */
#define FE_VM_CONTAINERS 11
static int64_t fe_vm_read(int container, const char *field) {
	char name[64];
	snprintf(name, sizeof(name), "vm.stats.vm%d.%s", container, field);
	return fe_sysctl_read(name);
}

/* The containers this console has, found once (beacon thread only). */
static unsigned fe_vm_containers(void) {
	static unsigned present;
	static int looked;
	if (!looked) {
		looked = 1;
		for (int i = 0; i < FE_VM_CONTAINERS; ++i)
			if (fe_vm_read(i, "v_page_count") >= 0)
				present |= 1u << i;
	}
	return present;
}

/* One sysctl; `vm.stats.vm.<field>` is that field summed over the containers. */
static int64_t fe_sysctl_number(const char *name) {
	static const char prefix[] = "vm.stats.vm.";
	if (strncmp(name, prefix, sizeof(prefix) - 1) != 0)
		return fe_sysctl_read(name);
	const unsigned present = fe_vm_containers();
	int64_t sum = -1;
	for (int i = 0; i < FE_VM_CONTAINERS; ++i) {
		if (!(present >> i & 1u))
			continue;
		const int64_t value = fe_vm_read(i, name + sizeof(prefix) - 1);
		if (value >= 0)
			sum = (sum < 0 ? 0 : sum) + value;
	}
	return sum;
}

/* "0:pages/free,3:pages/free": each container's share of the sums on the beacon-vm line. */
static void fe_vm_by_container(char *out, size_t capacity) {
	const unsigned present = fe_vm_containers();
	size_t used = 0;
	out[0] = '\0';
	for (int i = 0; i < FE_VM_CONTAINERS && used < capacity; ++i) {
		if (!(present >> i & 1u))
			continue;
		const int n = snprintf(out + used, capacity - used, "%s%d:%" PRId64 "/%" PRId64, used ? "," : "", i, fe_vm_read(i, "v_page_count"), fe_vm_read(i, "v_free_count"));
		if (n < 0)
			return;
		used += (size_t)n;
	}
}

/* Where the console's physical pages are, every second: the host ran out of free pages (every host thread asleep in `vmwait`, 100 % of the sampled block
 * workers, in the freeze of 2026-12-18) with the compositor's RSS at 3-12 GB and the guest holding its own 4.9 GB wired, and nothing in the log said who
 * had the pages or how far the pagedaemon got.  Pages here are the console's (16 KiB each).  Runs on the watchdog thread, which must never wait: kernel
 * counters only, no allocator call (the allocator totals are in host-memory's malloc_stats_fast line; rss_kb above is the 1 Hz heap proxy). */
static void fe_emit_vm_line(uint64_t seq) {
	/* Read once: it never changes.  Not hw.physmem, the same number in bytes: Sony's kernel refuses it (not on its approved list, kernel_1060 0x57e3be)
	 * and prints an error for every read. */
	static int64_t physmem;
	if (physmem == 0) {
		const int64_t pages = fe_sysctl_number("hw.availpages");
		physmem = pages < 0 ? -1 : pages * getpagesize();
	}
	char by_vm[FE_VM_CONTAINERS * 24];
	fe_vm_by_container(by_vm, sizeof(by_vm));
	ps5log("fe: beacon-vm seq=%" PRIu64 " pages=%" PRId64 " free=%" PRId64 " wire=%" PRId64 " act=%" PRId64
		" inact=%" PRId64 " cache=%" PRId64 " fmin=%" PRId64 " fres=%" PRId64 " ftgt=%" PRId64 " pdwake=%" PRId64 " pdpages=%" PRId64
		" bufspace=%" PRId64 " dirtybufs=%" PRId64 " physmem=%" PRId64 " by_vm=%s",
		seq,
		fe_sysctl_number("vm.stats.vm.v_page_count"), fe_sysctl_number("vm.stats.vm.v_free_count"),
		fe_sysctl_number("vm.stats.vm.v_wire_count"), fe_sysctl_number("vm.stats.vm.v_active_count"),
		fe_sysctl_number("vm.stats.vm.v_inactive_count"), fe_sysctl_number("vm.stats.vm.v_cache_count"),
		fe_sysctl_number("vm.stats.vm.v_free_min"), fe_sysctl_number("vm.stats.vm.v_free_reserved"),
		fe_sysctl_number("vm.stats.vm.v_free_target"), fe_sysctl_number("vm.stats.vm.v_pdwakeups"),
		fe_sysctl_number("vm.stats.vm.v_pdpages"), fe_sysctl_number("vfs.bufspace"), fe_sysctl_number("vfs.numdirtybuffers"),
		physmem, by_vm);
}

/* A per-process sysctl of the kernel's appmgr node (kern.app.<name>.<pid>): the number for this process, -1 when the console lacks it. */
static int64_t fe_sysctl_pid_number(const char *name, int pid) {
	int mib[CTL_MAXNAME];
	size_t count = CTL_MAXNAME;
	if (sysctlnametomib(name, mib, &count) != 0 || count >= CTL_MAXNAME)
		return -1;
	mib[count++] = pid;
	uint64_t value = 0;
	size_t length = sizeof(value);
	if (sysctl(mib, (u_int)count, &value, &length, NULL, 0) != 0)
		return -1;
	if (length == sizeof(uint32_t))
		return (int64_t)(uint32_t)value;
	return length == sizeof(uint64_t) ? (int64_t)value : -1;
}

/* A struct-valued sysctl as little-endian 64-bit words in hex (at most 12), "-" when unreadable; *bytes is the length the kernel returned. */
static void fe_sysctl_words(const char *name, char *out, size_t cap, long *bytes) {
	uint64_t buffer[32];
	size_t length = sizeof(buffer);
	size_t used = 0;
	*bytes = -1;
	out[0] = '-';
	out[1] = '\0';
	if (sysctlbyname(name, buffer, &length, NULL, 0) != 0)
		return;
	*bytes = (long)length;
	out[0] = '\0';
	for (size_t i = 0; i < length / sizeof(uint64_t) && i < 12; i++) {
		const int n = snprintf(out + used, cap - used, "%s%" PRIx64, i ? "," : "", buffer[i]);
		if (n < 0 || (size_t)n >= cap - used)
			break;
		used += (size_t)n;
	}
}

/* The page-level pager's side of a stall, every second (the `vm.stats.vm.*` page counts above read -1 on this console, so this reads what else a FreeBSD kernel offers and prints -1 for
 * whatever is missing).  vm.vmtotal (struct vmtotal, mirrored here: five int16 thread counts, then int32 page counts from offset 12): dw = threads in disk wait, pw = in PAGE WAIT (asleep
 * on a page: vmwait, a swap-in, a page-in), sl = sleeping, sw = swapped out, free = free pages, rm / arm = resident (active) pages, vm / avm = virtual (active) pages.  A thread of ours that
 * sleeps for seconds in the SDK allocator while the GPU is idle and the budgets are free is in `pw` if the console's pager is paging our flexible memory (docs/PS5_SWAP_RE.md: the 1 GiB the
 * host heap lives in is pageable and swap-backed) or ran out of pages.  The v_swap* / v_vnodepgs* / v_intrans counters say how many pages moved; vm.swap_* the swap device's size and use. */
static void fe_emit_vm2_line(uint64_t seq) {
	unsigned char total[128];
	size_t length = sizeof(total);
	int32_t words[9] = {-1, -1, -1, -1, -1, -1, -1, -1, -1};
	int16_t counts[5] = {-1, -1, -1, -1, -1};
	long total_bytes = -1;
	if (seq % 15 == 1 && sysctlbyname("vm.vmtotal", total, &length, NULL, 0) == 0) {   /* the kernel walks every process for this one: every 15 s, not every second (the guest's processes are host processes) */
		total_bytes = (long)length;
		if (length >= 48) {
			memcpy(counts, total, sizeof(counts));
			memcpy(words, total + 12, sizeof(words));
		}
	}
	ps5log("fe: beacon-vm2 seq=%" PRIu64 " vmtotal_bytes=%ld rq_dw_pw_sl_sw=%d/%d/%d/%d/%d vm=%d avm=%d rm=%d arm=%d free=%d swap_total=%" PRId64 " swap_reserved=%" PRId64
		" swappgsin=%" PRId64 " swappgsout=%" PRId64 " swapin=%" PRId64 " swapout=%" PRId64 " vnodepgsin=%" PRId64 " vnodepgsout=%" PRId64 " intrans=%" PRId64 " vmfaults=%" PRId64
		" pdscans=%" PRId64 " pdlaundry=%" PRId64,
		seq, total_bytes, counts[0], counts[1], counts[2], counts[3], counts[4], words[0], words[1], words[2], words[3], words[8], fe_sysctl_number("vm.swap_total"),
		fe_sysctl_number("vm.swap_reserved"), fe_sysctl_number("vm.stats.vm.v_swappgsin"), fe_sysctl_number("vm.stats.vm.v_swappgsout"), fe_sysctl_number("vm.stats.vm.v_swapin"),
		fe_sysctl_number("vm.stats.vm.v_swapout"), fe_sysctl_number("vm.stats.vm.v_vnodepgsin"), fe_sysctl_number("vm.stats.vm.v_vnodepgsout"), fe_sysctl_number("vm.stats.vm.v_intrans"),
		fe_sysctl_number("vm.stats.vm.v_vm_faults"), fe_sysctl_number("vm.stats.vm.v_pdpages"), fe_sysctl_number("vm.stats.vm.v_laundry_count"));
}

/* What the kernel says about this title's memory budget, once a minute (the kernel's own names, from kernel_1060: appmgr's sysctl node kern.app, debug.systemfmem; docs/PS5_MEMORY_MAP.md).
 * max_ext is the largest extendedDirectMemorySizeInMiB param.json may ask for (0 or 220 MiB by memconf), ext what this title has, dmem/fmem the pid's configured direct and flexible
 * sizes and the flexible still available; memconf and sysfmem are the raw application_memory_configuration structs (the first words: name pointer, RAM size, DMEM size, ...). */
static void fe_emit_budget_line(uint64_t seq) {
	char memconf[12 * 17 + 1], sysfmem[12 * 17 + 1];
	long memconf_bytes, sysfmem_bytes;
	const int pid = (int)getpid();
	size_t flex_avail = 0;

	fe_sysctl_words("kern.app.memconf", memconf, sizeof(memconf), &memconf_bytes);
	fe_sysctl_words("debug.systemfmem", sysfmem, sizeof(sysfmem), &sysfmem_bytes);
	if (sceKernelAvailableFlexibleMemorySize(&flex_avail) != 0)
		flex_avail = 0;
	ps5log("fe: beacon-budget seq=%" PRIu64 " max_ext=%" PRId64 " ext=%" PRId64 " dmem_pid=%" PRId64 " fmem_pid=%" PRId64 " fmem_avail_pid=%" PRId64
		" dmem_total=%" PRId64 " flex_avail=%zu memconf_bytes=%ld memconf=%s sysfmem_bytes=%ld sysfmem=%s",
		seq, fe_sysctl_number("kern.app.max_ext_dmem_size"), fe_sysctl_number("kern.app.ext_dmem_size"),
		fe_sysctl_pid_number("kern.app.dmem_size_pid", pid), fe_sysctl_pid_number("kern.app.fmem_size_pid", pid),
		fe_sysctl_pid_number("kern.app.fmem_avail_pid", pid), sceKernelGetDirectMemorySize(), flex_avail, memconf_bytes, memconf,
		sysfmem_bytes, sysfmem);
}
#endif

/* Producers that live in other translation units; each may be absent (host tests, a build without the session). */
extern unsigned ps5wl_session_diag_skipped(void) __attribute__((weak));
extern int ps5wl_fe_ctl_inflight(char *buf, size_t cap) __attribute__((weak));
extern int ps5wl_fe_ctl_lines(char *buf, size_t cap) __attribute__((weak));
extern int ps5wl_fe_rammap_lines(char *buf, size_t cap) __attribute__((weak));
extern int ps5_backend_flip_line(char *buf, size_t cap) __attribute__((weak));
/* Heap accounting (common/census/ps5wl_heap_account.c): one summary line with the 5 s beacon. */
extern size_t ps5wl_heap_account_summary(char *buf, size_t cap) __attribute__((weak));

size_t fe_beacon_format(char *buf, size_t cap, const struct fe_beacon_sample *s) {
	if (!cap)
		return 0;
	int n = snprintf(buf, cap,
		"fe: beacon seq=%" PRIu64 " up_ms=%" PRIu64 " rss_kb=%" PRId64 " vsz_kb=%" PRId64 " thr=%d flex_avail=%" PRId64
		" diag_skipped=%u hb_age_ms=%" PRId64 " win=%d win_off_ms=%" PRId64 " ring_head=%" PRIu64 " lost_lines=%" PRIu64
		" stderr_lines=%" PRIu64 " stderr_bytes=%" PRIu64 " ctl_inflight=%s",
		s->seq, s->up_ms, s->rss_kb, s->vsz_kb, s->thr, s->flex_avail, s->diag_skipped, s->hb_age_ms, s->win, s->win_off_ms,
		s->ring_head, s->lost_lines, s->stderr_lines, s->stderr_bytes, s->ctl_inflight[0] ? s->ctl_inflight : "0");
	if (n < 0)
		return 0;
	return (size_t)n < cap ? (size_t)n : cap - 1;
}

/* The last beacons: one writer (the watchdog), any reader. A slot's version is odd while it is being written; a reader keeps a copy only if the
 * version was even and unchanged around the copy. */
static struct {
	_Atomic unsigned ver;
	char text[FE_BEACON_LINE_MAX + 1];
} recent[FE_BEACON_RECENT];
static _Atomic uint64_t recent_count;

static void recent_add(const char *line) {
	const uint64_t at = atomic_load_explicit(&recent_count, memory_order_relaxed);
	__typeof__(recent[0]) *slot = &recent[at % FE_BEACON_RECENT];
	atomic_fetch_add_explicit(&slot->ver, 1, memory_order_acq_rel);
	snprintf(slot->text, sizeof(slot->text), "%s", line);
	atomic_fetch_add_explicit(&slot->ver, 1, memory_order_release);
	atomic_store_explicit(&recent_count, at + 1, memory_order_release);
}

size_t ps5wl_fe_beacon_recent(unsigned max, char *buf, size_t cap) {
	if (!cap)
		return 0;
	buf[0] = '\0';
	const uint64_t count = atomic_load_explicit(&recent_count, memory_order_acquire);
	if (max > FE_BEACON_RECENT)
		max = FE_BEACON_RECENT;
	uint64_t first = count > max ? count - max : 0;
	size_t used = 0;
	for (uint64_t i = first; i < count; i++) {
		char copy[FE_BEACON_LINE_MAX + 1];
		const __typeof__(recent[0]) *slot = &recent[i % FE_BEACON_RECENT];
		const unsigned before = atomic_load_explicit(&slot->ver, memory_order_acquire);
		if (before & 1)
			continue;
		memcpy(copy, slot->text, sizeof(copy));
		if (atomic_load_explicit(&slot->ver, memory_order_acquire) != before)
			continue;
		copy[sizeof(copy) - 1] = '\0';
		const size_t len = strlen(copy);
		if (used + len + 2 > cap)
			break;
		memcpy(buf + used, copy, len);
		used += len;
		buf[used++] = '\n';
		buf[used] = '\0';
	}
	return used;
}

#ifdef PS5WL_PS5
/* Own process, on the beacon thread only (the buffer is not shared). Sizes follow the KERNEL's record, as session_ps5.c's host_kinfo_proc. */
static void read_own_proc(int64_t *rss_kb, int64_t *vsz_kb, int *thr) {
	static char buffer[4096];
	const pid_t pid = getpid();
	int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
	size_t length = sizeof(buffer);
	if (sysctl(mib, 4, buffer, &length, NULL, 0))
		return;
	struct kinfo_proc proc;
	memset(&proc, 0, sizeof(proc));
	memcpy(&proc, buffer, length < sizeof(proc) ? length : sizeof(proc));
	const size_t rss_end = offsetof(struct kinfo_proc, ki_rssize) + sizeof(proc.ki_rssize);
	const size_t size_end = offsetof(struct kinfo_proc, ki_size) + sizeof(proc.ki_size);
	const size_t thr_end = offsetof(struct kinfo_proc, ki_numthreads) + sizeof(proc.ki_numthreads);
	if (proc.ki_pid != pid)
		return;
	if (length >= rss_end && proc.ki_structsize >= (int)rss_end && proc.ki_rssize >= 0)
		*rss_kb = (int64_t)proc.ki_rssize * (int64_t)getpagesize() / 1024;
	if (length >= size_end && proc.ki_structsize >= (int)size_end)
		*vsz_kb = (int64_t)(proc.ki_size / 1024u);
	if (length >= thr_end && proc.ki_structsize >= (int)thr_end && proc.ki_numthreads >= 0)
		*thr = proc.ki_numthreads;
}
#endif

/* ps5wl_radv_*_state(char *out, size_t size): Mesa patches 0075-0078, found by dlsym. A symbol is looked up again every 10th beacon until it is
 * found, so a Mesa loaded late is picked up and an older Mesa costs one lookup per 10 s. */
struct radv_state {
	const char *symbol;
	int (*fn)(char *, size_t);
};
static struct radv_state radv_prt = {"ps5wl_radv_prt_state", NULL}, radv_gpuq = {"ps5wl_radv_queue_state", NULL},
		radv_sce = {"ps5wl_radv_sce_state", NULL}, radv_obj = {"ps5wl_radv_obj_state", NULL};

static void radv_resolve(struct radv_state *s) {
	if (!s->fn)
		*(void **)&s->fn = dlsym(RTLD_DEFAULT, s->symbol);
}

/* One `fe: <state lines>`: the export fills one or more '\n' separated lines that already begin with their family word (sce, prt, obj, gpuq). */
static void emit_state_lines(char *text, size_t used_max) {
	(void)used_max;
	for (char *line = text; *line;) {
		char *end = strchr(line, '\n');
		if (end)
			*end = '\0';
		if (*line)
			ps5log("fe: %.*s", FE_BEACON_LINE_MAX - 4, line);
		if (!end)
			break;
		line = end + 1;
	}
}

static void emit_radv(struct radv_state *s) {
	if (!s->fn)
		return;
	char text[1024];
	text[0] = '\0';
	const int lines = s->fn(text, sizeof(text));
	text[sizeof(text) - 1] = '\0';
	if (lines > 0)
		emit_state_lines(text, sizeof(text));
}

static void emit_producer(int (*fn)(char *, size_t)) {
	if (!fn)
		return;
	char text[1536];
	text[0] = '\0';
	const int n = fn(text, sizeof(text));
	text[sizeof(text) - 1] = '\0';
	if (n > 0 && text[0])
		emit_state_lines(text, sizeof(text));
}

/* `fe: rss-split rss_kb= prt_zero_alias_kb= rss_less_alias_kb=` from the RADV prt line's sparse_mib / bound_mib.  The kernel's RSS (ki_rssize) counts every page table entry of a
 * direct-memory mapping, and Mesa's sparse emulation (radv_ps5_prt.c) maps ONE 2 MiB zero block under every unbound page of a sparse buffer: BL4's 4 GiB sparse buffer added
 * 4,275,027,968 bytes to direct_virtual and 3.6 GiB to RSS the second it was created, for 2 MiB of memory (2026-12-19 launch: rss 11.70 -> 15.30 GiB with prt sparse_mib 0 -> 4096,
 * back to 11.14 when the game ended).  The alias estimate is (sparse - bound); what is left is what the process holds, give or take other aliases.  Returns the length, 0 when the
 * prt line has no sparse_mib / bound_mib or RSS was not read. */
size_t fe_rss_split_format(char *buf, size_t cap, int64_t rss_kb, const char *prt) {
	if (!cap)
		return 0;
	buf[0] = '\0';
	if (rss_kb < 0 || !prt)
		return 0;
	const char *sp = strstr(prt, "sparse_mib="), *bd = strstr(prt, "bound_mib=");
	if (!sp || !bd)
		return 0;
	char *end;
	const unsigned long long sparse = strtoull(sp + 11, &end, 10);
	if (end == sp + 11)
		return 0;
	const unsigned long long bound = strtoull(bd + 10, &end, 10);
	if (end == bd + 10)
		return 0;
	const int64_t alias_kb = sparse > bound ? (int64_t)(sparse - bound) * 1024 : 0;
	const int64_t less = rss_kb > alias_kb ? rss_kb - alias_kb : 0;
	int n = snprintf(buf, cap, "fe: rss-split rss_kb=%" PRId64 " prt_zero_alias_kb=%" PRId64 " rss_less_alias_kb=%" PRId64, rss_kb, alias_kb, less);
	if (n < 0)
		return 0;
	return (size_t)n < cap ? (size_t)n : cap - 1;
}

static void emit_prt(int64_t rss_kb) {
	if (!radv_prt.fn)
		return;
	char text[1024];
	text[0] = '\0';
	const int lines = radv_prt.fn(text, sizeof(text));
	text[sizeof(text) - 1] = '\0';
	if (lines <= 0)
		return;
	char split[160];
	const size_t n = fe_rss_split_format(split, sizeof(split), rss_kb, text);
	emit_state_lines(text, sizeof(text));
	if (n)
		ps5log("%s", split);
}

#if defined(PS5WL_PF) && PS5WL_PF
static void pf_window(int *in_window, int64_t *off_ms) {
	const uint64_t phase = ps5pf_tsc() % PS5PF_PERIOD_TSC;
	if (phase < PS5PF_WINDOW_TSC) {
		*in_window = 1;
		*off_ms = 0;
	} else {
		*in_window = 0;
		*off_ms = (int64_t)((phase - PS5PF_WINDOW_TSC) / (uint64_t)PF_TSC_KHZ);
	}
}
#endif

/* Bytes in Mesa's shader cache directory (MESA_SHADER_CACHE_DIR: the mesa-db files of RADV and Zink), once a minute.  The cap (MESA_SHADER_CACHE_MAX_SIZE, 1G) is
 * what the database compacts to half of when it is reached: a cache that sits near it is evicting the entries of earlier sessions, which the next launch compiles
 * again.  Every logged slow pipeline of a load is a miss; this line says whether the cache that should have answered it fit. */
static void cache_dir_bytes(const char *path, unsigned depth, uint64_t *bytes, unsigned *files, unsigned *budget)
{
	DIR *dir = opendir(path);
	if (!dir)
		return;
	struct dirent *entry;
	while ((entry = readdir(dir)) && *budget) {
		if (entry->d_name[0] == '.' && (!entry->d_name[1] || (entry->d_name[1] == '.' && !entry->d_name[2])))
			continue;
		(*budget)--;
		char child[512];
		if (snprintf(child, sizeof(child), "%s/%s", path, entry->d_name) >= (int)sizeof(child))
			continue;
		struct stat st;
		if (stat(child, &st))
			continue;
		if (S_ISDIR(st.st_mode)) {
			if (depth < 4)
				cache_dir_bytes(child, depth + 1, bytes, files, budget);
		} else if (S_ISREG(st.st_mode)) {
			*bytes += (uint64_t)st.st_size;
			(*files)++;
		}
	}
	closedir(dir);
}

static void emit_shader_cache_size(void)
{
	const char *dir = getenv("MESA_SHADER_CACHE_DIR");
	if (!dir || !*dir)
		return;
	uint64_t bytes = 0;
	unsigned files = 0, budget = 4096;
	cache_dir_bytes(dir, 0, &bytes, &files, &budget);
	const char *max = getenv("MESA_SHADER_CACHE_MAX_SIZE");
	ps5log("fe: shader-cache dir=%s bytes=%" PRIu64 " files=%u max=%s", dir, bytes, files, max ? max : "-");
}

void ps5wl_fe_beacon_tick(long now_ms, long heartbeat_ms) {
	static long last_ms = -1, base_ms;
	static uint64_t seq;
	if (last_ms >= 0 && now_ms - last_ms < 1000)
		return;
	if (last_ms < 0)
		base_ms = now_ms;
	last_ms = now_ms;
	seq++;

	struct fe_beacon_sample s = {
		.seq = seq, .up_ms = (uint64_t)(now_ms - base_ms), .rss_kb = -1, .vsz_kb = -1, .thr = -1, .flex_avail = -1,
		.hb_age_ms = heartbeat_ms > 0 && now_ms >= heartbeat_ms ? now_ms - heartbeat_ms : 0,
	};
#ifdef PS5WL_PS5
	read_own_proc(&s.rss_kb, &s.vsz_kb, &s.thr);
	size_t flex = 0;
	if (sceKernelAvailableFlexibleMemorySize(&flex) == 0)
		s.flex_avail = (int64_t)flex;
#endif
	if (ps5wl_session_diag_skipped)
		s.diag_skipped = ps5wl_session_diag_skipped();
#if defined(PS5WL_PF) && PS5WL_PF
	pf_window(&s.win, &s.win_off_ms);
#endif
	s.ring_head = ps5log_ring_head();
	s.lost_lines = ps5log_relay_lost_lines();
	ps5log_stderr_counts(&s.stderr_bytes, &s.stderr_lines);
	if (ps5wl_fe_ctl_inflight)
		(void)ps5wl_fe_ctl_inflight(s.ctl_inflight, sizeof(s.ctl_inflight));

	char line[FE_BEACON_LINE_MAX + 1];
	fe_beacon_format(line, sizeof(line), &s);
	recent_add(line);
	ps5log("%s", line);
#ifdef PS5WL_PS5
	fe_emit_vm_line(seq);
	fe_emit_vm2_line(seq);
	if (seq % 60 == 1)
		fe_emit_budget_line(seq);
#endif

	if (seq % 10 == 1) {
		radv_resolve(&radv_prt);
		radv_resolve(&radv_gpuq);
		radv_resolve(&radv_sce);
		radv_resolve(&radv_obj);
	}
	emit_prt(s.rss_kb);
	emit_radv(&radv_gpuq);

	if (seq % 60 == 1) {
		char identity[256];
		ps5wl_build_identity(identity, sizeof(identity));
		ps5log("fe: %s", identity);   /* once a minute: any log segment says which build wrote it */
		emit_shader_cache_size();
	}
	if (seq % 5 != 0)
		return;
	if (ps5wl_heap_account_summary) {
		char heap[FE_BEACON_LINE_MAX + 1];
		if (ps5wl_heap_account_summary(heap, sizeof(heap)))
			ps5log("fe: %s", heap);
	}
#ifdef PS5WL_PS5
	/* The direct-memory scan walks Sony's map: every fifth second only. */
	int64_t physical = -1;
	size_t largest = 0;
	const int64_t pool = sceKernelGetDirectMemorySize();
	const int rc = pool > 0 ? sceKernelAvailableDirectMemorySize(0, pool, 16384, &physical, &largest) : -1;
	ps5log("fe: beacon-map seq=%" PRIu64 " direct_pool=%" PRId64 " direct_largest_free=%zu direct_largest_start=0x%" PRIx64 " direct_rc=0x%x",
		seq, pool, largest, (uint64_t)physical, (unsigned)rc);
#endif
	emit_radv(&radv_sce);
	emit_radv(&radv_obj);
	if (ps5_backend_flip_line) {
		char flip[FE_BEACON_LINE_MAX + 1];
		const int n = ps5_backend_flip_line(flip, sizeof(flip));
		if (n > 0)
			ps5log("%s", flip);
	}
	emit_producer(ps5wl_fe_ctl_lines);
	emit_producer(ps5wl_fe_rammap_lines);
}
