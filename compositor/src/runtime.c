#include "runtime.h"
#include "session.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef PS5WL_DONATE_MIB
#ifdef PS5WL_PS5
#define PS5WL_DONATE_MIB 0
#else
#define PS5WL_DONATE_MIB 5120
#define PS5WL_BOOT_RESERVE_MIB 192
#define PS5WL_DONATE_ADAPTIVE 1
#endif
#endif
#ifndef PS5WL_BOOT_RESERVE_MIB
#define PS5WL_BOOT_RESERVE_MIB 0
#endif
#ifndef PS5WL_DONATE_ADAPTIVE
#define PS5WL_DONATE_ADAPTIVE 0
#endif
#ifndef PS5WL_DONATE_EXTENT_MIB
#define PS5WL_DONATE_EXTENT_MIB 1024
#endif

#ifndef PS5WL_DERIVE_RAM
#define PS5WL_DERIVE_RAM 1
#endif

#define DEFAULTS { \
	.donate_mib = PS5WL_DONATE_MIB, .boot_slack_mib = PS5WL_BOOT_RESERVE_MIB, \
	.adaptive = PS5WL_DONATE_ADAPTIVE, .vram_mib = 4096, .derive_ram = PS5WL_DERIVE_RAM, \
}

/* What of the pool is neither VRAM nor the guest's donation: the frontend itself, VideoOut and the GPU server's large-block heap.  11712 MiB pool - 960 = the 10752 MiB the launcher's former
 * RAM + VRAM slider allowed.  The core's own needs (page tables, task stacks, frame table) come out of the donation: the boot recipe sizes them. */
#ifndef PS5WL_HOST_RESERVE_MIB
#define PS5WL_HOST_RESERVE_MIB 960u
#endif

unsigned ps5wl_guest_ram_gib(uint64_t pool_bytes, unsigned vram_mib) {
	const uint64_t taken = (uint64_t)(vram_mib + PS5WL_HOST_RESERVE_MIB) << 20;
	const uint64_t left = pool_bytes > taken ? (pool_bytes - taken) >> 30 : 0;
	if (left > PS5WL_GUEST_RAM_MAX_GIB)
		return PS5WL_GUEST_RAM_MAX_GIB;
	return left < PS5WL_GUEST_RAM_MIN_GIB ? PS5WL_GUEST_RAM_MIN_GIB : (unsigned)left;
}
unsigned ps5wl_donated_mib, ps5wl_boot_mib;
struct ps5wl_runtime_config ps5wl_runtime = DEFAULTS;

static char *trim(char *text) {
	while (isspace((unsigned char)*text))
		text++;
	char *end = text + strlen(text);
	while (end > text && isspace((unsigned char)end[-1]))
		*--end = '\0';
	return text;
}

static int parse_uint(const char *value, unsigned max, unsigned *out) {
	char *end;
	if (*value < '0' || *value > '9')
		return -EINVAL;
	errno = 0;
	unsigned long n = strtoul(value, &end, 10);
	if (errno || *end || n > max)
		return -EINVAL;
	*out = (unsigned)n;
	return 0;
}

static int parse_path(const char *value, char *path, size_t size) {
	const size_t len = strlen(value);
	if (*value != '/')
		return -EINVAL;
	if (len >= size)
		return -ENAMETOOLONG;
	memcpy(path, value, len + 1);
	return 0;
}

static int parse_setting(struct ps5wl_runtime_config *config, const char *key, const char *value) {
	if (!strcmp(key, "ram.donate_mib")) {
		int rc = parse_uint(value, 16384, &config->donate_mib);
		if (rc || config->donate_mib < 1024 || config->donate_mib % 1024)
			return -EINVAL;
		return PS5WL_DONATE_MIB > 0 && PS5WL_DONATE_EXTENT_MIB == 1024 ? 0 : -EOPNOTSUPP;
	}
	if (!strcmp(key, "ram.boot_slack_mib")) {
		int rc = parse_uint(value, 1024, &config->boot_slack_mib);
		if (rc || (config->boot_slack_mib && config->boot_slack_mib < 4))
			return -EINVAL;
		return PS5WL_DONATE_MIB > 0 ? 0 : -EOPNOTSUPP;
	}
	if (!strcmp(key, "ram.adaptive")) {
		unsigned n;
		int rc = parse_uint(value, 1, &n);
		if (!rc)
			config->adaptive = n != 0;
		return rc;
	}
	if (!strcmp(key, "ram.derive")) {
		unsigned n;
		int rc = parse_uint(value, 1, &n);
		if (!rc)
			config->derive_ram = n != 0;
		return rc;
	}
	if (!strcmp(key, "vram.mib")) {
		int rc = parse_uint(value, 8192, &config->vram_mib);
		return rc || !config->vram_mib ? -EINVAL : 0;
	}
	if (!strcmp(key, "sock.dir"))
		return parse_path(value, config->socket_dir, sizeof(config->socket_dir));
	if (!strcmp(key, "result.path"))
		return parse_path(value, config->result_path, sizeof(config->result_path));
	return 0; /* keys owned by the BOOT recipe */
}

static int load_file(struct ps5wl_runtime_config *config, const char *path, char *error, size_t error_size) {
	FILE *fp = fopen(path, "r");
	if (!fp) {
		int rc = -errno;
		snprintf(error, error_size, "could not open %s", path);
		return rc;
	}
	char line[PATH_MAX + 64];
	unsigned row = 0;
	int rc = 0;
	while (fgets(line, sizeof(line), fp)) {
		row++;
		if (!strchr(line, '\n') && !feof(fp)) {
			/* BOOT parses disk.N from the same file, up to 128 KiB total.
			 * Its striped part list can exceed PATH_MAX on the PS5. */
			char *head = trim(line);
			if (strncmp(head, "disk.", 5) || !strchr(head, '=')) {
				rc = -E2BIG;
				break;
			}
			size_t length = strlen(line);
			do {
				if (!fgets(line, sizeof(line), fp)) {
					if (ferror(fp))
						rc = -EIO;
					break;
				}
				length += strlen(line);
				if (length >= 131072) {
					rc = -E2BIG;
					break;
				}
			} while (!strchr(line, '\n') && !feof(fp));
			if (rc)
				break;
			continue;
		}
		char *key = trim(line);
		if (*key == '\0' || *key == '#')
			continue;
		char *value = strchr(key, '=');
		if (!value) {
			rc = -EINVAL;
			break;
		}
		*value++ = '\0';
		rc = parse_setting(config, trim(key), trim(value));
		if (rc)
			break;
	}
	if (ferror(fp) && !rc)
		rc = -EIO;
	if (rc)
		snprintf(error, error_size, "invalid session config %s at line %u", path, row);
	fclose(fp);
	return rc;
}

int ps5wl_runtime_load(char *error, size_t error_size) {
	struct ps5wl_runtime_config config = DEFAULTS;
	const char *path = getenv("PS5WL_SESSION_CONFIG");
	int rc;
	if (path && *path) {
		rc = load_file(&config, path, error, error_size);
		if (rc)
			return rc;
	}
	if ((config.boot_slack_mib && config.boot_slack_mib + 16 >= config.donate_mib) ||
			(config.adaptive && (PS5WL_DONATE_EXTENT_MIB != 1024 || config.donate_mib < 2048 ||
			config.donate_mib > 12288 || config.boot_slack_mib < 192))) {
		snprintf(error, error_size, "incompatible donation target, BOOT slack or adaptive mode");
		return -EINVAL;
	}
	const char *dir = getenv("PS5WL_RUNTIME_DIR");
	if (dir && *dir) {
		rc = parse_path(dir, config.socket_dir, sizeof(config.socket_dir));
		if (rc) {
			snprintf(error, error_size, "invalid PS5WL_RUNTIME_DIR");
			return rc;
		}
	}
	/* The render endpoint is the longest name appended to this base. */
	if (strlen(config.socket_dir) + sizeof("/ps5wl-gpu-lkl") > sizeof(((struct sockaddr_un *)0)->sun_path)) {
		snprintf(error, error_size, "socket directory too long for AF_UNIX");
		return -ENAMETOOLONG;
	}
	const char *wait = getenv("PS5WL_LOG_WAIT_MS");
	if (wait && *wait && parse_uint(wait, INT_MAX, &config.log_wait_ms)) {
		snprintf(error, error_size, "invalid PS5WL_LOG_WAIT_MS");
		return -EINVAL;
	}
	ps5wl_runtime = config;
	return 0;
}

unsigned ps5wl_radv_vram_mib(void) {
	/* RADV splits the override 2:1 on this APU; round up for odd MiB. */
	return (3 * ps5wl_runtime.vram_mib + 1) / 2;
}

void ps5wl_runtime_wait_for_log(void) {
	if (!ps5wl_runtime.log_wait_ms)
		return;
	const unsigned ms = ps5wl_runtime.log_wait_ms;
	struct timespec wait = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
	while (nanosleep(&wait, &wait) < 0 && errno == EINTR) {}
}

static int write_json_string(FILE *fp, const char *text) {
	if (fputc('"', fp) == EOF)
		return -1;
	for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
		if (*p < 0x20) {
			if (fprintf(fp, "\\u%04x", (unsigned)*p) < 0)
				return -1;
		} else {
			if ((*p == '\\' || *p == '"') && fputc('\\', fp) == EOF)
				return -1;
			if (fputc(*p, fp) == EOF)
				return -1;
		}
	}
	return fputc('"', fp) == EOF ? -1 : 0;
}

int ps5wl_runtime_write_result(const struct ps5wl_session_result *result,
		unsigned donated_mib, unsigned boot_mib) {
	const char *path = ps5wl_runtime.result_path;
	if (!*path)
		return 0;
	/* The manager can read either the previous result or this complete one. */
	char temporary[PATH_MAX + sizeof(".XXXXXX")];
	snprintf(temporary, sizeof(temporary), "%s.XXXXXX", path);
	int fd = mkstemp(temporary);
	if (fd < 0)
		return -errno;
	FILE *fp = fdopen(fd, "w");
	int rc = 0;
	if (!fp) {
		rc = -errno;
		close(fd);
	} else {
		int boot_errno = 0;
		const char *boot_error = "";
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
		boot_errno = ps5wl_boot_errno;
		if (boot_errno)
			boot_error = ps5wl_boot_error;
#endif
		if (fprintf(fp, "{\"last_session\":{\"clean\":%s,\"halt_errno\":%d,\"reason\":\"%s\","
				"\"donated_mib\":%u,\"boot_mib\":%u,\"vram_mib\":%u,\"override_vram_size_mib\":%u,"
				"\"boot_errno\":%d,\"boot_error\":",
				result->clean ? "true" : "false", result->halt_errno, result->reason,
				donated_mib, boot_mib, ps5wl_runtime.vram_mib, ps5wl_radv_vram_mib(), boot_errno) < 0 ||
				write_json_string(fp, boot_error) < 0 || fputs("}}\n", fp) == EOF)
			rc = -errno;
		if (fclose(fp) < 0 && !rc)
			rc = -errno;
		if (!rc && rename(temporary, path) < 0)
			rc = -errno;
	}
	if (rc)
		unlink(temporary);
	return rc;
}
