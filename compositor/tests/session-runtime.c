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
	assert(fputs(":stripe1\nram.donate_mib=4096\n", fp) >= 0);
	assert(fclose(fp) == 0);
}

int main(void) {
	unsetenv("PS5WL_SESSION_CONFIG");
	unsetenv("PS5WL_RUNTIME_DIR");
	unsetenv("PS5WL_LOG_WAIT_MS");
	char error[256];
	assert(ps5wl_runtime_load(error, sizeof(error)) == 0);
	assert(ps5wl_runtime.donate_mib == 5120 && ps5wl_runtime.boot_slack_mib == 192);
	assert(ps5wl_runtime.adaptive && ps5wl_runtime.vram_mib == 4096 && ps5wl_radv_vram_mib() == 6144);
	/* Guest RAM follows the VRAM setting: the console's 11712 MiB pool, 2 GiB of VRAM and the host reserve leave 8 GiB; a large VRAM setting never takes away what was configured. */
	assert(ps5wl_guest_ram_gib(UINT64_C(12280922112), 2048, 3072) == 8);
	assert(ps5wl_guest_ram_gib(UINT64_C(12280922112), 7680, 3072) == 3);
	assert(ps5wl_guest_ram_gib(UINT64_C(12280922112), 8192, 5120) == 5);
	assert(ps5wl_guest_ram_gib(0, 2048, 4096) == 4);
	assert(ps5wl_runtime.derive_ram && !ps5wl_runtime.result_path[0] && !ps5wl_runtime.socket_dir[0] && !ps5wl_runtime.log_wait_ms);

	char file[] = "/tmp/ps5wl-session-XXXXXX";
	int fd = mkstemp(file);
	assert(fd >= 0 && close(fd) == 0);
	assert(setenv("PS5WL_SESSION_CONFIG", file, 1) == 0);
	config_write(file, "# core + compositor\r\n\n disk.0=/data/install.img:ro\n"
		"ram.donate_mib = 3072\nram.boot_slack_mib = 128\nram.adaptive=0\n"
		"vram.mib=3073\nsock.dir=/data/inneros/run/sock\nresult.path=/data/inneros/run/result.json");
	assert(ps5wl_runtime_load(error, sizeof(error)) == 0);
	assert(ps5wl_runtime.donate_mib == 3072 && ps5wl_runtime.boot_slack_mib == 128 && !ps5wl_runtime.adaptive);
	assert(ps5wl_runtime.vram_mib == 3073 && ps5wl_radv_vram_mib() == 4610);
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
		"ram.donate_mib=3000\n", "ram.donate_mib=1024\n", "ram.boot_slack_mib=3\n",
		"ram.adaptive=2\n", "vram.mib=0\n", "vram.mib=9999999999999999999\n",
		"sock.dir=relative\n", "result.path=relative\n", "vram.mib\n",
	};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		config_write(file, bad[i]);
		assert(ps5wl_runtime_load(error, sizeof(error)) == -EINVAL);
		assert(ps5wl_runtime.donate_mib == 3072);
	}
	/* The 240 GiB install uses 30 paths: on PS5 PATH_MAX+64 is only 1088.
	 * Larger sets must also work when their line exceeds Linux's 4160. */
	striped_config_write(file, 30);
	assert(ps5wl_runtime_load(error, sizeof(error)) == 0 && ps5wl_runtime.donate_mib == 4096);
	striped_config_write(file, 90);
	assert(ps5wl_runtime_load(error, sizeof(error)) == 0 && ps5wl_runtime.donate_mib == 4096);
	config_write(file, "sock.dir=/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\n");
	assert(ps5wl_runtime_load(error, sizeof(error)) == -ENAMETOOLONG);
	assert(unlink(file) == 0);
	assert(ps5wl_runtime_load(error, sizeof(error)) == -ENOENT);
	return 0;
}
