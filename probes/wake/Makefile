REPO := $(abspath ../..)
CC := $(REPO)/cross/bin/prospero-clang
OUT := $(REPO)/build/ps5/wakecheck
CFLAGS := -O2 -g -Wall -Wextra -pthread -I$(REPO)/common/ps5log
LDLIBS := -pthread -lkernel_sys -lSceSystemService
COMMON := $(REPO)/common/ps5log/ps5log.c
N := $(OUT)/lklfb-wakecheck
ELFS := $(N)-sender.elf $(N)-waiter-sys.elf $(N)-waiter-big.elf $(N)-driver.elf \
	$(N)-sender-big.elf $(N)-waiter-sysc.elf $(N)-driverb.elf $(N)-state.elf
.PHONY: all guard
all: $(ELFS)
guard:
	@test "$(PS5WL_BUILD_ENV)" = 1 || (echo 'Use env/run make -C probes/wake' >&2; exit 1)
# Case A (system sender -> BigApp waiter): sender, waiter-big (+driver embedding it); control S->S: sender + waiter-sys.
# Case B (BigApp sender -> system waiter): sender-big (+driverb embedding it) + waiter-sysc (system waiter, connector).
$(N)-sender.elf: wakecheck.c Makefile $(COMMON) | guard
	mkdir -p $(OUT) && $(CC) $(CFLAGS) -DWC_SENDER $< $(COMMON) $(LDLIBS) -o $@
$(N)-waiter-sys.elf: wakecheck.c Makefile $(COMMON) | guard
	mkdir -p $(OUT) && $(CC) $(CFLAGS) -DWC_WAITER $< $(COMMON) $(LDLIBS) -o $@
$(N)-waiter-big.elf: wakecheck.c Makefile $(COMMON) | guard
	mkdir -p $(OUT) && $(CC) $(CFLAGS) -DWC_WAITER -DWC_BIGAPP $< $(COMMON) $(LDLIBS) -o $@
$(N)-sender-big.elf: wakecheck.c Makefile $(COMMON) | guard
	mkdir -p $(OUT) && $(CC) $(CFLAGS) -DWC_SENDER -DWC_LISTENER -DWC_BIGAPP $< $(COMMON) $(LDLIBS) -o $@
$(N)-waiter-sysc.elf: wakecheck.c Makefile $(COMMON) | guard
	mkdir -p $(OUT) && $(CC) $(CFLAGS) -DWC_WAITER -DWC_CONNECTOR $< $(COMMON) $(LDLIBS) -o $@
# Read-only stat() check (launcher/state.c) plus the marker.
$(N)-state.elf: $(REPO)/launcher/state.c marker.c Makefile $(COMMON) | guard
	mkdir -p $(OUT) && $(CC) $(CFLAGS) $(REPO)/launcher/state.c marker.c $(COMMON) $(LDLIBS) -o $@
# The launcher's isolated diagnostic driver (launcher/diagnostic.c) embedding the BigApp ELF, built in a private copy of launcher/.
define DRIVER
$(1): $(2) $(REPO)/launcher/diagnostic.c Makefile | guard
	rm -rf $(1).dir && mkdir -p $(1).dir && cp -r $(REPO)/launcher/. $(1).dir/
	cp $(2) $(1).dir/diagnostic.elf
	cd $(1).dir && $(CC) -I$(REPO)/common/ps5log -Ivendor -DPS5WL_DIAGNOSTIC_SECONDS=130 -O2 -g -Wall -Wextra -pthread \
	    diagnostic.c hbldr.c fs.c vendor/elfldr.c vendor/pt.c $(COMMON) \
	    -pthread -lkernel_sys -lSceSystemService -lSceUserService -lSceAppInstUtil -o $(1)
endef
$(eval $(call DRIVER,$(N)-driver.elf,$(N)-waiter-big.elf))
$(eval $(call DRIVER,$(N)-driverb.elf,$(N)-sender-big.elf))
