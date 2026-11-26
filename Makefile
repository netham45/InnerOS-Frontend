# Top-level dispatcher. Real logic lives in the scripts each target calls.
REPO := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
export PS5_PAYLOAD_SDK ?= $(REPO)/.sdk
export PS5_HOST ?= 192.168.3.211
export PLDMGR_PORT ?= 8084

.PHONY: sdk hello deps-host deps-ps5 mesa-headers-ps5 compositor-host compositor-ps5 deploy logs \
	mesa-ps5 gpud-ps5 pulse-host pulse-ps5 pulse-test clients-ps5 vkcube-ps5 launcher ps5-app

sdk:
	$(REPO)/toolchain/install-sdk.sh

hello:
	$(MAKE) -C $(REPO)/examples/hello

deps-host:
	$(REPO)/deps/host/build.sh

# wlroots needs the Vulkan headers before the full Mesa/RADV build, but that
# build itself needs libdrm from deps-ps5. Stage only pinned Mesa's headers first.
mesa-headers-ps5:
	$(REPO)/env/run $(REPO)/deps/mesa/build.sh headers-ps5

deps-ps5: sdk deps-host mesa-headers-ps5
	$(REPO)/deps/ps5/build.sh

compositor-host: pulse-host
	$(REPO)/compositor/build.sh host

compositor-ps5: pulse-ps5 gpud-ps5
	$(REPO)/compositor/build.sh ps5

# PS5 RADV (bundled by the launcher) and the Venus client driver.
mesa-ps5: deps-ps5
	$(REPO)/env/run $(REPO)/deps/mesa/build.sh tools
	$(REPO)/env/run $(REPO)/deps/mesa/build.sh ps5
	$(REPO)/env/run $(REPO)/deps/mesa/build.sh ps5 --driver venus

gpud-ps5: mesa-ps5
	$(REPO)/env/run python3 $(REPO)/gpu-server/build.py ps5

pulse-host:
	$(REPO)/env/run python3 $(REPO)/deps/pulseaudio/build.py host

pulse-ps5:
	$(REPO)/env/run python3 $(REPO)/deps/pulseaudio/build.py ps5

pulse-test: compositor-host
	$(REPO)/env/run python3 $(REPO)/audio/test-host.py

clients-ps5: mesa-ps5
	$(REPO)/clients/build.sh ps5

vkcube-ps5: mesa-ps5
	$(REPO)/env/run $(REPO)/clients/vkcube/build.sh ps5 --driver venus

launcher: compositor-ps5 clients-ps5 vkcube-ps5
	$(REPO)/env/run $(MAKE) -C $(REPO)/launcher all

# The launcher must package only completed gpud, compositor and clients,
# including when make is invoked with -j.
ps5-app: launcher

# make deploy ELF=path/to/payload.elf
deploy:
	$(REPO)/tools/ps5ctl run $(ELF)

# make logs PORT=9530
logs:
	$(REPO)/tools/ps5ctl logs --port $(or $(PORT),9530)
