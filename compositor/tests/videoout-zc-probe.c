/* Opt-in VideoOut eligibility experiment, not a zero-copy implementation.
 * The direct backing uses gpu-server/vtest/ps5_direct_backing.h:12-14,54-63;
 * the fd backing uses gpu-server/core/patches/0092-vkr-freebsd-oracle-raw-shm.patch:85-95.
 * VideoOut's known-good tiled attribute is backend.c:1000-1004.  Linear mode
 * and the pitch field at byte 20 are reverse-engineered, NOT console-proven:
 * https://github.com/boykopovar/AnyPS5/blob/main/core/libs/SceTypes.hpp
 * https://github.com/boykopovar/AnyPS5/blob/main/core/libs/prx/libSceVideoOut/src/Buffer.cpp
 * Its GuestVideoOutHostResolutionLimit.cpp instead names mode 0 \"linear\";
 * that conflicts with our tiled mode-0 framebuffer and its Buffer.cpp decoder.
 * This probe tests the numeric modes, not the emulator's inconsistent names.
 * The setter does not set pitch; only the explicit-pitch variant changes it.
 */
#include "ps5.h"
#include "ps5log.h"
#include "tiling.h"
#include "video_mode.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define WIDTH 3840u
#define HEIGHT 2160u
#define PITCH_PIXELS 3840u
#define BUFFER_BYTES (36u * 1024u * 1024u)
#define DIRECT_TYPE 12
#define DIRECT_PROT 0x33
#define FORMAT UINT64_C(0x8000000022000000)
/* Keep the production compositor's indices 0..2 entirely untouched.
 * The reverse-engineered VideoOut ABI has 16 slots and four attribute sets;
 * RegisterBuffers2 takes (setIndex, bufferIndexStart), while UnregisterBuffers
 * removes only its set. See AnyPS5 VideoOutDriver.hpp:76-77 and
 * libSceVideoOut/src/Buffer.cpp:CommitBufferGroup/RegisterBuffers2. */
#define GOOD_SLOT 3
#define PROBE_SLOT 4
#define PROBE_SET 1
#define MAX_WAIT_MS 2000u
_Static_assert(PS5_TILE_EXTENT(WIDTH, HEIGHT) <= BUFFER_BYTES, "tiled 4K allocation");
_Static_assert(WIDTH * HEIGHT * 4u <= BUFFER_BYTES, "linear 4K allocation");
/* This symbol is deliberately local to the probe, not added to the production ABI. */
int sceVideoOutUnregisterBuffers(int handle, int set_index);

struct backing {
 const char *name;
 void *map;
 int64_t physical;
 int fd;
 bool direct_allocated;
};
static atomic_bool finished, abort_requested;
static _Noreturn void exit_title(int result) {
 ps5log("videoout-zc RESULT exit=%d", result);
 ps5log_flush_wait(1200);
 int rc = sceSystemServiceLoadExec("exit", NULL);
 ps5log("videoout-zc LoadExec(exit) rc=%#x; waiting for app-manager termination", rc);
 for (;;) pause(); /* Never raw-exit a foreground BigApp. */
}
/* Do not terminate a title which may own the displayed buffer: the OS could
 * reclaim its mappings. Ask the main thread to finish the restore sequence.
 * A wedged SDK call leaves this process alive for coordinator recovery. */
static void *watchdog(void *unused) {
 (void)unused;
 for (unsigned i = 0; i < 350; ++i) {
  if (atomic_load(&finished)) return NULL;
  struct timespec interval = {.tv_nsec = 100000000};
  nanosleep(&interval, NULL);
 }
 atomic_store(&abort_requested, true);
 ps5log("videoout-zc STOP 35s watchdog: request main-thread restore; no asynchronous memory release");
 return NULL;
}
static _Noreturn void fail_stop(const char *reason) {
 ps5log("videoout-zc STOP %s; live process retains possible scanout mappings", reason);
 ps5log_flush_wait(1200);
 for (;;) pause();
}
static uint64_t now_ms(void) {
 struct timespec t;
 clock_gettime(CLOCK_MONOTONIC, &t);
 return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}
static bool flip_and_wait(int video, struct kevent *queue, int slot, int64_t marker,
 const char *backing, const char *layout) {
 int rc = sceVideoOutSubmitFlip(video, slot, 1, marker);
 ps5log("videoout-zc backing=%s layout=%s submit slot=%d marker=%lld rc=%#x",
  backing, layout, slot, (long long)marker, rc);
 if (rc) return false;
 const uint64_t deadline = now_ms() + MAX_WAIT_MS;
 bool event_seen = false;
 for (;;) {
  uint64_t status[16] = {0};
  rc = sceVideoOutGetFlipStatus(video, status);
  if (rc || now_ms() >= deadline) {
   ps5log("videoout-zc backing=%s layout=%s wait event=%d status_rc=%#x displayed=%llu expected=%lld timeout=%d",
    backing, layout, event_seen, rc, (unsigned long long)status[3], (long long)marker,
    now_ms() >= deadline);
   return false;
  }
  if (event_seen && status[3] == (uint64_t)marker) {
   ps5log("videoout-zc backing=%s layout=%s flip_event=1 displayed=%llu expected=%lld rc=%#x",
    backing, layout, (unsigned long long)status[3], (long long)marker, rc);
   return true;
  }
  struct kevent event;
  int count = 0;
  unsigned timeout_us = 100000;
  rc = sceKernelWaitEqueue(queue, &event, 1, &count, &timeout_us);
  if (rc) {
   ps5log("videoout-zc backing=%s layout=%s WaitEqueue rc=%#x", backing, layout, rc);
   return false;
  }
  event_seen |= count > 0;
 }
}
static uint32_t pattern(unsigned x, unsigned y) {
 /* VideoOut's format consumes R,G,B,X bytes. Human observer must check
  * whether red/blue are swapped; GetFlipStatus cannot verify HDMI pixels. */
 if (y < HEIGHT / 2) return x < WIDTH / 2 ? 0xff0000ffu : 0xff00ff00u;
 return x < WIDTH / 2 ? 0xffff0000u : 0xffffffffu;
}
static void draw(void *pixels, bool tiled, bool baseline) {
 uint32_t *dst = pixels;
 for (unsigned y = 0; y < HEIGHT; ++y)
  for (unsigned x = 0; x < WIDTH; ++x) {
   size_t offset = tiled ? (y / 128) * (128u * WIDTH) +
    (x / 512) * 65536u + tile_offset(x % 512, y % 128) : y * PITCH_PIXELS + x;
   dst[offset] = baseline ? 0xff303030u : pattern(x, y);
  }
 __asm__ volatile("sfence" ::: "memory");
}
static bool direct_create(struct backing *b) {
 const int64_t pool = sceKernelGetDirectMemorySize();
 int rc = sceKernelAllocateDirectMemory(0, pool, BUFFER_BYTES, PS5_SCANOUT_ALIGNMENT,
  DIRECT_TYPE, &b->physical);
 ps5log("videoout-zc backing=%s allocate type=%d alignment=%u bytes=%u rc=%#x",
  b->name, DIRECT_TYPE, PS5_SCANOUT_ALIGNMENT, BUFFER_BYTES, rc);
 if (rc) return false;
 b->direct_allocated = true;
 rc = sceKernelMapDirectMemory(&b->map, BUFFER_BYTES, DIRECT_PROT, 0, b->physical,
  PS5_SCANOUT_ALIGNMENT);
 ps5log("videoout-zc backing=%s map prot=%#x rc=%#x address=%p", b->name, DIRECT_PROT, rc, b->map);
 return rc == 0;
}
static bool shm_create(struct backing *b) {
 b->fd = shm_open(SHM_ANON, O_RDWR | O_CLOEXEC, 0600);
 ps5log("videoout-zc backing=%s shm_open fd=%d errno=%d", b->name, b->fd, errno);
 if (b->fd < 0) return false;
 if (ftruncate(b->fd, BUFFER_BYTES)) {
  ps5log("videoout-zc backing=%s ftruncate errno=%d", b->name, errno);
  return false;
 }
 /* Venus's SHM is 16 KiB-granular. VideoOut may additionally require a
  * 2 MiB-aligned virtual address: isolate backing type from address alignment
  * while retaining the same fd, offset-zero, MAP_SHARED memory semantics. */
 const size_t span = BUFFER_BYTES + PS5_SCANOUT_ALIGNMENT;
 void *reservation = mmap(NULL, span, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
 if (reservation == MAP_FAILED) {
  ps5log("videoout-zc backing=%s alignment reservation errno=%d", b->name, errno);
  return false;
 }
 uintptr_t begin = (uintptr_t)reservation;
 uintptr_t aligned = (begin + PS5_SCANOUT_ALIGNMENT - 1) &
  ~(uintptr_t)(PS5_SCANOUT_ALIGNMENT - 1);
 size_t prefix = aligned - begin, suffix = span - prefix - BUFFER_BYTES;
 b->map = mmap((void *)aligned, BUFFER_BYTES, PROT_READ | PROT_WRITE,
  MAP_FIXED | MAP_SHARED, b->fd, 0);
 if (b->map == MAP_FAILED) {
  const int error = errno;
  b->map = NULL;
  int unmap_rc = munmap(reservation, span);
  ps5log("videoout-zc backing=%s aligned MAP_SHARED failed errno=%d reservation_unmap_rc=%d",
   b->name, error, unmap_rc);
  return false;
 }
 if (prefix && munmap(reservation, prefix)) return false;
 if (suffix && munmap((void *)(aligned + BUFFER_BYTES), suffix)) return false;
 ps5log("videoout-zc backing=%s mmap bytes=%u address=%p alignment=%u errno=%d",
  b->name, BUFFER_BYTES, b->map, PS5_SCANOUT_ALIGNMENT, errno);
 return b->map != NULL;
}
static bool backing_release(struct backing *b) {
 if (b->map) {
  int rc = b->direct_allocated ? sceKernelMunmap(b->map, BUFFER_BYTES) : munmap(b->map, BUFFER_BYTES);
  ps5log("videoout-zc backing=%s unmap rc=%#x", b->name, rc);
  if (rc) return false;
  b->map = NULL;
 }
 if (b->direct_allocated) {
  int rc = sceKernelReleaseDirectMemory(b->physical, BUFFER_BYTES);
  ps5log("videoout-zc backing=%s release rc=%#x", b->name, rc);
  if (rc) return false;
  b->direct_allocated = false;
 }
 if (b->fd >= 0) {
  int rc = close(b->fd);
  ps5log("videoout-zc backing=%s close_fd rc=%d", b->name, rc);
  if (rc) return false;
  b->fd = -1;
 }
 return true;
}
static void log_attribute(const struct ps5_video_attr *attr, const char *backing, const char *layout) {
 char hex[sizeof(*attr) * 2 + 1];
 for (size_t i = 0; i < sizeof(*attr); ++i)
  snprintf(&hex[2 * i], sizeof(hex) - 2 * i, "%02x", attr->reserved[i]);
 ps5log("videoout-zc backing=%s layout=%s attr80=%s", backing, layout, hex);
}
int main(void) {
 if (ps5log_init("ps5wl-videoout-zc", 9530)) return 1;
 struct ps5_app_info app = {0};
 const int running = sceSystemServiceGetAppIdOfRunningBigApp();
 const int info_rc = sceKernelGetAppInfo(getpid(), &app);
 ps5log("videoout-zc foreground info_rc=%#x own=%#x running=%#x", info_rc, app.app_id, running);
 if (info_rc || running <= 0 || app.app_id != (uint32_t)running) exit_title(1);
 if (ps5log_wait_client(5000)) {
  ps5log("videoout-zc no prearmed log collector; refusing VideoOut");
  exit_title(1);
 }
 pthread_t thread;
 if (pthread_create(&thread, NULL, watchdog, NULL)) exit_title(1);
 pthread_detach(thread);
 int video = sceVideoOutOpen(0xff, 0, 0, NULL);
 ps5log("videoout-zc VideoOutOpen=%#x", video);
 if (video < 0) exit_title(1);
 struct ps5_video_resolution_status status = {0};
 int rc = sceVideoOutGetResolutionStatus(video, &status);
 ps5log("videoout-zc mode rc=%#x full=%ux%u requirement=%ux%u",
  rc, status.full_width, status.full_height, WIDTH, HEIGHT);
 if (rc || status.full_width != WIDTH || status.full_height != HEIGHT) {
  ps5log("videoout-zc SKIP display is not 3840x2160; no mode switching");
  if (sceVideoOutClose(video)) exit_title(1);
  atomic_store(&finished, true);
  exit_title(77);
 }
 struct kevent *queue = NULL;
 rc = sceKernelCreateEqueue(&queue, "zc probe flips");
 ps5log("videoout-zc CreateEqueue rc=%#x", rc);
 if (rc) exit_title(1);
 rc = sceVideoOutAddFlipEvent(queue, video, NULL);
 ps5log("videoout-zc AddFlipEvent rc=%#x", rc);
 if (rc) exit_title(1);
 rc = sceVideoOutSetFlipRate(video, 0);
 ps5log("videoout-zc SetFlipRate rc=%#x", rc);
 if (rc) exit_title(1);
 struct backing baseline = {.name = "known-good", .fd = -1};
 struct backing candidates[] = {{.name = "gpud-type12-direct", .fd = -1},
  {.name = "venus-fd-shm", .fd = -1}};
 if (!direct_create(&baseline)) exit_title(1);
 draw(baseline.map, true, true);
 struct ps5_video_buffer known = {.data = baseline.map};
 struct ps5_video_attr known_attr = {0};
 sceVideoOutSetBufferAttribute2(&known_attr, FORMAT, 0, WIDTH, HEIGHT, 0, 0, 0);
 log_attribute(&known_attr, baseline.name, "tiled");
 rc = sceVideoOutRegisterBuffers2(video, 0, GOOD_SLOT, &known, 1, &known_attr, 0, NULL);
 ps5log("videoout-zc backing=known-good layout=tiled RegisterBuffers2 rc=%#x slot=%d set=0", rc, GOOD_SLOT);
 if (rc || !flip_and_wait(video, queue, GOOD_SLOT, 1, baseline.name, "tiled"))
  fail_stop("known-good registration or flip unconfirmed");
 int64_t marker = 1;
 bool aborted = false, failed = false;
 for (unsigned b = 0; b < 2; ++b) {
  struct backing *candidate = &candidates[b];
  if (!(b == 0 ? direct_create(candidate) : shm_create(candidate)))
   fail_stop("candidate backing allocation failed while baseline displayed");
  for (unsigned variant = 0; variant < 3; ++variant) {
   if (atomic_load(&abort_requested)) { aborted = true; break; }
   const bool tiled = variant == 2;
   const char *layout = tiled ? "tiled" : variant == 0 ? "linear-pitch3840" : "linear-pitch0";
   draw(candidate->map, tiled, false); /* Only while the candidate is UNREGISTERED. */
   if (atomic_load(&abort_requested)) { aborted = true; break; }
   struct ps5_video_buffer buffer = {.data = candidate->map};
   struct ps5_video_attr attr = {0};
   sceVideoOutSetBufferAttribute2(&attr, FORMAT, tiled ? 0 : 1, WIDTH, HEIGHT, 0, 0, 0);
   if (variant == 0) {
    const uint32_t pitch = PITCH_PIXELS;
    memcpy(&attr.reserved[20], &pitch, sizeof(pitch));
   }
   log_attribute(&attr, candidate->name, layout);
   rc = sceVideoOutRegisterBuffers2(video, PROBE_SET, PROBE_SLOT, &buffer, 1, &attr, 0, NULL);
   ps5log("videoout-zc backing=%s layout=%s RegisterBuffers2 rc=%#x slot=%d set=%d pitch_pixels=%u pitch_bytes=%u",
    candidate->name, layout, rc, PROBE_SLOT, PROBE_SET, variant == 0 ? PITCH_PIXELS : 0,
    tiled ? 0 : WIDTH * 4);
   if (rc) continue; /* Rejected registration has not borrowed the candidate. */
   if (atomic_load(&abort_requested)) {
    rc = sceVideoOutUnregisterBuffers(video, PROBE_SET);
    ps5log("videoout-zc backing=%s layout=%s watchdog before candidate flip; UnregisterBuffers rc=%#x",
     candidate->name, layout, rc);
    if (rc) fail_stop("watchdog unregister failed; candidate was never flipped");
    aborted = true;
    break;
   }
   bool displayed = flip_and_wait(video, queue, PROBE_SLOT, ++marker, candidate->name, layout);
   if (displayed) {
    ps5log("videoout-zc backing=%s layout=%s visual_start expected=red_TL,green_TR,blue_BL,white_BR",
     candidate->name, layout);
    const struct timespec viewing = {.tv_sec = 2};
    nanosleep(&viewing, NULL);
   }
   /* Even if candidate flip times out, try to restore before ANY unregister
    * or rewrite; an unsuccessful restoration is an immediate leak-and-stop. */
   bool restored = flip_and_wait(video, queue, GOOD_SLOT, ++marker, candidate->name, "restore-known-good");
   if (!restored) fail_stop("restore flip not confirmed");
   ps5log("videoout-zc backing=%s layout=%s candidate_event=%d restored_event=1 colour_order=VISUAL_UNVERIFIED expected=red_TL,green_TR,blue_BL,white_BR",
    candidate->name, layout, displayed);
   rc = sceVideoOutUnregisterBuffers(video, PROBE_SET);
   ps5log("videoout-zc backing=%s layout=%s UnregisterBuffers set=%d rc=%#x", candidate->name, layout, PROBE_SET, rc);
   if (rc) fail_stop("candidate unregister failed after restoring baseline");
   if (!displayed) failed = true;
  }
  if (!backing_release(candidate)) fail_stop("candidate release failed while baseline displayed");
  if (aborted) break;
 }
 rc = sceVideoOutClose(video);
 ps5log("videoout-zc VideoOutClose rc=%#x", rc);
 if (rc) fail_stop("VideoOut close failed; baseline mapping retained");
 rc = sceKernelDeleteEqueue(queue);
 ps5log("videoout-zc DeleteEqueue rc=%#x", rc);
 if (rc || !backing_release(&baseline)) exit_title(2);
 atomic_store(&finished, true);
 ps5log("videoout-zc RESULT complete failed_flip=%d watchdog=%d; verify HDMI colours visually (not measurable from flip status)",
  failed, aborted);
 exit_title(aborted ? 124 : failed ? 2 : 0);
}
