REPO := $(abspath ..)
PAYLOAD ?= $(REPO)/build/ps5/compositor/ps5wl
DEMO ?= $(REPO)/build/ps5/clients/ps5wl-demo.elf
VULKAN_LIBRARY ?= $(REPO)/build/ps5/sysroot/lib/libvulkan.so.1
EGL_LIBRARY ?= $(REPO)/build/ps5/sysroot/lib/libEGL.so.1.0.0
GL_LIBRARY ?= $(REPO)/build/ps5/sysroot/lib/libGL.so.1.2.0
GALLIUM_LIBRARY ?= $(REPO)/build/ps5/sysroot/lib/libgallium-26.2.0.so
DIAGNOSTIC_SECONDS ?= 75
DIAGNOSTIC_VULKAN ?=
export PS5WL_DATA_ROOT ?= /data/ps5wl
PS5WL_LIB_DIR := $(if $(filter /data/ps5wl,$(PS5WL_DATA_ROOT)),$(PS5WL_DATA_ROOT),$(PS5WL_DATA_ROOT)/lib)
DESKTOP_SESSION ?= 0
GPU_VIRGL ?= 1
GPU_HOST3D ?= 1
GPU_TEST_ROOT ?= 1
GPU_TEST_ROOT_IMAGE ?= /data/lkl/gputest3-root.img
GPU_LOG_VERBOSE ?= 0
GPU_SUBMIT_PC_PROFILE ?= 0
GPU_PHASE_HIST ?= 0
GPU_DRAW_SECTIONS ?= 0
GPU_LOG_FWD ?= 0
GPU_RADV_DEBUG ?=
GPU_CAPTURE ?= 0
ZC_TRACE ?= 0
DISPLAY_PIPE ?= 0
ALLOC_CENSUS ?= 0
MESA_CACHE_STATS ?= 0
POWER_TRACE ?= 0
FLIP_TIMING ?= 0
IDLE_FLIP_LEAD_US ?= 4000
INPUT_CORRELATION ?= $(GPU_TEST_ROOT)
PROFILE_BENCH_ROOT ?= 0
SCRIPTED_INPUT ?= 1
INSTALL_STARTUP_TRACE ?= 0
PROFILE_BENCH_IMAGE ?= /data/lkl/bench-root.img
PROFILE_BENCH_UNDERLYING ?= 0
.PHONY: all clean FORCE
all: ps5wl-install.elf ps5wl-uninstall.elf ps5wl-launch-test.elf ps5wl-launch-input.elf ps5wl-launch-state.elf ps5wl-close.elf ps5wl-launch-probe.elf
ifeq ($(PS5WL_BUILD_ENV),1)
CC := $(REPO)/cross/bin/prospero-clang
override LDFLAGS += -Wl,--build-id=md5
CPPFLAGS += -I$(REPO)/common/ps5log -Ivendor
CPPFLAGS += -DPS5WL_DATA_ROOT='"$(PS5WL_DATA_ROOT)"' -DPS5WL_LIB_DIR='"$(PS5WL_LIB_DIR)"'
CFLAGS ?= -O2 -DNDEBUG
CFLAGS += -Wall -Wextra -pthread -ffile-prefix-map=$(REPO)=.
LDLIBS += -pthread -lkernel_sys -lSceSystemService -lSceUserService -lSceAppInstUtil
LOADER_SOURCES := hbldr.c fs.c vendor/elfldr.c vendor/pt.c $(REPO)/common/ps5log/ps5log.c
SOURCES := main.c $(LOADER_SOURCES)
ps5wl-launch-probe.elf: probe.c $(REPO)/common/ps5log/ps5log.c app.h Makefile $(CC)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) $(filter %.c,$^) $(LDLIBS) -o $@
ps5wl-close.elf: close.c $(REPO)/common/ps5log/ps5log.c app.h Makefile $(CC)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) $(filter %.c,$^) $(LDLIBS) -o $@
payload.elf: $(PAYLOAD) FORCE
	cp $(PAYLOAD) $@
diagnostic.elf: $(DIAGNOSTIC) FORCE
	cp "$(DIAGNOSTIC)" $@
ifneq ($(strip $(DIAGNOSTIC_VULKAN)),)
DIAGNOSTIC_ASSETS := diagnostic-vulkan.so
DIAGNOSTIC_CPPFLAGS = -DPS5WL_DIAGNOSTIC_VULKAN_SHA256=\"$$(sha256sum diagnostic-vulkan.so | cut -d' ' -f1)\"
diagnostic-vulkan.so: $(DIAGNOSTIC_VULKAN) FORCE
	cp "$(DIAGNOSTIC_VULKAN)" $@
endif
ps5wl-launch-diag.elf: diagnostic.c $(LOADER_SOURCES) hbldr.h fs.h diagnostic.elf $(DIAGNOSTIC_ASSETS) Makefile $(CC)
	$(CC) $(CPPFLAGS) -DPS5WL_DIAGNOSTIC_SECONDS=$(DIAGNOSTIC_SECONDS) $(DIAGNOSTIC_CPPFLAGS) $(CFLAGS) $(LDFLAGS) $(filter %.c,$^) $(LDLIBS) -o $@
demo.elf: $(DEMO) FORCE
	cp $(DEMO) $@
vulkan.so: $(VULKAN_LIBRARY) FORCE
	cp "$(VULKAN_LIBRARY)" $@
egl.so: $(EGL_LIBRARY) FORCE
	cp "$(EGL_LIBRARY)" $@
gl.so: $(GL_LIBRARY) FORCE
	cp "$(GL_LIBRARY)" $@
gallium.so: $(GALLIUM_LIBRARY) FORCE
	cp "$(GALLIUM_LIBRARY)" $@
ps5wl-launch-test.elf: trigger.c $(REPO)/common/ps5log/ps5log.c Makefile $(CC)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) $(filter %.c,$^) $(LDLIBS) -o $@
ps5wl-launch-input.elf: trigger.c $(REPO)/common/ps5log/ps5log.c Makefile $(CC)
	$(CC) $(CPPFLAGS) -DPS5WL_SCRIPT_TRIGGER=1 $(CFLAGS) $(LDFLAGS) $(filter %.c,$^) $(LDLIBS) -o $@
ps5wl-launch-state.elf: state.c $(REPO)/common/ps5log/ps5log.c Makefile $(CC)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) $(filter %.c,$^) $(LDLIBS) -o $@
icon0.png: icon.py
	python3 $< $@
ps5wl-install.elf: $(SOURCES) hbldr.h fs.h payload.elf demo.elf vulkan.so egl.so gl.so gallium.so icon0.png Makefile $(REPO)/launcher/toolchain.py $(CC)
	@case '$(GPU_HOST3D)' in 0|1) ;; *) echo 'GPU_HOST3D must be 0 or 1' >&2; exit 2;; esac
	@case '$(GPU_SUBMIT_PC_PROFILE)' in 0|1) ;; *) echo 'GPU_SUBMIT_PC_PROFILE must be 0 or 1' >&2; exit 2;; esac
	@case '$(GPU_PHASE_HIST)' in 0|1) ;; *) echo 'GPU_PHASE_HIST must be 0 or 1' >&2; exit 2;; esac
	@case '$(GPU_DRAW_SECTIONS)' in 0|1) ;; *) echo 'GPU_DRAW_SECTIONS must be 0 or 1' >&2; exit 2;; esac
	@case '$(GPU_LOG_FWD)' in 0|1) ;; *) echo 'GPU_LOG_FWD must be 0 or 1' >&2; exit 2;; esac
	@case '$(GPU_CAPTURE)' in 0|1) ;; *) echo 'GPU_CAPTURE must be 0 or 1' >&2; exit 2;; esac
	python3 $(REPO)/gpu-server/build.py ps5 --verify $(if $(filter 1,$(GPU_HOST3D)),--host3d,) $(if $(filter 1,$(GPU_SUBMIT_PC_PROFILE)),--submit-pc-profile,) $(if $(filter 1,$(GPU_PHASE_HIST)),--phase-hist,) $(if $(filter 1,$(GPU_DRAW_SECTIONS)),--draw-sections,) $(if $(filter 1,$(GPU_LOG_FWD)),--log-fwd,) $(if $(filter 1,$(GPU_CAPTURE)),--capture,)
	@test -r "$(PAYLOAD).gpud-archive-sha256" || { echo "Missing payload GPUD archive seal: $(PAYLOAD).gpud-archive-sha256; rebuild compositor" >&2; exit 1; }
	sha256sum -c "$(PAYLOAD).gpud-archive-sha256"
	python3 $(REPO)/launcher/toolchain.py --output $@.toolchain.json
	$(CC) $(CPPFLAGS) -DPS5WL_DESKTOP_SESSION=$(DESKTOP_SESSION) -DPS5WL_SCRIPTED_INPUT=$(SCRIPTED_INPUT) -DPS5WL_INSTALL_STARTUP_TRACE=$(INSTALL_STARTUP_TRACE) -DPS5WL_GPU_VIRGL=$(GPU_VIRGL) -DPS5WL_GPU_LOG_VERBOSE=$(GPU_LOG_VERBOSE) -DPS5WL_GPU_TEST_ROOT=$(GPU_TEST_ROOT) -DPS5WL_GPU_TEST_ROOT_IMAGE=\"$(GPU_TEST_ROOT_IMAGE)\" -DPS5WL_PROFILE_BENCH_ROOT=$(PROFILE_BENCH_ROOT) -DPS5WL_PROFILE_BENCH_IMAGE=\"$(PROFILE_BENCH_IMAGE)\" -DPS5WL_PROFILE_BENCH_UNDERLYING=$(PROFILE_BENCH_UNDERLYING) $(CFLAGS) $(LDFLAGS) $(SOURCES) $(LDLIBS) -o $@
	cp $(REPO)/build/ps5/sysroot/lib/libps5wl-gpud.a.source-receipt.json $@.gpud-source-receipt.json
	sha256sum $@ $@.gpud-source-receipt.json $@.toolchain.json >$@.sha256
ps5wl-uninstall.elf: $(SOURCES) hbldr.h fs.h Makefile $(CC)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -DUNINSTALL $(SOURCES) $(LDLIBS) -o $@
else
ps5wl-install.elf ps5wl-uninstall.elf: FORCE
	$(REPO)/env/run $(MAKE) -C $(CURDIR) all PAYLOAD=$(PAYLOAD) DEMO=$(DEMO) VULKAN_LIBRARY=$(VULKAN_LIBRARY) EGL_LIBRARY=$(EGL_LIBRARY) GL_LIBRARY=$(GL_LIBRARY) GALLIUM_LIBRARY=$(GALLIUM_LIBRARY) SCRIPTED_INPUT=$(SCRIPTED_INPUT) INSTALL_STARTUP_TRACE=$(INSTALL_STARTUP_TRACE) DESKTOP_SESSION=$(DESKTOP_SESSION) GPU_VIRGL=$(GPU_VIRGL) GPU_HOST3D=$(GPU_HOST3D) GPU_LOG_VERBOSE=$(GPU_LOG_VERBOSE) GPU_SUBMIT_PC_PROFILE=$(GPU_SUBMIT_PC_PROFILE) GPU_PHASE_HIST=$(GPU_PHASE_HIST) GPU_DRAW_SECTIONS=$(GPU_DRAW_SECTIONS) GPU_LOG_FWD=$(GPU_LOG_FWD) GPU_CAPTURE=$(GPU_CAPTURE) ZC_TRACE=$(ZC_TRACE) DISPLAY_PIPE=$(DISPLAY_PIPE) GPU_RADV_DEBUG='$(GPU_RADV_DEBUG)' GPU_TEST_ROOT=$(GPU_TEST_ROOT) GPU_TEST_ROOT_IMAGE=$(GPU_TEST_ROOT_IMAGE) INPUT_CORRELATION=$(INPUT_CORRELATION) PROFILE_BENCH_ROOT=$(PROFILE_BENCH_ROOT) PROFILE_BENCH_IMAGE=$(PROFILE_BENCH_IMAGE) PROFILE_BENCH_UNDERLYING=$(PROFILE_BENCH_UNDERLYING)

# Explicit desktop profile: unlike the plain installer target, this compiles
# the session payload with matched donation/BOOT sizes before packaging it.
# The PS5 host RADV, Zink, virgl staging and Venus share the direct-memory
# pool with guest RAM. Keep a 192 MiB core page-table reserve inside the guest
# donation and leave roughly 4 GiB of direct memory for host GPU allocations.
# Override BOTH sizes for a deliberate alternative desktop RAM profile.
DESKTOP_DONATE_MIB ?= 5120
DESKTOP_BOOT_MIB ?= 4928
DESKTOP_ADAPTIVE ?= 1
.PHONY: ps5wl-install-desktop.elf
ps5wl-install-desktop.elf:
	@set -eu; donate='$(DESKTOP_DONATE_MIB)'; boot='$(DESKTOP_BOOT_MIB)'; \
	case "$$donate:$$boot" in *[!0-9:]*|:*|*:) echo "desktop RAM sizes must be positive integer MiB" >&2; exit 2;; esac; \
	if [ "$$donate" -lt 1024 ] || [ "$$donate" -gt 16384 ] || [ $$((donate % 1024)) -ne 0 ] || \
	   [ "$$boot" -lt 16 ] || [ "$$boot" -gt "$$donate" ]; then \
		echo "desktop RAM: require 1..16 whole GiB donated and BOOT between 16 MiB and donation" >&2; exit 2; \
	fi; \
	reserve=$$((donate - boot)); \
	if [ "$$reserve" -ne 0 ] && { [ "$$reserve" -lt 4 ] || [ "$$reserve" -gt 1024 ]; }; then \
		echo "desktop RAM: donation minus BOOT must be 0 or 4..1024 MiB (L0 reserve)" >&2; exit 2; \
	fi; \
	if [ '$(DESKTOP_ADAPTIVE)' != 0 ] && [ '$(DESKTOP_ADAPTIVE)' != 1 ]; then \
		echo "desktop adaptive donor must be 0 or 1" >&2; exit 2; \
	fi; \
	if [ '$(DESKTOP_ADAPTIVE)' = 1 ] && { [ "$$donate" -lt 2048 ] || [ "$$donate" -gt 12288 ] || [ "$$reserve" -lt 192 ]; }; then \
		echo "desktop adaptive donor needs 2..12 GiB target and at least 192 MiB reserved" >&2; exit 2; \
	fi; \
	echo "desktop RAM: donate $$donate MiB as 1 GiB extents, BOOT $$boot MiB, reserve $$reserve MiB"; \
	PS5WL_RADV_DEBUG='$(GPU_RADV_DEBUG)' PS5WL_ZC_TRACE=$$( [ '$(ZC_TRACE)' = 1 ] && echo true || echo false ) PS5WL_DISPLAY_PIPE=$$( [ '$(DISPLAY_PIPE)' = 1 ] && echo true || echo false ) PS5WL_ALLOC_CENSUS=$$( [ '$(ALLOC_CENSUS)' = 1 ] && echo true || echo false ) PS5WL_LOG_VERBOSE=$$( [ '$(GPU_LOG_VERBOSE)' = 1 ] && echo true || echo false ) PS5WL_MESA_CACHE_STATS=$$( [ '$(MESA_CACHE_STATS)' = 1 ] && echo true || echo false ) PS5WL_POWER_TRACE=$$( [ '$(POWER_TRACE)' = 1 ] && echo true || echo false ) PS5WL_FLIP_TIMING=$$( [ '$(FLIP_TIMING)' = 1 ] && echo true || echo false ) PS5WL_IDLE_FLIP_LEAD_US=$(IDLE_FLIP_LEAD_US) PS5WL_INPUT_CORRELATION=$$( [ '$(INPUT_CORRELATION)' = 1 ] && echo true || echo false ) PS5WL_GPUD_HOST3D=$(GPU_HOST3D) PS5WL_GPUD_SUBMIT_PC_PROFILE=$(GPU_SUBMIT_PC_PROFILE) PS5WL_GPUD_PHASE_HIST=$(GPU_PHASE_HIST) PS5WL_GPUD_DRAW_SECTIONS=$(GPU_DRAW_SECTIONS) PS5WL_GPUD_LOG_FWD=$(GPU_LOG_FWD) PS5WL_GPUD_CAPTURE=$(GPU_CAPTURE) PS5WL_SESSION=true PS5WL_DONATE_MIB=$$donate PS5WL_DONATE_EXTENT_MIB=1024 PS5WL_BOOT_RESERVE_MIB=$$reserve PS5WL_DONATE_ADAPTIVE=$$( [ '$(DESKTOP_ADAPTIVE)' = 1 ] && echo true || echo false ) $(REPO)/compositor/build.sh ps5; \
	$(REPO)/env/run $(MAKE) -C $(CURDIR) ps5wl-install.elf DESKTOP_SESSION=1 SCRIPTED_INPUT=$(SCRIPTED_INPUT) INSTALL_STARTUP_TRACE=$(INSTALL_STARTUP_TRACE) GPU_VIRGL=$(GPU_VIRGL) GPU_HOST3D=$(GPU_HOST3D) GPU_LOG_VERBOSE=$(GPU_LOG_VERBOSE) GPU_SUBMIT_PC_PROFILE=$(GPU_SUBMIT_PC_PROFILE) GPU_PHASE_HIST=$(GPU_PHASE_HIST) GPU_DRAW_SECTIONS=$(GPU_DRAW_SECTIONS) GPU_LOG_FWD=$(GPU_LOG_FWD) GPU_CAPTURE=$(GPU_CAPTURE) ZC_TRACE=$(ZC_TRACE) DISPLAY_PIPE=$(DISPLAY_PIPE) GPU_RADV_DEBUG='$(GPU_RADV_DEBUG)' GPU_TEST_ROOT=$(GPU_TEST_ROOT) GPU_TEST_ROOT_IMAGE=$(GPU_TEST_ROOT_IMAGE) INPUT_CORRELATION=$(INPUT_CORRELATION) DEMO=$(DEMO) VULKAN_LIBRARY=$(VULKAN_LIBRARY) EGL_LIBRARY=$(EGL_LIBRARY) GL_LIBRARY=$(GL_LIBRARY) GALLIUM_LIBRARY=$(GALLIUM_LIBRARY) PAYLOAD=$(REPO)/build/ps5/compositor-session/ps5wl; \
	cp ps5wl-install.elf $@
	@# The sub-make runs in the container, where only explicit arguments arrive: refuse an installer that embeds other files than requested.
	@for pair in 'payload.elf $(REPO)/build/ps5/compositor-session/ps5wl' 'demo.elf $(DEMO)' 'vulkan.so $(VULKAN_LIBRARY)' 'egl.so $(EGL_LIBRARY)' \
		'gl.so $(GL_LIBRARY)' 'gallium.so $(GALLIUM_LIBRARY)'; do set -- $$pair; \
		cmp -s "$$1" "$$2" || { echo "$@: embedded $$1 differs from requested $$2" >&2; rm -f $@ ps5wl-install.elf; exit 1; }; done
	cp ps5wl-install.elf.gpud-source-receipt.json $@.gpud-source-receipt.json
	cp ps5wl-install.elf.toolchain.json $@.toolchain.json
	sha256sum $@ $@.gpud-source-receipt.json $@.toolchain.json >$@.sha256
endif
clean:
	rm -f ps5wl-install.elf ps5wl-install.elf.gpud-source-receipt.json ps5wl-install.elf.toolchain.json ps5wl-install.elf.sha256 \
		ps5wl-install-desktop.elf ps5wl-install-desktop.elf.gpud-source-receipt.json ps5wl-install-desktop.elf.toolchain.json ps5wl-install-desktop.elf.sha256 \
		ps5wl-uninstall.elf ps5wl-launch-probe.elf ps5wl-launch-test.elf ps5wl-launch-input.elf \
		ps5wl-launch-state.elf ps5wl-close.elf ps5wl-launch-diag.elf payload.elf diagnostic.elf diagnostic-vulkan.so \
		demo.elf vulkan.so egl.so gl.so gallium.so icon0.png
