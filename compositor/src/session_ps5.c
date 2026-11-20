/*
 * PS5 session ops (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 6.2).  Built with -Dsession=true.
 *
 * The plain-payload loader (system area) installed the module and INIT'd the core; this app only attaches to it, drives it
 * through syscall 210 and detaches.  Sequence proven on the console up to the control ops by ps5/app/ml_app_attach_probe.c
 * (Ps5Loader): ml_attach -> 504 hello with stage CONTROL | ATTACH | BIND -> syscall 210 ops -> 210 DETACH -> ml_detach.
 * BIND makes the core stop the guest itself if this process dies (its process_exit handler), so the guest never outlives the app.
 *
 * ABI: core/include/lkl_core_abi.h (STATE, HALT, DETACH, BRIDGE) and lkl_bridge_abi.h (KEY_POWER through the virtio-input
 * keyboard); loader library: ml_lib.h.  Every control struct starts with its own size (too small = EINVAL).
 *
 * BOOT is not here: its arguments (root disk, command line, RAM, scanout) are the core owner's recipe.  The build links a
 * function ps5wl_session_boot_core() supplied with -Dsession_boot_c=<file>; it calls ps5wl_core_ctl(LKL_CTL_BOOT, ...).
 */
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION

#include "session_ops.h"

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include <wlr/util/log.h>

#include "lkl_core_abi.h"
#include "lkl_bridge_abi.h"
#include "ml_lib.h"
#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB > 0
#include "ps5wl_donate.h"
#endif

#define CORE_ARG_MAGIC 0x3145524f434c4b4cULL    /* "LKLCORE1" */
#define STAGE_CONTROL 5u
#define STAGE_FLAG_ATTACH 0x80u                 /* rdx = stage | MiB << 8 | flags << 20 (Ps5Core ps5_abi.h) */
#define STAGE_FLAG_BIND 0x100u                  /* the core stops the guest when this process exits */
#define KEY_POWER_CODE 116
#define EV_KEY_TYPE 1

/* Supplied by the core owner's boot recipe (-Dsession_boot_c); returns 0 or a negative errno. */
int ps5wl_session_boot_core(void);

/* One control op (syscall 210; session_ps5_sys.c).  Returns 0 or a negative errno.  Separate so the host test can stand in for the core. */
int ps5wl_core_ctl(unsigned op, void *args);

static int ps5_attach(void *ctx) {
	uint64_t rdx = 0;
	unsigned char carry = 0;
	uint64_t rax;
	int rc;

	(void)ctx;
	wlr_log(WLR_INFO, "session: ml_attach begin pid=%d uid=%u", getpid(), (unsigned)getuid());
	rc = ml_attach();
	if (rc != 0) {
		wlr_log(WLR_ERROR, "session: ml_attach failed, step %d (nothing changed)", rc);
		return -EIO;
	}
	wlr_log(WLR_INFO, "session: ml_attach complete; binding core to pid=%d", getpid());
	rax = ml_dispatch(2 /* hello */, (uint64_t)KERNEL_ADDRESS_TEXT_BASE,
			STAGE_CONTROL | ((uint64_t)(STAGE_FLAG_ATTACH | STAGE_FLAG_BIND) << 20), (uint64_t)KERNEL_ADDRESS_DATA_BASE,
			(uint64_t)getpid(), CORE_ARG_MAGIC, &rdx, &carry);
	if (carry || (rdx >> 48) != 0x5035 || (rdx & 0xffffff)) {
		wlr_log(WLR_ERROR, "session: core attach refused: rax=0x%llx rdx=0x%llx carry=%u",
				(unsigned long long)rax, (unsigned long long)rdx, carry);
		(void)ml_detach();      /* the core did not take the vector: the library's own attachment goes */
		return -EIO;
	}
	wlr_log(WLR_INFO, "session: core attached; RAM donation is next");
	return 0;
}

#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB > 0
/*
 * RAM donation (Ps5Mem's ps5/app/ps5wl_donate.c): allocate PS5WL_DONATE_MIB of normal direct memory, then donate it
 * with LKL_RAM_F_KLEAVES before BOOT.  The core maps write-back 2 MiB arena leaves and removes them itself; the
 * recipe's BOOT RAM must not exceed the donation.  Return the RAM after HALT, before releasing the app's extents.
 * Sony's direct-memory DMAP alias is uncached, and old LKL_RAM_F_LEAVES cannot be removed by Sony's pmap_remove.
 * Console process-exit safety milestone F5 gates enabling donation in a shipping session.
 */
#ifndef PS5WL_DONATE_EXTENT_MIB
#define PS5WL_DONATE_EXTENT_MIB 16
#endif

int32_t sceKernelAllocateDirectMemory(int64_t search_start, int64_t search_end, size_t length, size_t alignment, int memory_type, int64_t *physical_start);
int32_t sceKernelReleaseDirectMemory(int64_t start, size_t length);
int32_t sceKernelMapDirectMemory(void **address, size_t length, int protection, int flags, int64_t direct_start, size_t alignment);
int64_t sceKernelGetDirectMemorySize(void);
int32_t sceKernelAvailableDirectMemorySize(int64_t search_start, int64_t search_end, size_t alignment, int64_t *physical_start, size_t *available);
int32_t sceKernelMunmap(void *address, size_t length);

static int sce_alloc(size_t len, size_t align, int64_t *phys) {
	return sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), len, align, PS5WL_DMEM_TYPE_CPU, phys);
}
static int sce_map(void **va, size_t len, int64_t phys, size_t align) {
	return sceKernelMapDirectMemory(va, len, PS5WL_PROT_CPU_RW, 0, phys, align);
}
static int sce_unmap(void *va, size_t len) { return sceKernelMunmap(va, len); }
static int sce_release(int64_t phys, size_t len) { return sceKernelReleaseDirectMemory(phys, len); }
static void donate_log(const char *fmt, ...) {
	char line[512];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	wlr_log(WLR_INFO, "donate: %s", line);
}

static const struct ps5wl_dmem_ops donate_ops = { sce_alloc, sce_map, sce_unmap, sce_release, ps5wl_core_ctl, donate_log };
static struct ps5wl_donation donation;

static int ps5_donate_ram(void *ctx) {
	int rc;

	(void)ctx;
	wlr_log(WLR_INFO, "session: allocating %u MiB donation in %u MiB extents",
			(unsigned)PS5WL_DONATE_MIB, (unsigned)PS5WL_DONATE_EXTENT_MIB);
	rc = ps5wl_donation_alloc(&donate_ops, &donation, PS5WL_DONATE_MIB, PS5WL_DONATE_EXTENT_MIB);
	if (rc < 0) {
		return rc;
	}
	return ps5wl_donation_donate_ex(&donate_ops, &donation, LKL_RAM_F_KLEAVES); /* on failure the library releases all extents */
}

static int ps5_ram_return(void *ctx) {
	int rc;

	(void)ctx;
	rc = ps5wl_donation_return(&donate_ops, &donation);     /* after HALT; -EBUSY while the core still holds the RAM: nothing released then */
	if (rc < 0) {
		return rc;
	}
	return ps5wl_donation_release(&donate_ops, &donation);
}
#endif

static int ps5_boot(void *ctx) {
	(void)ctx;
	wlr_log(WLR_INFO, "session: BOOT begin");
	return ps5wl_session_boot_core();
}

static int ps5_power_button(void *ctx) {
	struct lkl_ctl_bridge_args args;
	int rc;

	(void)ctx;
	memset(&args, 0, sizeof(args));
	args.size = sizeof(args);
	args.action = LKL_BRIDGE_A_INPUT;
	args.input_kind = LKL_INPUT_KEYBOARD;
	args.input_n = 2;
	args.input[0].type = EV_KEY_TYPE;       /* press, then release; the core appends EV_SYN itself */
	args.input[0].code = KEY_POWER_CODE;
	args.input[0].value = 1;
	args.input[1].type = EV_KEY_TYPE;
	args.input[1].code = KEY_POWER_CODE;
	args.input[1].value = 0;
	rc = ps5wl_core_ctl(LKL_CTL_BRIDGE, &args);
	if (rc < 0) {
		wlr_log(WLR_ERROR, "session: power button injection failed: %d (no virtio-input keyboard without a scanout)", rc);
	}
	return rc;
}

static int ps5_guest_state(void *ctx) {
	struct lkl_ctl_state_args args;
	int rc;

	(void)ctx;
	memset(&args, 0, sizeof(args));
	args.size = sizeof(args);
	rc = ps5wl_core_ctl(LKL_CTL_STATE, &args);
	if (rc < 0) {
		return rc;
	}
	switch (args.state) {
	case LKL_STATE_HALTED:
	case LKL_STATE_DEAD:
	case LKL_STATE_SEALED:
		return PS5WL_GUEST_STOPPED;
	default:
		return PS5WL_GUEST_RUNNING;     /* NONE/BOOTING/RUNNING/HALTING: still something to wait for */
	}
}

static int ps5_halt(void *ctx, unsigned timeout_ms) {
	struct lkl_ctl_halt_args args;

	(void)ctx;
	memset(&args, 0, sizeof(args));
	args.size = sizeof(args);
	args.flags = LKL_HALT_F_BOUND_BODY;
	args.timeout_ms = timeout_ms;
	return ps5wl_core_ctl(LKL_CTL_HALT, &args);     /* fine on an already halted or dead core (the core answers, nothing runs) */
}

static int ps5_detach(void *ctx) {
	struct lkl_ctl_detach_args args;
	int rc;

	(void)ctx;
	memset(&args, 0, sizeof(args));
	args.size = sizeof(args);
	rc = ps5wl_core_ctl(LKL_CTL_DETACH, &args);     /* the core hands the loader's clone vector back */
	if (rc < 0) {
		return rc;
	}
	return ml_detach() == 0 ? 0 : -EIO;
}

const struct ps5wl_session_ops *ps5wl_session_ops_default(void) {
	static const struct ps5wl_session_ops ops = {
		.name = "PS5 core (ml_attach + syscall 210)",
		.attach = ps5_attach,
		.boot = ps5_boot,
		.power_button = ps5_power_button,
		.guest_state = ps5_guest_state,
		.halt = ps5_halt,
		.detach = ps5_detach,
#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB > 0
		.donate_ram = ps5_donate_ram,
		.ram_return = ps5_ram_return,
#endif
		/* without -Ddonate_mib the bring-up RAM comes from VM domain 0, which HALT itself returns. */
	};

	return &ops;
}

#endif
