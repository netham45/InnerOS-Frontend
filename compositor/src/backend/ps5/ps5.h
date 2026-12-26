/* PS5 ABI declarations transcribed from ps5-payload-dev/SDL release-2.30.x-ps5
 * SDL_ps5video.h and SDL_ps5joystick.h; mouse ABI from prospero-win pw_hid_ps5.c. */
#ifndef PS5WL_PS5_H
#define PS5WL_PS5_H
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>
struct kevent;
#include <wayland-server-core.h>
#include <wlr/backend.h>
struct ps5_video_buffer { void *data; uint64_t reserved[3]; };
struct ps5_video_resolution_status;
struct ps5_video_attr { uint8_t reserved[80]; };
int sceSystemServiceHideSplashScreen(void);
/* Buffers are not SDK-typed here: layouts are in sysevent.h. */
int sceSystemServiceGetStatus(void *status);
int sceSystemServiceReceiveEvent(void *event);
int sceSystemServiceEnableSuspendNotification(void);
int sceSystemServiceDisableSuspendNotification(void);
int sceSystemServiceDeclareReadyForSuspend(void);
/* Payload Manager v0.5.2 src/process_mgr.c; natural SDK alignment. */
struct ps5_app_info {
 uint32_t app_id; uint64_t unknown1; char title_id[14]; char unknown2[0x3c];
};
int sceKernelGetAppInfo(pid_t, struct ps5_app_info *);
int sceSystemServiceGetAppIdOfRunningBigApp(void);
int sceSystemServiceLoadExec(const char *, const char **);
/* Full-pool allocator/query ABI: Mesa PS5 ps5_sce.h:46-53. */
int64_t sceKernelGetDirectMemorySize(void);
int sceKernelAvailableDirectMemorySize(int64_t, int64_t, size_t, int64_t *, size_t *);
int sceKernelAllocateDirectMemory(int64_t, int64_t, size_t, size_t, int, int64_t *);
int sceKernelMapDirectMemory(void **, size_t, int, int, intptr_t, size_t);
int sceKernelReleaseDirectMemory(intptr_t, size_t);
int sceKernelMunmap(void *, size_t);
int sceKernelCreateEqueue(struct kevent **, const char *);
int sceKernelWaitEqueue(struct kevent *, struct kevent *, int, int *, unsigned *);
int sceKernelDeleteEqueue(struct kevent *);
int sceVideoOutOpen(int, int, int, const void *);
int sceVideoOutClose(int);
int sceVideoOutGetResolutionStatus(int, struct ps5_video_resolution_status *);
struct ps5_video_output_status;
int sceVideoOutGetOutputStatus(int, struct ps5_video_output_status *);
int sceVideoOutIsOutputSupported(int, uint64_t mode, const void *options, void *reserved, uint64_t reserved1);   /* 10.60: the last two must be 0 */
int sceVideoOutConfigureOutput(int, uint64_t mode, const void *options, void *reserved, uint64_t reserved1);
int sceVideoOutWaitVblank(int);
int sceVideoOutAddFlipEvent(struct kevent *, int, void *);
int sceVideoOutSetFlipRate(int, int);
int sceVideoOutSubmitFlip(int, int, uint32_t, int64_t);
/* PS5_Vulkan driver/ps5vk_private.h:1718-1721,1998ff: 16 u64 words,
 * status[3] is the marker of the latest displayed flip (not PS4's struct). */
int sceVideoOutGetFlipStatus(int, void *);
void sceVideoOutSetBufferAttribute2(struct ps5_video_attr *, uint64_t, uint32_t,
 uint32_t, uint32_t, uint64_t, uint32_t, uint64_t);
int sceVideoOutRegisterBuffers2(int, int, int, struct ps5_video_buffer *, int,
 struct ps5_video_attr *, int, void *);
int sceVideoOutUnregisterBuffers(int handle, int set_index);
int sceUserServiceInitialize(void *);
int sceUserServiceGetForegroundUser(int *);
int sceUserServiceGetLoginUserIdList(int users[4]);
int sceKeyboardInit(void);
int sceKeyboardOpen(int, int, int, void *);
int sceKeyboardClose(int);
int sceKeyboardReadState(int, void *);
int sceMouseInit(void);
int sceMouseOpen(int, int, int, void *);
int sceMouseRead(int, void *, int);
int sceMouseClose(int);
struct ps5_pad_touch { uint16_t x, y; uint8_t finger, pad[3]; };
struct ps5_pad_data {
 uint32_t buttons;
 uint8_t lx, ly, rx, ry, l2, r2;
 uint16_t padding;
 float quat[4], vel[3], accel[3];
 struct { uint8_t fingers, pad[3]; uint32_t reserved; struct ps5_pad_touch touch[2]; } touch;
 uint8_t connected;
 uint64_t timestamp;
 uint8_t ext[16], count, unknown[15];
};
int scePadInit(void);
/* libSceMbus, which scePadInit initialises.  1 = this process may use the controllers a PS5 title is otherwise refused (a DualShock 4):
 * the system then neither disables their port for it nor posts the "cannot use" message.  Per process; the system applies it at once. */
int sceMbusSetHidPermittedUsableMode(int mode);
int scePadOpen(int, int, int, void *);
int scePadClose(int);
int scePadReadState(int, struct ps5_pad_data *);
int scePadGetDeviceId(int, int *);
int scePadGetDeviceInfo(int, void *);           /* fills a record of at most PS5WL_PAD_INFO_BYTES (pad_model.h) */
int sceVideoOutGetHdmiRawEdid_(void *, size_t); /* size must be PS5WL_RAW_EDID_BYTES (display_id.h) */
struct ps5_pad_color { uint8_t r, g, b, a; };
struct ps5_pad_vibration { uint8_t large_motor, small_motor; };
int scePadSetLightBar(int, const struct ps5_pad_color *);
int scePadSetVibrationMode(int, int);
int scePadSetVibration(int, const struct ps5_pad_vibration *);
/* First physical input event -> next newly committed VideoOut frame.
 * The backend does not count idle re-flips as new input presentation. */
void ps5_profile_input_event(uint32_t event_ms);
struct wlr_backend *ps5_backend_create(struct wl_display *display);
/* Apply an already-sampled input batch before building a frame. */
void ps5_backend_dispatch_input(struct wlr_backend *);
/* Host-memory render completion (render_wait.h). Attach the renderer and the report that runs on the dispatch thread once a
 * commit's render completed and its flip was submitted; NULL renderer detaches (stops the waiter: call before destroying the
 * renderer). render_done_pending: the current commit's report has not run yet. */
struct wlr_renderer;
void ps5_backend_set_render(struct wlr_backend *, struct wlr_renderer *, void (*render_done)(void *data, uint32_t commit_seq), void *data);
bool ps5_backend_render_done_pending(struct wlr_backend *);
/* Called on the dispatch thread when a guest scanout frame arrives, before
 * scheduling its render, to avoid occupying VideoOut with an idle re-flip. */
void ps5_backend_guest_present(struct wlr_backend *);
/* Set once, before ps5_backend_create. The guest's written data goes to its disks; freeze: and its filesystems stay clean there until the
 * next call without freeze. Called on the system event thread (sysevent.h); timeout_ms 0 = only start it. */
void ps5_backend_set_storage_hook(void (*storage)(void *data, bool freeze, unsigned timeout_ms), void *data);
/* VideoOut's real CLOCK_MONOTONIC flip-completion time, reported on dispatch. */
void ps5_backend_set_vblank(struct wlr_backend *, void (*notify)(void *, uint64_t), void *);
/* Frame watchdog (zc_scanout.c's 50 ms timer, dispatch thread): reports once a commit/flip that has been pending for 100 ms, with the stage and the thread it waits on. */
bool ps5_backend_stall_report(struct wlr_backend *, uint64_t now_ns);
/* FL1: the "fe: flip ..." line (SubmitFlip count/failures/slowest, pending flip and its age, equeue timeouts, submit-to-event latency, zero-copy
 * image ledger). Lock-free relaxed reads: callable from any thread, e.g. the beacon. Returns snprintf's length. */
int ps5_backend_flip_line(char *buf, size_t n);
struct wlr_allocator;
struct wlr_renderer;
struct wlr_allocator *ps5_allocator_create(struct wlr_backend *);
struct wlr_renderer *ps5_renderer_create(bool *gpu);
/* Call after dispatch stops and before freeing any renderer-owned memory. */
bool ps5_renderer_drain(struct wlr_renderer *renderer);
void ps5_renderer_finish(void);
struct ps5_input;
struct ps5wl_pad_event;
struct ps5wl_pad_rumble;
struct ps5_input_hooks {
 /* Compositor loop (data is the compositor's): */
 void (*quit_request)(void *data);   /* Options+Share (edge): ask the compositor to Quit; NULL terminates the display */
 bool (*modal)(void *data);          /* true while a compositor prompt is open: Cross = Enter, Circle = Escape */
 void (*key_action)(void *data, unsigned chords);  /* the guest owns the keyboard and a key press the compositor reserves (Ctrl+Alt+Backspace,
                                      * Alt/Logo+Esc: PS5WL_LANE_CHORD_QUIT; Logo+Tab/F1: PS5WL_LANE_CHORD_CYCLE) was taken from it */
 void *data;
 /* INPUT thread: the quit chord (Options+Share, the keyboard's quit chord) was pressed and the compositor loop applied no input for 1.5 s (it is stuck in a GPU
  * call and cannot show its prompt): quit now, as a plain Quit, without the prompt. */
 void (*quit_direct)(void *data);
 /* The guest lane (guest_lane.h), on the INPUT thread: they post to the core and read nothing of the compositor's.  Negative errno = not
  * delivered.  lane_post kinds are PS5WL_PAD_* (the core's LKL_INPUT_* numbering). */
 int (*lane_post)(unsigned kind, const struct ps5wl_pad_event *, unsigned count);
 int (*lane_pad_present)(unsigned slot, bool connected, const char *name);    /* name: the model (NULL = unknown) */
 int (*lane_pad_rumble)(struct ps5wl_pad_rumble *rumble);
 /* Player `slot`'s DualShock 4 on Bluetooth (`addr` from the pad library's device record) gets these levels through the core, which
  * writes them to the Bluetooth stack itself.  Negative errno = not taken (the caller uses scePadSetVibration). */
 int (*pad_ds4_rumble)(unsigned slot, uint64_t addr, uint8_t large, uint8_t small);
};
/* Who owns the native input right now.  The compositor loop publishes it whenever it changes (focus, prompt, session state) as one atomic word (it never
 * waits for the input thread); the input thread applies it before it samples again, and a device that stops being the guest's is released in the guest
 * before any further event of it is posted.  Any thread, cheap. */
struct ps5_input_route {
 bool running;       /* a guest session is alive: gamepad hot-plug reaches it, focused or not */
 bool pointer;       /* the guest's window is focused and no compositor prompt is up: the mouse goes straight to it */
 bool keyboard;      /* ... the keyboard */
 bool pad;           /* ... the DualSense streams to it */
 unsigned toplevels; /* mapped toplevels (Logo+Tab cycles between two or more) */
};
void ps5_input_set_route(const struct ps5_input_route *);
void ps5_input_set_hooks(const struct ps5_input_hooks *);
struct ps5_input *ps5_input_create(struct wlr_backend *, struct wl_display *);
void ps5_input_start(struct ps5_input *);
void ps5_input_dispatch_pending(struct ps5_input *);
/* True once per burst of input (the display thread ticks the console's power timer for it; the input thread and the loop only set the flag). Any thread. */
bool ps5_input_take_activity(struct ps5_input *);
void ps5_input_destroy(struct ps5_input *);
/* The system state may have changed under us (system event, display re-established): re-resolve the foreground
 * profile and re-discover devices now, off the normal 5 s cadence. hard: also reopen the keyboard and mouse. Any thread. */
void ps5_input_revalidate(struct ps5_input *, const char *reason, bool hard);
struct ps5_capture;
/* Snapshot variant: the serving thread copies the scanout (snap_bytes) once; a thread of its own encodes the copy (the PNG takes about a second). */
struct ps5_capture *ps5_capture_listen_snapshot(unsigned, unsigned, size_t, void (*)(void *, void *),
 uint32_t (*)(const void *, void *, unsigned, unsigned), void *);
struct ps5_capture *ps5_capture_create(struct wl_event_loop *, unsigned, unsigned,
 uint32_t (*)(void *, unsigned, unsigned), void *);
void ps5_capture_destroy(struct ps5_capture *);
/* Without a wl loop: the caller polls ps5_capture_fd and calls ps5_capture_serve when it is readable (the display thread does), until that returns false: the socket is dead. */
struct ps5_capture *ps5_capture_listen(unsigned, unsigned, uint32_t (*)(void *, unsigned, unsigned), void *);
int ps5_capture_fd(const struct ps5_capture *);
bool ps5_capture_serve(struct ps5_capture *);
void ps5_autostart(void);
int ps5_safety_init(struct wl_event_loop *);
int ps5_safety_thread_stack(unsigned);
/* Main-thread callbacks only. Restore the saved marker on exit so a nested
 * frame/Wayland callback cannot hide its caller. NULL denotes unmarked work. */
struct ps5_safety_marker { const char *phase; long entered_ms; };
struct ps5_safety_marker ps5_safety_marker_enter(const char *phase);
void ps5_safety_marker_leave(struct ps5_safety_marker previous);
/* Callback exits (including early returns) must restore the enclosing phase. */
static inline void ps5_safety_marker_cleanup(struct ps5_safety_marker *marker) {
 ps5_safety_marker_leave(*marker);
}
#define PS5_SAFETY_MARK_CALLBACK(name) \
 struct ps5_safety_marker ps5_callback_marker \
 __attribute__((cleanup(ps5_safety_marker_cleanup))) = ps5_safety_marker_enter(name)
void ps5_safety_grace(unsigned timeout_ms);
/* Bound the asynchronous session worker's startup phase without extending
 * an existing validation deadline; restore that deadline at completion. */
long ps5_safety_phase_begin(unsigned timeout_ms);
bool ps5_safety_phase_end(long normal_deadline); /* true: watchdog deferred exit during startup */
void ps5_safety_boot_begin(void);
void ps5_safety_boot_end(void);
void ps5_safety_guest_printk(void);
void ps5_safety_wait_boot_halt(void);
void ps5_safety_video(int);
int ps5_safety_close(void);
#if PS5WL_TEST_SECONDS > 0
int ps5_fault_init(void);
void ps5_fault_capture(const void *machine, int signal);
#endif
void ps5_safety_identify(void);
_Noreturn void ps5_process_exit(int);
#endif
