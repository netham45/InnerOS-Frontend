/* Direct scanout: a fullscreen guest image is flipped by VideoOut itself, with no composite.
 *
 * This is the part that needs neither wlroots nor the SDK: whether VideoOut can display an image, which of its buffer slots the guest images occupy, when a frame may be
 * reported done (the guest rewrites a buffer only after that), and which path each frame took.  backend.c and zc_scanout.c use it; tests/direct-scanout-host.c runs it.
 *
 * VideoOut has 16 buffer slots in 4 attribute sets; a set is registered once with a contiguous run of slots and is unregistered whole.  Set 0 and slots 0..2 are the
 * compositor's own render targets; guest images share sets 1..3 and slots 3..15.  A set holding the buffer on screen, flipping or queued is never touched, so images shown
 * one after the other go to different sets: each set is then off the screen at times, and what the guest freed can be let go.
 *
 * Threads: W (the wlroots thread) claims an entry for an image and asks for its registration; D (the display thread) owns every SDK call and publishes the entry's state. */
#ifndef PS5WL_DIRECT_SCANOUT_H
#define PS5WL_DIRECT_SCANOUT_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PS5_VO_SETS 4
#define PS5_VO_SLOTS 16
#define PS5_VO_FIRST_SLOT 3u
#define PS5_VO_GUESTS (PS5_VO_SLOTS - PS5_VO_FIRST_SLOT)
/* The fewest buffers VideoOut takes in one set from a PS5 process: libSceVideoOut 10.60 answers RegisterBuffers2 with INVALID_VALUE (0x80290001) for fewer. */
#define PS5_VO_SET_MIN 2u
/* Address alignment of a registered buffer: one of VideoOut's tiles (libSceVideoOut 10.60 answers INVALID_ADDRESS, 0x80290015, for less). */
#define PS5_VO_ALIGNMENT (64u * 1024)

/* Why the frame on screen was, or was not, the guest's own image.  What a fullscreen game meets is DIRECT; the others are:
 *   REGISTERING      the display thread did not answer in 20 ms: an image's first frame waits for its registration
 *   CURSOR           a pointer whose pixels the backend does not get (shown_pointer.h draws every other one into the shown image): not the guest's, which is 64x64 ARGB in wl_shm
 *   OVERLAY          the compositor's own prompt is open over the guest, or the guest's mode is not the display's shape
 *   NOT_IMAGE        the core presents GPU images only
 *   LINEAR           the guest's text console and boot picture (dumb buffers), and a window image a program writes with the CPU; gpud makes the others in this layout
 *   SIZE             a guest mode VideoOut has no buffers of (720p, 1600x900): the desktop's own choice of resolution
 *   ALIGNMENT/EXTENT an image that did not get one piece of memory: the guest kernel gives screen images one
 *   REGISTER_FAILED  VideoOut's own refusal of an image that meets its rules
 *   NO_SLOT          more live fullscreen images than VideoOut has slots, all shown in turn: a spare slot is kept free
 *   UNPROVEN         a render of ours did not complete in 2 s (a hung GPU) */
enum ps5_scanout_path {
	PS5_PATH_DIRECT,
	PS5_PATH_CURSOR,          /* composited: a cursor wlroots draws itself is visible */
	PS5_PATH_OVERLAY,         /* composited: something else is on screen (prompt, window) or the image does not fill it */
	PS5_PATH_NOT_IMAGE,       /* composited: the guest's frame is wl_shm, not a GPU image */
	PS5_PATH_LINEAR,          /* composited: linear image (dumb or Venus blob); VideoOut's buffers are tiled */
	PS5_PATH_SIZE,            /* composited: not a size VideoOut shows over the whole screen */
	PS5_PATH_ALIGNMENT,       /* composited: address not aligned for VideoOut */
	PS5_PATH_EXTENT,          /* composited: not one physical extent, or smaller than a VideoOut buffer of its size */
	PS5_PATH_REGISTERING,     /* composited: first sight, its VideoOut registration is in progress */
	PS5_PATH_REGISTER_FAILED, /* composited: VideoOut refused to register it */
	PS5_PATH_NO_SLOT,         /* composited: every VideoOut slot holds another live image */
	PS5_PATH_UNPROVEN,        /* composited: a render wait failed; only a later completed render proves that one done */
	PS5_PATH_COUNT
};
const char *ps5_scanout_path_name(enum ps5_scanout_path path);

enum ps5_vo_format { PS5_VO_RGBA8, PS5_VO_BGRA8 };      /* byte order in memory */
/* VideoOut's pixel format for that byte order (both sRGB; RGBA is what the compositor's own targets are registered with). */
static inline uint64_t ps5_vo_pixel_format(enum ps5_vo_format format) {
	return format == PS5_VO_BGRA8 ? 0x8000000000000000ULL : 0x8000000022000000ULL;
}

struct ps5_scanout_image {
	void *data;              /* CPU mapping of the image's direct memory */
	size_t bytes;
	uint32_t width, height;
	enum ps5_vo_format format;
	bool linear;
	bool scattered;          /* guest pages that are not one physical extent */
};
/* The memory VideoOut reads for a buffer of this size: whole tiles of 128x128 pixels. */
static inline size_t ps5_vo_image_bytes(uint32_t width, uint32_t height) {
	return (size_t)((width + 127) / 128) * ((height + 127) / 128) * 65536;
}
/* PS5_PATH_DIRECT when VideoOut can display the image over the whole screen in a mode of this size. */
enum ps5_scanout_path ps5_scanout_qualify(const struct ps5_scanout_image *image, uint32_t width, uint32_t height);

/* ---- the guest images' VideoOut registrations ------------------------------------------------------------------------------------------- */
enum ps5_guest_state {
	PS5_GUEST_FREE,          /* W may claim the entry */
	PS5_GUEST_WANTED,        /* registration asked for, D has not answered */
	PS5_GUEST_UNSET,         /* not registered; W may ask again */
	PS5_GUEST_REGISTERED,
	PS5_GUEST_FAILED,        /* RegisterBuffers2 refused it */
	PS5_GUEST_RELEASED,      /* D let go of a removed image: W releases the buffer and frees the entry */
};
struct ps5_direct_ops {
	void *ctx;
	/* The SDK calls, display thread.  Return 0 on success. */
	int (*register_set)(void *ctx, unsigned set, unsigned first_slot, void *const *data, unsigned n, const struct ps5_scanout_image *like);
	int (*unregister_set)(void *ctx, unsigned set);
};
struct ps5_direct_guest {
	/* W; image is also read by D after the message that asked for the registration */
	void *key;               /* the wlr_buffer */
	struct ps5_scanout_image image;
	bool forgetting;
	uint64_t used_w;
	/* shared */
	_Atomic int state;       /* enum ps5_guest_state */
	/* D */
	bool dead;
	bool waiting;            /* every set was in use: the registration is made at the next flip */
	int set;                 /* 0: not registered */
	unsigned slot;
	uint64_t used_d;
};
struct ps5_direct {
	struct ps5_direct_ops ops;
	struct ps5_direct_guest guest[PS5_VO_GUESTS];
	struct { unsigned n, first; } set[PS5_VO_SETS];
	uint64_t tick_w, tick_d;
};
void ps5_direct_init(struct ps5_direct *d, const struct ps5_direct_ops *ops);

/* W */
int ps5_direct_find(struct ps5_direct *d, const void *key);                                     /* -1: none */
int ps5_direct_claim(struct ps5_direct *d, void *key, const struct ps5_scanout_image *image);   /* a free entry, state WANTED; -1: none */
/* The entry to give up so that the next new image finds a free one; -1: one is free, or on its way, or nothing can go. */
int ps5_direct_oldest(struct ps5_direct *d, const void *keep_a, const void *keep_b, const void *keep_c);
bool ps5_direct_want(struct ps5_direct *d, int i);                                              /* UNSET -> WANTED: the caller posts the add */
enum ps5_guest_state ps5_direct_state(struct ps5_direct *d, int i);
void ps5_direct_free(struct ps5_direct *d, int i);                                              /* a RELEASED entry */

/* D. in_use: bit i set when entry i is on screen, flipping or queued. */
void ps5_direct_add(struct ps5_direct *d, int i, uint32_t in_use);
void ps5_direct_defer(struct ps5_direct *d, int i);                                             /* cannot register now (VideoOut is down) */
void ps5_direct_remove(struct ps5_direct *d, int i);
/* Unregisters what was removed from sets nothing uses, and releases it.  Returns how many entries became RELEASED. */
unsigned ps5_direct_collect(struct ps5_direct *d, uint32_t in_use);
bool ps5_direct_add_waiting(struct ps5_direct *d, uint32_t in_use);                             /* a flip completed: a set may be free now; whether one waited */
void ps5_direct_touch(struct ps5_direct *d, int i);                                             /* a commit of it was accepted */
int ps5_direct_slot(const struct ps5_direct *d, int i);                                         /* -1: not registered */
void ps5_direct_reregister(struct ps5_direct *d);                                               /* a new VideoOut handle */

/* ---- when a commit's frame is reported done (W) ------------------------------------------------------------------------------------------
 * A composited frame is done when its render has read the guest image.  A directly scanned one is read by the display until the next flip, so: the direct frame itself,
 * and whatever is committed while a guest image is on screen, is done only when its own flip has completed (the previous image is off the screen then). */
struct ps5_done_gate { uint32_t seq; bool at_flip, rendered, ok, flipped; };
void ps5_done_commit(struct ps5_done_gate *gate, uint32_t seq, bool direct, bool guest_on_screen);
bool ps5_done_render(struct ps5_done_gate *gate, uint32_t seq, bool ok);   /* true: report it done now */
bool ps5_done_flip(struct ps5_done_gate *gate, uint32_t seq);              /* true: report it done now */

/* ---- which path frames take: logged on change, bounded ----------------------------------------------------------------------------------- */
struct ps5_path_log {
	int last;                    /* -1: none yet */
	uint64_t window_ns;
	unsigned lines, suppressed;
};
void ps5_path_init(struct ps5_path_log *log);
/* True when a frame's path differs from the last line's and a line should be written; *suppressed is the number of frames whose change was not written since. */
bool ps5_path_note(struct ps5_path_log *log, enum ps5_scanout_path path, uint64_t now_ns, unsigned *suppressed);

#endif
