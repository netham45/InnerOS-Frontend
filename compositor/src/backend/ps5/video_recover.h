/* VideoOut recovery: re-validate the foreground BigApp ownership and the VideoOut handle, and re-open and re-register
 * the scanout (handle, flip event queue attachment, flip rate, buffers) when the old handle is dead. Replaces the
 * process exit that used to follow the first failed SubmitFlip. The SDK sits behind an ops table so the policy runs
 * unchanged under the host test's mocks.
 *
 * The buffers' direct memory and the equeue outlive the handle: SDL_ps5video.c@ee4c47d closes the handle to release
 * its registrations, so a fresh handle takes the same memory and the same queue again. */
#ifndef PS5WL_VIDEO_RECOVER_H
#define PS5WL_VIDEO_RECOVER_H
#include <stdbool.h>
#include <stdint.h>

struct ps5_video_ops {
 int (*foreground)(void *ctx);                 /* 1: we are the running BigApp, 0: we are not, <0: query failed */
 int (*probe)(void *ctx, int video);           /* sceVideoOutGetFlipStatus: 0 while the handle works */
 int (*open)(void *ctx);                       /* new handle (>= 0) or an error; takes over the safety handle */
 int (*close)(void *ctx, int video);
 int (*add_flip_event)(void *ctx, int video);
 int (*set_flip_rate)(void *ctx, int video);
 int (*register_buffers)(void *ctx, int video);
 void (*log)(void *ctx, const char *line);
};

enum ps5_video_check {
 PS5_VIDEO_ALIVE,             /* foreground (or unknown) and the handle answers */
 PS5_VIDEO_NOT_FOREGROUND,    /* another BigApp owns the display */
 PS5_VIDEO_DEAD,              /* no handle, or the handle's probe failed */
};
enum ps5_video_step {
 PS5_VIDEO_RECOVERED,         /* *video is a fully registered handle */
 PS5_VIDEO_RETRY,             /* try again after ps5_video_retry_delay_ms */
 PS5_VIDEO_FATAL,             /* recovery itself failed PS5_VIDEO_MAX_FAILURES times in a row */
};

/* Consecutive failed attempts while we are the foreground app before recovery gives up. Not being the foreground app
 * is not a failure: the display is not ours to re-open, so recovery waits (the system ends a BigApp it no longer
 * wants; a hard exit then would only make the console's own teardown fight ours). */
#define PS5_VIDEO_MAX_FAILURES 5
/* The foreground query itself failing (or naming no BigApp, as it may while the system UI restarts) is waited out
 * this long; after that recovery attempts the open regardless, and counts the attempts. */
#define PS5_VIDEO_UNKNOWN_FOREGROUND_MS 30000

struct ps5_video_recovery {
 bool active;
 bool waiting_foreground;     /* the last step could not confirm that we are the foreground app */
 bool unconfirmed;            /* recovered, but no flip has completed on the new handle yet */
 unsigned failures;           /* consecutive failed attempts; cleared by ps5_video_recovery_confirmed */
 unsigned recoveries;         /* completed recoveries */
 uint64_t began_ms;
 uint64_t last_wait_log_ms;
};

enum ps5_video_check ps5_video_check(const struct ps5_video_ops *, void *ctx, int video);
/* One recovery attempt. On RECOVERED *video holds the new handle; otherwise it is -1 (the old one was closed). */
enum ps5_video_step ps5_video_recover_step(struct ps5_video_recovery *, const struct ps5_video_ops *, void *ctx,
 uint64_t now_ms, int *video);
unsigned ps5_video_retry_delay_ms(const struct ps5_video_recovery *);
/* A flip completed on the recovered handle: the failure streak ends. */
void ps5_video_recovery_confirmed(struct ps5_video_recovery *);
/* The recovered handle failed a submit before any flip completed on it: that counts against the streak, so a handle
 * that re-opens but cannot flip is not recovered forever. */
void ps5_video_recovery_note_failure(struct ps5_video_recovery *);
#endif
