REPO := $(abspath ../..)
CC := $(REPO)/cross/bin/prospero-clang
OUT := $(REPO)/build/ps5/wakecheck
CFLAGS := -O2 -g -Wall -Wextra -pthread -I$(REPO)/common/ps5log
LDLIBS := -pthread -lkernel_sys -lSceSystemService
COMMON := $(REPO)/common/ps5log/ps5log.c
ELFS := $(OUT)/lklfb-wakecheck-sender.elf $(OUT)/lklfb-wakecheck-waiter-sys.elf $(OUT)/lklfb-wakecheck-waiter-big.elf \
	$(OUT)/lklfb-wakecheck-driver.elf
.PHONY: all
all: $(ELFS)
guard:
	@test "$(PS5WL_BUILD_ENV)" = 1 || (echo 'Use env/run make -C probes/wake' >&2; exit 1)
$(OUT)/lklfb-wakecheck-sender.elf: wakecheck.c Makefile $(COMMON) | guard
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) -DWC_SENDER $< $(COMMON) $(LDLIBS) -o $@
$(OUT)/lklfb-wakecheck-waiter-sys.elf: wakecheck.c Makefile $(COMMON) | guard
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) -DWC_WAITER $< $(COMMON) $(LDLIBS) -o $@
$(OUT)/lklfb-wakecheck-waiter-big.elf: wakecheck.c Makefile $(COMMON) | guard
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) -DWC_WAITER -DWC_BIGAPP $< $(COMMON) $(LDLIBS) -o $@
# The launcher's isolated diagnostic driver (launcher/diagnostic.c) embedding the BigApp waiter. Built in a private
# copy of launcher/ so the checked-in launcher tree is untouched.
$(OUT)/lklfb-wakecheck-driver.elf: $(OUT)/lklfb-wakecheck-waiter-big.elf $(REPO)/launcher/diagnostic.c Makefile | guard
	rm -rf $(OUT)/driver && mkdir -p $(OUT)/driver && cp -r $(REPO)/launcher/. $(OUT)/driver/
	cp $(OUT)/lklfb-wakecheck-waiter-big.elf $(OUT)/driver/diagnostic.elf
	cd $(OUT)/driver && $(CC) -I$(REPO)/common/ps5log -Ivendor -DPS5WL_DIAGNOSTIC_SECONDS=130 -O2 -g -Wall -Wextra -pthread \
	    diagnostic.c hbldr.c fs.c vendor/elfldr.c vendor/pt.c $(COMMON) \
	    -pthread -lkernel_sys -lSceSystemService -lSceUserService -lSceAppInstUtil -o $@
