#include "../src/runtime.h"
#include "../src/session.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void config_write(const char *path, const char *text) {
	FILE *fp = fopen(path, "w");
	assert(fp && fputs(text, fp) >= 0 && fclose(fp) == 0);
}

static void striped_config_write(const char *path, unsigned parts) {
	FILE *fp = fopen(path, "w");
	assert(fp);
	assert(fprintf(fp, "disk.2=%llu/65536@",
		(unsigned long long)parts * 8ull * 1024 * 1024 * 1024) > 0);
	for (unsigned i = 0; i < parts; i++)
		assert(fprintf(fp, "%s/data/inneros/disks/bazzite/root/set-0/part-%u.img",
			i ? "|" : "", i) > 0);
	assert(ftell(fp) > (parts == 30 ? 1088 : 4160));
	assert(fputs(":stripe1\nresult.path=/data/r.json\n", fp) >= 0);
	assert(fclose(fp) == 0);
}

int main(void) {
	unsetenv("PS5WL_SESSION_CONFIG");
	unsetenv("PS5WL_RUNTIME_DIR");
	unsetenv("PS5WL_LOG_WAIT_MS");
	char error[256];
	assert(ps5wl_runtime_load(error, sizeof(error)) == 0);
	/* The heap is PS5WL_HOST_HEAP_MIB in all; flexible memory gives what it can (in 2 MiB units, at most 768 MiB) and direct memory holds the rest. */
	const uint64_t mib = UINT64_C(1) << 20;
	assert(PS5WL_HOST_HEAP_MIB == 1024 && PS5WL_HOST_FIXED_MIB == 112 + 112 + 64);
	assert(ps5wl_heap_direct_mib(768 * mib) == 256 && ps5wl_heap_direct_mib(769 * mib) == 256 && ps5wl_heap_direct_mib(768 * mib - 1) == 258);
	assert(PS5WL_HOST_HEAP_FLEXIBLE_MIB == 768 && ps5wl_heap_direct_mib(0) == 1024 && ps5wl_heap_direct_mib(1024 * mib) == 256 && ps5wl_heap_direct_mib(4096 * mib) == 256);
	/* The donation is what is free less the host's share, in 2 MiB units, and no more than the largest free run: with flexible memory giving 768 MiB the console's
	 * free 11712 MiB pool gives 11168 MiB, with no direct part 11424 MiB; a pool that cannot leave the host its share gives 0. */
	const uint64_t host = (uint64_t)(PS5WL_HOST_FIXED_MIB + 256) << 20;
	assert(ps5wl_donation_mib(11712 * mib, 11712 * mib, 256) == 11168 && ps5wl_donation_mib(11712 * mib, 11712 * mib, 0) == 11424);
	assert(ps5wl_donation_mib(host + 2049 * mib, 8192 * mib, 256) == 2048 && ps5wl_donation_mib(host + 2048 * mib - 1, 8192 * mib, 256) == 2046);
	assert(ps5wl_donation_mib(11712 * mib, 7681 * mib, 256) == 7680);   /* the run is the limit, in 2 MiB units */
	assert(ps5wl_donation_mib(host, 8192 * mib, 256) == 0 && ps5wl_donation_mib(0, 0, 0) == 0);
	/* The heap holds what is free beyond the compositor and the slack, never less than its direct part, in whole 2 MiB units. */
	assert(ps5wl_host_heap_bytes(400 * mib, 256) == 256 * mib);
	assert(ps5wl_host_heap_bytes(1500 * mib, 256) == (1500 - 112 - 64) * mib);
	assert(ps5wl_host_heap_bytes(1500 * mib + 3 * mib, 256) == (1500 - 112 - 64 + 2) * mib);
	assert(ps5wl_host_heap_bytes(0, 256) == 256 * mib && ps5wl_host_heap_bytes(0, 0) == 0);
	assert(!ps5wl_runtime.result_path[0] && !ps5wl_runtime.socket_dir[0] && !ps5wl_runtime.log_wait_ms);

	char file[] = "/tmp/ps5wl-session-XXXXXX";
	int fd = mkstemp(file);
	assert(fd >= 0 && close(fd) == 0);
	assert(setenv("PS5WL_SESSION_CONFIG", file, 1) == 0);
	config_write(file, "# core + compositor\r\n\n disk.0=/data/install.img:ro\n"
		"ram.donate_mib = 3072\nram.boot_slack_mib = 128\nram.adaptive=0\n"
		"vram.mib=3073\nsock.dir=/data/inneros/run/sock\nresult.path=/data/inneros/run/result.json");
	assert(ps5wl_runtime_load(error, sizeof(error)) == 0);
	assert(strcmp(ps5wl_runtime.socket_dir, "/data/inneros/run/sock") == 0);
	assert(strcmp(ps5wl_runtime.result_path, "/data/inneros/run/result.json") == 0);

	assert(setenv("PS5WL_RUNTIME_DIR", "/system_tmp/inneros", 1) == 0);
	assert(setenv("PS5WL_LOG_WAIT_MS", "17", 1) == 0);
	assert(ps5wl_runtime_load(error, sizeof(error)) == 0);
	assert(strcmp(ps5wl_runtime.socket_dir, "/system_tmp/inneros") == 0 && ps5wl_runtime.log_wait_ms == 17);
	assert(setenv("PS5WL_LOG_WAIT_MS", "17ms", 1) == 0);
	assert(ps5wl_runtime_load(error, sizeof(error)) == -EINVAL);
	assert(ps5wl_runtime.log_wait_ms == 17);
	unsetenv("PS5WL_LOG_WAIT_MS");
	unsetenv("PS5WL_RUNTIME_DIR");

	const char *bad[] = {
		"sock.dir=relative\n", "result.path=relative\n", "sock.dir\n",
	};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		config_write(file, bad[i]);
		assert(ps5wl_runtime_load(error, sizeof(error)) == -EINVAL);
		assert(strcmp(ps5wl_runtime.result_path, "/data/inneros/run/result.json") == 0);
	}
	/* Configs written before the split was removed still load: their memory keys are ignored. */
	config_write(file, "ram.donate_mib=3000\nram.boot_slack_mib=3\nram.adaptive=2\nram.derive=1\nvram.mib=0\nresult.path=/data/old.json\n");
	assert(ps5wl_runtime_load(error, sizeof(error)) == 0 && strcmp(ps5wl_runtime.result_path, "/data/old.json") == 0);
	/* The 240 GiB install uses 30 paths: on PS5 PATH_MAX+64 is only 1088.
	 * Larger sets must also work when their line exceeds Linux's 4160. */
	striped_config_write(file, 30);
	assert(ps5wl_runtime_load(error, sizeof(error)) == 0 && strcmp(ps5wl_runtime.result_path, "/data/r.json") == 0);
	config_write(file, "\n");
	assert(ps5wl_runtime_load(error, sizeof(error)) == 0 && !ps5wl_runtime.result_path[0]);
	striped_config_write(file, 90);
	assert(ps5wl_runtime_load(error, sizeof(error)) == 0 && strcmp(ps5wl_runtime.result_path, "/data/r.json") == 0);
	/* The booted guest is announced in the result file, and the session's result replaces that. */
	char result_path[] = "/tmp/ps5wl-result-XXXXXX", line[64 + PATH_MAX], text[256];
	fd = mkstemp(result_path);
	assert(fd >= 0 && close(fd) == 0);
	snprintf(line, sizeof(line), "result.path=%s\n", result_path);
	config_write(file, line);
	assert(ps5wl_runtime_load(error, sizeof(error)) == 0 && ps5wl_runtime_write_ready() == 0);
	FILE *fp = fopen(result_path, "r");
	assert(fp && fgets(text, sizeof(text), fp) && strcmp(text, "{\"ready\":true}\n") == 0 && fclose(fp) == 0);
	const struct ps5wl_session_result result = { .reason = "shutdown", .clean = true };
	assert(ps5wl_runtime_write_result(&result, 1, 2) == 0);
	fp = fopen(result_path, "r");
	assert(fp && fgets(text, sizeof(text), fp) && strstr(text, "{\"last_session\":{\"clean\":true") == text && !strstr(text, "ready") && fclose(fp) == 0);
	assert(unlink(result_path) == 0);
	config_write(file, "sock.dir=/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\n");
	assert(ps5wl_runtime_load(error, sizeof(error)) == -ENAMETOOLONG);
	assert(unlink(file) == 0);
	assert(ps5wl_runtime_load(error, sizeof(error)) == -ENOENT);
	return 0;
}
