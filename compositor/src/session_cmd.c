/*
 * Host-tier session ops: every op runs a shell command taken from the environment.  This is how the FreeBSD tier owns a guest
 * (each command is typically an lklctl invocation) and how the Quit path is tested end to end with a fake guest.
 *
 *   PS5WL_SESSION_ATTACH_CMD   required   exit 0 = attached
 *   PS5WL_SESSION_BOOT_CMD     required   exit 0 = booted
 *   PS5WL_SESSION_STATE_CMD    required   exit 0 = guest running, 1 = guest stopped, anything else = cannot read
 *   PS5WL_SESSION_HALT_CMD     required   run with PS5WL_HALT_TIMEOUT_MS in its environment; exit 0 = halted
 *   PS5WL_SESSION_DETACH_CMD   required   exit 0 = detached
 *   PS5WL_SESSION_DONATE_CMD, PS5WL_SESSION_POWER_CMD, PS5WL_SESSION_RAM_RETURN_CMD   optional ops
 *
 * Not built for the PS5: dev-guide rule 1 forbids fork there, and system() forks.
 */
#ifndef PS5WL_PS5

#include "session_ops.h"
#include "runtime.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>

static const char *command(const char *name) {
	const char *value = getenv(name);

	return value != NULL && value[0] != '\0' ? value : NULL;
}

/* Exit status of the command, or -errno when it could not run or was killed. */
static int run(const char *name) {
	const char *cmd = command(name);
	int status;

	if (cmd == NULL) {
		return -ENOSYS;
	}
	status = system(cmd);
	if (status < 0) {
		return -errno;
	}
	if (!WIFEXITED(status)) {
		return -EINTR;
	}
	return WEXITSTATUS(status);
}

static int run_ok(const char *name) {
	int rc = run(name);

	return rc == 0 ? 0 : (rc < 0 ? rc : -EIO);
}

static int cmd_attach(void *ctx) { (void)ctx; return run_ok("PS5WL_SESSION_ATTACH_CMD"); }
static int cmd_donate(void *ctx) { (void)ctx; return run_ok("PS5WL_SESSION_DONATE_CMD"); }
static int cmd_boot(void *ctx) {
	(void)ctx;
	ps5wl_runtime_wait_for_log();
	return run_ok("PS5WL_SESSION_BOOT_CMD");
}
static int cmd_power(void *ctx) { (void)ctx; return run_ok("PS5WL_SESSION_POWER_CMD"); }
static int cmd_ram_return(void *ctx) { (void)ctx; return run_ok("PS5WL_SESSION_RAM_RETURN_CMD"); }
static int cmd_detach(void *ctx) { (void)ctx; return run_ok("PS5WL_SESSION_DETACH_CMD"); }

static int cmd_state(void *ctx) {
	int rc;

	(void)ctx;
	rc = run("PS5WL_SESSION_STATE_CMD");
	if (rc == 0) {
		return PS5WL_GUEST_RUNNING;
	}
	if (rc == 1) {
		return PS5WL_GUEST_STOPPED;
	}
	return rc < 0 ? rc : -EIO;
}

static int cmd_halt(void *ctx, unsigned timeout_ms) {
	char value[16];

	(void)ctx;
	snprintf(value, sizeof(value), "%u", timeout_ms);
	setenv("PS5WL_HALT_TIMEOUT_MS", value, 1);
	return run_ok("PS5WL_SESSION_HALT_CMD");
}

const struct ps5wl_session_ops *ps5wl_session_ops_default(void) {
	static struct ps5wl_session_ops ops;

	if (command("PS5WL_SESSION_ATTACH_CMD") == NULL) {
		return NULL;
	}
	if (command("PS5WL_SESSION_BOOT_CMD") == NULL || command("PS5WL_SESSION_STATE_CMD") == NULL ||
			command("PS5WL_SESSION_HALT_CMD") == NULL || command("PS5WL_SESSION_DETACH_CMD") == NULL) {
		fprintf(stderr, "ps5wl: PS5WL_SESSION_ATTACH_CMD is set but BOOT/STATE/HALT/DETACH_CMD are not all set; no session\n");
		return NULL;
	}
	ops.name = "host commands";
	ops.attach = cmd_attach;
	ops.boot = cmd_boot;
	ops.guest_state = cmd_state;
	ops.halt = cmd_halt;
	ops.detach = cmd_detach;
	ops.donate_ram = command("PS5WL_SESSION_DONATE_CMD") != NULL ? cmd_donate : NULL;
	ops.power_button = command("PS5WL_SESSION_POWER_CMD") != NULL ? cmd_power : NULL;
	ops.ram_return = command("PS5WL_SESSION_RAM_RETURN_CMD") != NULL ? cmd_ram_return : NULL;
	return &ops;
}

#endif
