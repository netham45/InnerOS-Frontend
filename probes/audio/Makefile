REPO := $(abspath ../..)
CC := $(REPO)/cross/bin/prospero-clang
OUT := $(REPO)/build/ps5/audio-probes
CFLAGS := -O2 -g -Wall -Wextra -pthread -I$(REPO)/common/ps5log
COMMON := $(REPO)/common/ps5log/ps5log.c
.PHONY: all
all: $(OUT)/ps5wl-audio-p1.elf $(OUT)/ps5wl-audio-p1-app.elf $(addprefix $(OUT)/ps5wl-audio-p,$(addsuffix .elf,2 3 4 5 6 7 8)) $(OUT)/ps5wl-audio-p5-helper.elf $(OUT)/ps5wl-audio-p6-helper.elf
.PHONY: listening
listening: $(addprefix $(OUT)/ps5wl-audio-t,$(addsuffix .elf,1 2 3))
$(OUT)/ps5wl-audio-t%.elf: audibility.c Makefile $(COMMON)
	@test "$(PS5WL_BUILD_ENV)" = 1 || (echo 'Use env/run make -C probes/audio listening' >&2; exit 1)
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) -DTEST=$* audibility.c $(COMMON) -lSceAudioOut -lSceUserService -lSceSystemService -o $@
$(OUT)/ps5wl-audio-p1.elf: main.c Makefile $(COMMON)
	@test "$(PS5WL_BUILD_ENV)" = 1 || (echo 'Use env/run make -C probes/audio' >&2; exit 1)
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) main.c $(COMMON) -lSceAudioOut -lSceUserService -lSceSystemService -o $@
$(OUT)/ps5wl-audio-p1-app.elf: main.c Makefile $(COMMON)
	@test "$(PS5WL_BUILD_ENV)" = 1 || (echo 'Use env/run make -C probes/audio' >&2; exit 1)
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) -DFOREGROUND=1 main.c $(COMMON) -lSceAudioOut -lSceUserService -lSceSystemService -o $@
$(OUT)/ps5wl-audio-tone-repeat.elf: main.c Makefile $(COMMON)
	@test "$(PS5WL_BUILD_ENV)" = 1 || (echo 'Use env/run make -C probes/audio' >&2; exit 1)
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) -DREPEAT=1 main.c $(COMMON) -lSceAudioOut -lSceUserService -lSceSystemService -o $@
$(OUT)/ps5wl-audio-p%.elf: capabilities.c Makefile $(COMMON) $(OUT)/module.so $(OUT)/dependency.so $(OUT)/standalone.so
	@test "$(PS5WL_BUILD_ENV)" = 1 || (echo 'Use env/run make -C probes/audio' >&2; exit 1)
	mkdir -p $(OUT)
	cd $(REPO) && $(CC) $(CFLAGS) -Wno-unused-function -DPROBE=$* probes/audio/capabilities.c $(COMMON) -lSceAudioOut -o $@
$(OUT)/ps5wl-audio-p%-helper.elf: capabilities.c Makefile $(COMMON)
	@test "$(PS5WL_BUILD_ENV)" = 1 || (echo 'Use env/run make -C probes/audio' >&2; exit 1)
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) -Wno-unused-function -DPROBE=$* -DHELPER=1 capabilities.c $(COMMON) -lSceAudioOut -o $@
$(OUT)/dependency.so: dependency.c Makefile
	@test "$(PS5WL_BUILD_ENV)" = 1 || (echo 'Use env/run make -C probes/audio' >&2; exit 1)
	mkdir -p $(OUT)
	$(CC) -O2 -fPIC -shared -Wl,--dynamic-list=$(REPO)/cross/public-loader.dyn -Wl,-soname,libaudio-probe-dependency.so $< -o $@
$(OUT)/module.so: module.c Makefile $(OUT)/dependency.so
	$(CC) -O2 -fPIC -shared -Wl,--dynamic-list=$(REPO)/cross/public-loader.dyn -Wl,-rpath,/data/ps5wl $< $(OUT)/dependency.so -o $@
$(OUT)/standalone.so: module.c Makefile
	@test "$(PS5WL_BUILD_ENV)" = 1 || (echo 'Use env/run make -C probes/audio' >&2; exit 1)
	mkdir -p $(OUT)
	$(CC) -O2 -fPIC -shared -DSTANDALONE -Wl,--dynamic-list=$(REPO)/cross/public-loader.dyn $< -o $@
.PHONY: absolute
absolute: $(OUT)/ps5wl-audio-p8-absolute.elf
$(OUT)/dependency-absolute.so: dependency.c Makefile
	@test "$(PS5WL_BUILD_ENV)" = 1 || (echo 'Use env/run make -C probes/audio' >&2; exit 1)
	mkdir -p $(OUT)
	$(CC) -O2 -fPIC -shared -Wl,--dynamic-list=$(REPO)/cross/public-loader.dyn -Wl,-soname,/data/ps5wl/libaudio-probe-dependency.so $< -o $@
$(OUT)/module-absolute.so: module.c Makefile $(OUT)/dependency-absolute.so
	$(CC) -O2 -fPIC -shared -Wl,--dynamic-list=$(REPO)/cross/public-loader.dyn $< $(OUT)/dependency-absolute.so -o $@
$(OUT)/ps5wl-audio-p8-absolute.elf: capabilities.c Makefile $(COMMON) $(OUT)/module-absolute.so $(OUT)/dependency-absolute.so $(OUT)/standalone.so
	cd $(REPO) && $(CC) $(CFLAGS) -Wno-unused-function -DPROBE=8 -DABSOLUTE_NEEDED=1 probes/audio/capabilities.c $(COMMON) -lSceAudioOut -o $@
.PHONY: background
background: $(addprefix $(OUT)/ps5wl-audio-b,$(addsuffix .elf,1 3 4 5 6))
$(OUT)/ps5wl-audio-b%.elf: background.c Makefile $(COMMON)
	@test "$(PS5WL_BUILD_ENV)" = 1 || (echo 'Use env/run make -C probes/audio background' >&2; exit 1)
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) -DBACKGROUND_TEST=$* background.c $(COMMON) -lSceAudioOut -lSceUserService -o $@
