/* API references (read before implementing; no prospero-win code copied):
 * SDL release-2.30.x-ps5 src/video/ps5/SDL_ps5keyboard.c:134-195
 * (foreground user/Open/Init), src/joystick/ps5/SDL_ps5joystick.c:346-421
 * (standard pad Open/Init), and prospero-win native/pw_hid_ps5.c:92-120
 * (mouse open parameters, record layout in pw_hid_ps5.h:17-24).
 * HID set differencing here deliberately avoids SDL's slot-order assumption. */
#include "ps5.h"
#include "guest_clock.h"
#include "pad_events.h"
#include "keyboard_state.h"
#include "ps5log.h"
#if PS5WL_PF
#include "pf.h"
#endif
#ifdef __FreeBSD__
#include "thread_priority.h"
#endif
#if PS5WL_PROFILE
#include "thread_profile.h"
#endif
#include "power.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
/* The Sony HID calls (sceMouseRead, sceKeyboardReadState, scePadReadState, sceUserService/SystemService queries) can block
 * for seconds: on R19 one did, for >3 s, inside the main loop, and presentation stalled with it.  With PS5WL_INPUT_THREAD=1
 * (the console build) a reader thread owns every SDK call and publishes snapshots; the compositor loop only ever consumes
 * them.  PS5WL_INPUT_THREAD=0 samples inside the poll timer (the lock-step host test of the mapping logic). */
#ifndef PS5WL_INPUT_THREAD
#define PS5WL_INPUT_THREAD 1
#endif
#ifndef PS5WL_INPUT_CORRELATION
#define PS5WL_INPUT_CORRELATION 0
#endif
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/interfaces/wlr_pointer.h>
/* What one SDK sampling pass observed (reader side), and what the loop consumes (see PS5WL_INPUT_THREAD). */
struct pad_snap {
 uint32_t epoch;                  /* odd = connected; changes across swaps even if snapshots collapse */
 struct ps5_pad_data state;
};
struct sdk_pad {
 int user, fd;
 uint32_t epoch;
 struct ps5_pad_vibration vibration;
};
struct guest_pad {
 uint32_t epoch;                  /* zero if not published in this guest */
 struct ps5wl_pad_state state;
 bool streaming;
 int error;
};
struct pad_feedback {
 uint32_t epoch;
 struct ps5_pad_vibration vibration;
};
struct input_snap {
 bool valid;                     /* at least one sampling pass is folded in */
 bool foreground;
 bool kb_read, kb_valid;         /* keyboard read attempted / returned a trustworthy sample */
 const char *kb_source;
 int kb_count; uint32_t kb_mods;
 bool kb_next[256];
 bool mouse_have;                /* the mouse was read (even with no records) */
 int dx, dy, wheel, tilt;
 uint32_t mouse_next; bool mouse_next_set;
 struct pad_snap pad[PS5WL_PAD_COUNT];
};
struct ps5_input {
 struct wlr_backend *backend;
 struct wl_display *display;
 struct wl_event_source *source;
 struct wlr_keyboard keyboard, pad_keyboard;
 struct wlr_pointer mouse, pad_pointer;
 int keyboard_fd, mouse_fd, user;
 struct sdk_pad sdk_pad[PS5WL_PAD_COUNT];
 uint32_t own_app_id;
 bool foreground;       /* the loop's view */
 bool sdk_foreground;   /* the sampler's view (reader-owned) */
 bool startup_user_valid;
 bool user_unresolved_logged;
 bool keys[256];
 uint32_t mouse_buttons, pad_buttons;
 struct guest_pad guest_pad[PS5WL_PAD_COUNT];
 bool guest_was_running;
 struct pad_feedback feedback[PS5WL_PAD_COUNT]; /* loop writes; reader copies under mu */
 uint64_t rumble_after;
 uint32_t primary_epoch;
 struct ps5_pad_data previous_pad;
 unsigned polls;       /* reader-owned: foreground / open cadence */
 /* ps5_input_revalidate (any thread) bumps request; the reader folds it in at the top of its next poll. */
 _Atomic unsigned revalidate_request;
 _Atomic bool revalidate_hard;
 unsigned revalidate_seen;      /* reader-owned */
 unsigned keyboard_errors, mouse_errors; /* reader-owned: consecutive failed reads */
 bool devices_dirty;            /* reader-owned: a handle was closed, reopen at the next discovery poll */
#if PS5WL_INPUT_THREAD
 pthread_t thread;
 pthread_mutex_t mu;
 int ready[2];                    /* one byte while shared holds an unread snapshot */
 pthread_cond_t exited;
 bool stop, thread_started, thread_exited;
 struct input_snap shared;       /* accumulated by the reader since the loop last consumed it */
#endif
#if PS5WL_PROFILE
 struct gpud_profile input_profile;
#endif
};
/* Compositor hooks (set once, before the backend starts): the exit chord asks the compositor to Quit instead of terminating it,
 * and while a compositor prompt is open the pad answers it (Cross = Enter, Circle = Escape) and moves nothing else. */
static struct ps5_input_hooks hooks;
void ps5_input_set_hooks(const struct ps5_input_hooks *h) { hooks = *h; }
static const struct wlr_keyboard_impl keyboard_impl = { .name = "ps5" };
static const struct wlr_pointer_impl pointer_impl = { .name = "ps5" };
/* USB HID keyboard usage -> Linux evdev, not XKB (+8 is applied by compositor). */
static const uint16_t hid_to_evdev[256] = {
 [4]=30,[5]=48,[6]=46,[7]=32,[8]=18,[9]=33,[10]=34,[11]=35,[12]=23,[13]=36,
 [14]=37,[15]=38,[16]=50,[17]=49,[18]=24,[19]=25,[20]=16,[21]=19,[22]=31,
 [23]=20,[24]=22,[25]=47,[26]=17,[27]=45,[28]=21,[29]=44,
 [30]=2,[31]=3,[32]=4,[33]=5,[34]=6,[35]=7,[36]=8,[37]=9,[38]=10,[39]=11,
 [40]=28,[41]=1,[42]=14,[43]=15,[44]=57,[45]=12,[46]=13,[47]=26,[48]=27,
 [49]=43,[50]=43,[51]=39,[52]=40,[53]=41,[54]=51,[55]=52,[56]=53,[57]=58,
 [58]=59,[59]=60,[60]=61,[61]=62,[62]=63,[63]=64,[64]=65,[65]=66,[66]=67,
 [67]=68,[68]=87,[69]=88,[70]=99,[71]=70,[72]=119,[73]=110,[74]=102,
 [75]=104,[76]=111,[77]=107,[78]=109,[79]=106,[80]=105,[81]=108,[82]=103,
 [83]=69,[84]=98,[85]=55,[86]=74,[87]=78,[88]=96,[89]=79,[90]=80,[91]=81,
 [92]=75,[93]=76,[94]=77,[95]=71,[96]=72,[97]=73,[98]=82,[99]=83,[100]=86,
 [101]=127,[102]=116,[103]=117,[104]=183,[105]=184,[106]=185,[107]=186,
 [108]=187,[109]=188,[110]=189,[111]=190,[112]=191,[113]=192,[114]=193,[115]=194,
 [224]=29,[225]=42,[226]=56,[227]=125,[228]=97,[229]=54,[230]=100,[231]=126
};
static uint64_t host_now_ns(void) {
 struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
 return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static uint32_t now_ms(void) {
 const uint64_t host_ns = host_now_ns();
 ps5_profile_input_event((uint32_t)(host_ns / 1000000ull));
 return (uint32_t)(ps5_guest_clock_from_host_ns(host_ns) / 1000000ull);
}
static void key(struct wlr_keyboard *keyboard, uint32_t code, bool down) {
 struct wlr_keyboard_key_event event = { .time_msec = now_ms(), .keycode = code,
 .update_state = true, .state = down ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED };
#if PS5WL_LOG_VERBOSE
 ps5log("input key device=%s evdev=%u state=%u", keyboard->base.name, code, down);
#endif
#if PS5WL_POWER
 ps5_power_activity();
#endif
 wlr_keyboard_notify_key(keyboard, &event);
}
static void motion(struct wlr_pointer *pointer, double dx, double dy) {
 if (dx == 0 && dy == 0) return;
 struct wlr_pointer_motion_event event = { .pointer = pointer, .time_msec = now_ms(),
 .delta_x = dx, .delta_y = dy, .unaccel_dx = dx, .unaccel_dy = dy };
#if PS5WL_POWER
 ps5_power_activity();
#endif
 wl_signal_emit_mutable(&pointer->events.motion, &event);
}
static void buttons(struct wlr_pointer *pointer, uint32_t old, uint32_t next) {
 static const uint32_t codes[] = {272, 273, 274};
 for (unsigned i = 0; i < 3; ++i) if ((old ^ next) & (1u << i)) {
  struct wlr_pointer_button_event event = { .pointer = pointer, .time_msec = now_ms(),
  .button = codes[i], .state = next & (1u << i) ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED };
#if PS5WL_LOG_VERBOSE
  ps5log("input pointer=%s button=%u state=%u", pointer->base.name, event.button, event.state);
#endif
#if PS5WL_POWER
  ps5_power_activity();
#endif
  wlr_pointer_notify_button(pointer, &event);
 }
}
static void axis(struct wlr_pointer *pointer, double delta, bool horizontal, bool wheel) {
 if (delta == 0) return;
 struct wlr_pointer_axis_event event = { .pointer = pointer, .time_msec = now_ms(),
 .source = wheel ? WL_POINTER_AXIS_SOURCE_WHEEL : WL_POINTER_AXIS_SOURCE_CONTINUOUS,
 .orientation = horizontal ? WL_POINTER_AXIS_HORIZONTAL_SCROLL : WL_POINTER_AXIS_VERTICAL_SCROLL,
 .relative_direction = WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL,
 .delta = delta, .delta_discrete = wheel ? (int)(delta / 15) * 120 : 0 };
#if PS5WL_POWER
 ps5_power_activity();
#endif
 wl_signal_emit_mutable(&pointer->events.axis, &event);
}
static uint32_t u32(const unsigned char *p) { uint32_t v; memcpy(&v, p, sizeof(v)); return v; }
static int32_t i32(const unsigned char *p) { int32_t v; memcpy(&v, p, sizeof(v)); return v; }
static uint64_t u64(const unsigned char *p) { uint64_t v; memcpy(&v, p, sizeof(v)); return v; }
static bool valid_user(int user) { return user >= 0 && user != 0xff; }

static void open_devices(struct ps5_input *in, const int users[PS5WL_PAD_COUNT]) {
 if (in->keyboard_fd >= 0 && in->mouse_fd >= 0) return;
 if (!in->startup_user_valid) {
  int foreground = -1;
  if (sceUserServiceGetForegroundUser(&foreground) != 0) foreground = -1;
  int user = foreground;
  if (!valid_user(foreground) && users) {
   user = -1;
   for (unsigned i = 0; i < PS5WL_PAD_COUNT; ++i) {
    if (!valid_user(users[i])) continue;
    if (valid_user(user) && user != users[i]) { user = -1; break; }
    user = users[i];
   }
  }
  if (valid_user(user) && user != in->user) {
   if (valid_user(foreground)) ps5log("input user resolved foreground=%#x", user);
   else ps5log("input user resolved foreground=%#x -> %#x (sole logged-in user)", foreground, user);
  }
  in->user = user;
  if (!valid_user(user)) {
   if (!in->user_unresolved_logged) {
    ps5log("input keyboard and mouse waiting for a PS5 profile to be selected");
    in->user_unresolved_logged = true;
   }
   return;
  }
 }
 if (in->keyboard_fd < 0) {
  uint64_t param = 0;
  in->keyboard_fd = sceKeyboardOpen(in->user, 0, 0, &param);
  ps5log("sceKeyboardOpen user=%#x handle=%#x", in->user, in->keyboard_fd);
 }
 if (in->mouse_fd < 0) {
  uint64_t param = 1;
  in->mouse_fd = sceMouseOpen(in->user, 0, 0, &param);
  if (in->mouse_fd < 0) { param = 0; in->mouse_fd = sceMouseOpen(in->user, 0, 0, &param); }
  ps5log("sceMouseOpen user=%#x handle=%#x merged=%llu",
   in->user, in->mouse_fd, (unsigned long long)param);
 }
}

static void sdk_rumble(struct sdk_pad *p, struct ps5_pad_vibration v) {
 if (p->fd < 0 || (p->vibration.large_motor == v.large_motor && p->vibration.small_motor == v.small_motor))
  return;
 p->vibration = v;
 int rc = scePadSetVibration(p->fd, &v);
 if (rc) ps5log("scePadSetVibration user=%#x rc=%#x", p->user, rc);
}

static void sdk_pad_close(struct sdk_pad *p) {
 if (p->fd >= 0) {
  sdk_rumble(p, (struct ps5_pad_vibration){0});
  scePadClose(p->fd);
  p->fd = -1;
 }
 if (p->epoch & 1) p->epoch++;
}

static bool listed_user(const int users[PS5WL_PAD_COUNT], int user) {
 for (unsigned i = 0; i < PS5WL_PAD_COUNT; ++i)
  if (users[i] == user) return true;
 return false;
}

static void discover_pads(struct ps5_input *in, int users[PS5WL_PAD_COUNT]) {
 if (users) {
  /* Keep a logged-in user's index through disconnections and list reordering.
   * The original foreground user wins player one when this app starts. */
  for (unsigned i = 0; i < PS5WL_PAD_COUNT; ++i) {
   struct sdk_pad *p = &in->sdk_pad[i];
   if (p->user >= 0 && !listed_user(users, p->user)) {
    sdk_pad_close(p);
    p->user = -1;
   }
  }
  for (unsigned i = 1; i < PS5WL_PAD_COUNT; ++i)
   if (users[i] == in->user) { users[i] = users[0]; users[0] = in->user; break; }
  for (unsigned i = 0; i < PS5WL_PAD_COUNT; ++i) {
   if (!valid_user(users[i])) continue;
   struct sdk_pad *vacant = NULL;
   bool known = false;
   for (unsigned j = 0; j < PS5WL_PAD_COUNT; ++j) {
    struct sdk_pad *p = &in->sdk_pad[j];
    if (p->user == users[i]) known = true;
    if (!vacant && p->user < 0) vacant = p;
   }
   if (!known && vacant) vacant->user = users[i];
  }
 } else if (in->polls == 1 && valid_user(in->user)) {
  /* A failed login-list query must not impersonate four logged-out users. */
  in->sdk_pad[0].user = in->user;
 }
 for (unsigned i = 0; i < PS5WL_PAD_COUNT; ++i) {
  struct sdk_pad *p = &in->sdk_pad[i];
  if (p->user < 0 || p->fd >= 0) continue;
  p->fd = scePadOpen(p->user, 0, 0, NULL);
  ps5log("scePadOpen player=%u user=%#x handle=%#x", i + 1, p->user, p->fd);
 }
}

static void sample_pad(struct sdk_pad *p, unsigned slot, struct pad_snap *out,
 const struct pad_feedback *feedback) {
 static const struct ps5_pad_color colors[PS5WL_PAD_COUNT] = {
  { 0, 64, 255, 255 }, { 255, 0, 0, 255 }, { 0, 255, 32, 255 }, { 255, 0, 160, 255 },
 };
 if (p->fd >= 0) {
  int rc = scePadReadState(p->fd, &out->state);
  if (rc) {
   ps5log("scePadReadState player=%u user=%#x rc=%#x", slot + 1, p->user, rc);
   sdk_pad_close(p);              /* discovery reopens invalid handles */
  } else if (!!out->state.connected != (p->epoch & 1)) {
   p->epoch++;
   if (out->state.connected) {
    int mode = scePadSetVibrationMode(p->fd, 2);
    int light = scePadSetLightBar(p->fd, &colors[slot]);
    ps5log("pad connected player=%u user=%#x vibration_mode=%#x light_bar=%#x", slot + 1, p->user, mode, light);
   } else {
    ps5log("pad disconnected player=%u user=%#x", slot + 1, p->user);
   }
  }
 }
 out->epoch = p->epoch;
 sdk_rumble(p, (p->epoch & 1) && p->epoch == feedback->epoch
  ? feedback->vibration : (struct ps5_pad_vibration){0});
}

static bool post_pad(struct ps5_input *in, unsigned slot, const struct ps5wl_pad_sample *sample) {
 struct guest_pad *p = &in->guest_pad[slot];
 struct ps5wl_pad_batches batches;
 struct ps5wl_pad_state saved = p->state;
 ps5wl_pad_events(&p->state, sample, &batches);
 for (unsigned i = 0; i < batches.count; ++i) {
  const struct ps5wl_pad_batch *b = &batches.batch[i];
  unsigned kind = b->kind == PS5WL_PAD_GAMEPAD ? ps5wl_pad_gamepad_kind(slot) : b->kind;
  int rc = hooks.guest_input(hooks.data, kind, b->event, b->count);
  if (rc < 0) {
   p->state = saved; /* Retry the complete edge on the next poll. */
   if (rc != p->error) ps5log("input guest pad player=%u kind=%u error=%d", slot + 1, kind, rc);
   p->error = rc;
   return false;
  }
 }
 if (batches.count) ps5_profile_input_event((uint32_t)(host_now_ns() / 1000000ull));
 p->error = 0;
 return true;
}

static bool release_pad(struct ps5_input *in, unsigned slot) {
 struct guest_pad *p = &in->guest_pad[slot];
 if (!p->streaming) return true;
 const struct ps5wl_pad_sample released = { .lx = 128, .ly = 128, .rx = 128, .ry = 128 };
 if (!post_pad(in, slot, &released)) return false;
 p->state = (struct ps5wl_pad_state){0};
 p->streaming = false;
 return true;
}

static bool set_guest_pad(unsigned slot, bool connected, struct guest_pad *p) {
 int rc = hooks.guest_pad_present(hooks.data, slot, connected);
 if (rc < 0 && rc != p->error)
  ps5log("input guest pad player=%u presence=%u error=%d", slot + 1, connected, rc);
 p->error = rc;
 return rc == 0;
}

static void apply_gamepad(struct ps5_input *in, unsigned slot, const struct pad_snap *snap, bool guest) {
 struct guest_pad *p = &in->guest_pad[slot];
 if (p->epoch && p->epoch != snap->epoch) {
  if (!release_pad(in, slot) || !set_guest_pad(slot, false, p)) return;
  p->epoch = 0;
 }
 if (!(snap->epoch & 1)) return;
 if (!p->epoch) {
  if (!set_guest_pad(slot, true, p)) return;
  p->epoch = snap->epoch;
 }
 if (!guest) {
  release_pad(in, slot);
  return;
 }
 const struct ps5_pad_data *pad = &snap->state;
 struct ps5wl_pad_sample sample = {
  .buttons = slot ? pad->buttons & ~PS5WL_PAD_TOUCH_PRESS : pad->buttons,
  .lx = pad->lx, .ly = pad->ly, .rx = pad->rx, .ry = pad->ry, .l2 = pad->l2, .r2 = pad->r2,
 };
 /* Only player 1 owns the compositor pointer and the single guest touchpad. */
 if (slot == 0) {
  sample.fingers = pad->touch.fingers;
  for (unsigned i = 0; i < 2; ++i) {
   sample.touch[i].x = pad->touch.touch[i].x;
   sample.touch[i].y = pad->touch.touch[i].y;
   sample.touch[i].id = pad->touch.touch[i].finger;
  }
 }
 p->streaming = true;
 post_pad(in, slot, &sample);
}

static void update_rumble(struct ps5_input *in, bool enabled) {
 struct pad_feedback next[PS5WL_PAD_COUNT] = {0};
 bool any = false;
 if (enabled && hooks.guest_pad_rumble)
  for (unsigned i = 0; i < PS5WL_PAD_COUNT; ++i) any |= in->guest_pad[i].epoch != 0;
 if (any) {
  const uint64_t now = host_now_ns();
  if (now < in->rumble_after) return;
  in->rumble_after = now + 16000000ull;
  struct ps5wl_pad_rumble rumble[PS5WL_PAD_COUNT];
  if (!hooks.guest_pad_rumble(hooks.data, rumble))
   for (unsigned i = 0; i < PS5WL_PAD_COUNT; ++i) {
    next[i].epoch = in->guest_pad[i].epoch;
    next[i].vibration = (struct ps5_pad_vibration){ rumble[i].strong >> 8, rumble[i].weak >> 8 };
   }
 } else {
  if (!in->rumble_after) return;
  in->rumble_after = 0;
 }
#if PS5WL_INPUT_THREAD
 pthread_mutex_lock(&in->mu);
#endif
 memcpy(in->feedback, next, sizeof(next));
#if PS5WL_INPUT_THREAD
 pthread_mutex_unlock(&in->mu);
#endif
}
struct hid_log {
 struct ps5_input *in;
 uint32_t mods;
 int count;
 const char *source;
};
static void hid_edge(void *data, unsigned usage, uint16_t code, bool down, bool send) {
 struct hid_log *log = data;
#if PS5WL_LOG_VERBOSE
 ps5log("input HID usage=%u evdev=%u state=%u mods=%#x count=%d source=%s",
  usage, code, down, log->mods, log->count, log->source);
#endif
 if (send) key(&log->in->keyboard, code, down);
}
/* A handle that fails this many consecutive reads (about a second at the 250 Hz poll) is dead, not merely idle:
 * close it and let discovery reopen it. */
#define INPUT_READ_ERRORS_BEFORE_REOPEN 250

/* Reader side of ps5_input_revalidate. Re-resolves the profile the devices open under (a profile can change while
 * the system UI is away) and asks for an immediate foreground query and discovery pass. A hard request, made once
 * the display was re-established (or the foreground profile changed), also drops the keyboard and mouse handles so
 * they are opened afresh. Pads keep
 * their handles: closing one is a guest-visible unplug, and a dead pad handle already fails its next read, which
 * closes it and reopens it (sample_pad). */
static void revalidate_devices(struct ps5_input *in, bool hard) {
 ps5log("input revalidate hard=%u: user=%#x keyboard=%#x mouse=%#x", hard, in->user, in->keyboard_fd, in->mouse_fd);
 int foreground = -1;
 const int user_rc = sceUserServiceGetForegroundUser(&foreground);
 if (user_rc == 0 && valid_user(foreground) && foreground != in->user) {
  /* The keyboard and mouse were opened under the old profile; the player-one pad follows in->user. */
  ps5log("input foreground user changed %#x -> %#x", in->user, foreground);
  in->user = foreground;
  hard = true;
 }
 if (hard) {
  if (in->keyboard_fd >= 0) { int rc = sceKeyboardClose(in->keyboard_fd); in->keyboard_fd = -1; ps5log("sceKeyboardClose rc=%#x", rc); }
  if (in->mouse_fd >= 0) { int rc = sceMouseClose(in->mouse_fd); in->mouse_fd = -1; ps5log("sceMouseClose rc=%#x", rc); }
  in->keyboard_errors = in->mouse_errors = 0;
 }
 in->startup_user_valid = false;
 in->user_unresolved_logged = false;
 in->devices_dirty = true;
 in->polls = 0;       /* the foreground query and device discovery both run on poll 0 */
}

/* SDK side: may block for seconds; touches no wlroots object and no compositor hook. */
static void sample_devices(struct ps5_input *in, struct input_snap *snap,
 const struct pad_feedback feedback[PS5WL_PAD_COUNT]) {
 memset(snap, 0, sizeof(*snap));
 snap->valid = true;
 {
  const unsigned request = atomic_load(&in->revalidate_request);
  if (request != in->revalidate_seen) {
   in->revalidate_seen = request;
   revalidate_devices(in, atomic_exchange(&in->revalidate_hard, false));
  }
 }
#if PS5WL_INPUT_CORRELATION && PS5WL_LOG_VERBOSE
 /* One host clock sample labels both SDK reads in this poll. SDK timestamps
  * are logged separately: their units/epoch need not match this clock. */
 const uint64_t trace_poll_ns = host_now_ns();
#endif
 if (in->polls % 250 == 0 && in->own_app_id) {
  int big_app = sceSystemServiceGetAppIdOfRunningBigApp();
  bool foreground = big_app > 0 && (uint32_t)big_app == in->own_app_id;
  if (in->sdk_foreground != foreground)
   ps5log("input foreground=%u big_app=%#x own_app=%#x", foreground, big_app, in->own_app_id);
  in->sdk_foreground = foreground;
 }
 snap->foreground = in->sdk_foreground;
 const unsigned poll = in->polls++;
 /* HID retries fall on pad discovery polls, so both use the same login list. */
 if (snap->foreground && poll % 125 == 0) {
  int users[PS5WL_PAD_COUNT] = { -1, -1, -1, -1 };
  int *logged_in = sceUserServiceGetLoginUserIdList(users) == 0 ? users : NULL;
  if (poll % 1250 == 0 || in->devices_dirty) {
   in->devices_dirty = false;
   open_devices(in, logged_in);
  }
  discover_pads(in, logged_in);
 }
 snap->kb_source = snap->foreground ? "unopened" : "background";
 if (in->keyboard_fd >= 0 && snap->foreground) {
  unsigned char state[96] = {0};
  int rc = sceKeyboardReadState(in->keyboard_fd, state);
  snap->kb_read = true;
  snap->kb_source = rc != 0 ? "read-error" : state[16] ? "sample" : "disconnected";
  if (rc == 0) in->keyboard_errors = 0;
  else if (++in->keyboard_errors == INPUT_READ_ERRORS_BEFORE_REOPEN) {
   int crc = sceKeyboardClose(in->keyboard_fd);
   ps5log("sceKeyboardReadState rc=%#x for %u polls: closed handle=%#x rc=%#x, reopening", rc, in->keyboard_errors, in->keyboard_fd, crc);
   in->keyboard_fd = -1; in->keyboard_errors = 0; in->devices_dirty = true;
  }
  if (rc == 0 && state[16]) {
   snap->kb_valid = true;
   snap->kb_count = i32(state + 20);
   snap->kb_mods = u32(state + 28);
   int count = snap->kb_count;
   if (count < 0) count = 0;
   if (count > 16) count = 16;
   for (int i = 0; i < count; ++i) {
    uint16_t usage;
    memcpy(&usage, state + 32 + i * 2, 2);
    if (usage < 256 && usage > 3) snap->kb_next[usage] = true;
   }
   for (int i = 0; i < 8; ++i) snap->kb_next[224 + i] = (snap->kb_mods & (1u << i)) != 0;
  }
  /* Failed reads, disconnection, or foreground loss have no trustworthy
   * held state. Release once; a valid foreground poll restores physical keys. */
 }
 if (!snap->foreground) {
  for (unsigned i = 0; i < PS5WL_PAD_COUNT; ++i)
   sdk_rumble(&in->sdk_pad[i], (struct ps5_pad_vibration){0});
  return;
 }
 if (in->mouse_fd >= 0) {
  unsigned char records[64 * 40] = {0};
  int count = sceMouseRead(in->mouse_fd, records, 64);
  if (count < 0) {
   if (++in->mouse_errors == INPUT_READ_ERRORS_BEFORE_REOPEN) {
    int crc = sceMouseClose(in->mouse_fd);
    ps5log("sceMouseRead rc=%#x for %u polls: closed handle=%#x rc=%#x, reopening", count, in->mouse_errors, in->mouse_fd, crc);
    in->mouse_fd = -1; in->mouse_errors = 0; in->devices_dirty = true;
   }
   count = 0;
  } else in->mouse_errors = 0;
  if (count > 64) count = 64;
  uint64_t newest = 0;
  snap->mouse_have = true;
#if PS5WL_INPUT_CORRELATION && PS5WL_LOG_VERBOSE
  uint32_t trace_buttons = 0;     /* diagnostics only: the loop owns the real button state */
  for (int i = 0; i < count; ++i) {
   const unsigned char *r = records + i * 40;
   if (!r[8]) continue;
   const int32_t mx = i32(r + 16), my = i32(r + 20);
   const int32_t mw = i32(r + 24), mt = i32(r + 28);
   const uint32_t mb = u32(r + 12) & 7;
   if (mx || my || mw || mt || mb != trace_buttons)
    ps5log("input-corr mouse poll_ns=%llu sdk_ts=%llu record=%d/%d dx=%d dy=%d wheel=%d tilt=%d buttons=%#x",
     (unsigned long long)trace_poll_ns, (unsigned long long)u64(r),
     i, count, mx, my, mw, mt, mb);
   trace_buttons = mb;
  }
#endif
  for (int i = 0; i < count; ++i) {
   const unsigned char *r = records + i * 40;
   if (!r[8]) { if (u64(r) >= newest) { newest = u64(r); snap->mouse_next = 0; snap->mouse_next_set = true; } continue; }
   snap->dx += i32(r + 16); snap->dy += i32(r + 20); snap->wheel += i32(r + 24); snap->tilt += i32(r + 28);
   if (u64(r) >= newest) { newest = u64(r); snap->mouse_next = u32(r + 12) & 7; snap->mouse_next_set = true; }
  }
 }
 for (unsigned i = 0; i < PS5WL_PAD_COUNT; ++i) {
  sample_pad(&in->sdk_pad[i], i, &snap->pad[i], &feedback[i]);
#if PS5WL_INPUT_CORRELATION && PS5WL_LOG_VERBOSE
  if (snap->pad[i].epoch & 1)
   ps5log("input-corr pad player=%u poll_ns=%llu sdk_ts=%llu fingers=%u", i + 1,
    (unsigned long long)trace_poll_ns, (unsigned long long)snap->pad[i].state.timestamp, snap->pad[i].state.touch.fingers);
#endif
 }
}
#if PS5WL_INPUT_THREAD
/* Fold one sampling pass into what the loop has not consumed yet: mouse motion adds up, the newest button state, keyboard
 * state and pad sample win. */
static void snap_merge(struct input_snap *acc, const struct input_snap *n) {
 acc->valid = true;
 acc->foreground = n->foreground;
 acc->kb_read = n->kb_read; acc->kb_valid = n->kb_valid; acc->kb_source = n->kb_source;
 acc->kb_count = n->kb_count; acc->kb_mods = n->kb_mods;
 memcpy(acc->kb_next, n->kb_next, sizeof(acc->kb_next));
 if (n->mouse_have) {
  acc->mouse_have = true;
  acc->dx += n->dx; acc->dy += n->dy; acc->wheel += n->wheel; acc->tilt += n->tilt;
  if (n->mouse_next_set) { acc->mouse_next = n->mouse_next; acc->mouse_next_set = true; }
 }
 if (n->foreground) memcpy(acc->pad, n->pad, sizeof(acc->pad));
}
static void *reader_main(void *arg) {
 struct ps5_input *in = arg;
 ps5_safety_thread_stack(4);
#ifdef __FreeBSD__
 ps5_ui_thread_priority("input");
#endif
 for (;;) {
#if PS5WL_PF
  ps5pf_thread_cpu_tick("comp-input");
#endif
  struct input_snap snap;
  struct pad_feedback feedback[PS5WL_PAD_COUNT];
  pthread_mutex_lock(&in->mu);
  bool stop = in->stop;
  memcpy(feedback, in->feedback, sizeof(feedback));
  pthread_mutex_unlock(&in->mu);
  if (stop) break;
  sample_devices(in, &snap, feedback); /* SDK calls can block; hold no loop mutex */
  pthread_mutex_lock(&in->mu);
  int wake_error = 0;
  if (!in->shared.valid) {
   const char ready = 1;
   ssize_t n;
   do n = write(in->ready[1], &ready, sizeof(ready)); while (n < 0 && errno == EINTR);
   if (n < 0) wake_error = errno;
  }
  snap_merge(&in->shared, &snap);
  pthread_mutex_unlock(&in->mu);
  if (wake_error) ps5log("input reader wake failed errno=%d", wake_error);
  const struct timespec pause = { .tv_nsec = 4000000 };
  nanosleep(&pause, NULL);
 }
 for (unsigned i = 0; i < PS5WL_PAD_COUNT; ++i) sdk_pad_close(&in->sdk_pad[i]);
 pthread_mutex_lock(&in->mu);
 in->thread_exited = true;
 pthread_cond_broadcast(&in->exited);
 pthread_mutex_unlock(&in->mu);
 return NULL;
}
#endif
/* Compositor loop side: the original per-poll processing, fed by one snapshot. */
static void apply_snapshot(struct ps5_input *in, const struct input_snap *snap) {
#if PS5WL_PROFILE
 const struct gpud_profile_stamp profile_start = gpud_profile_now();
#endif
 in->foreground = snap->foreground;
 const bool running = hooks.guest_running && hooks.guest_running(hooks.data);
 if (!running && in->guest_was_running) memset(in->guest_pad, 0, sizeof(in->guest_pad));
 in->guest_was_running = running;
 bool next[256] = {0};
 struct hid_log hid = { .in = in, .source = snap->kb_source, .count = snap->kb_count, .mods = snap->kb_mods };
 if (snap->kb_valid) memcpy(next, snap->kb_next, sizeof(next));
 /* Preserve observed raw HID usages; invalid-sample releases are labeled
  * separately so they cannot be mistaken for physical HID release evidence.
  * PrintScreen remains usage 70 / KEY_SYSRQ. */
 ps5wl_hid_reconcile(in->keys, next, hid_to_evdev, hid_edge, &hid);
 if (!in->foreground) {
  buttons(&in->mouse, in->mouse_buttons, 0); in->mouse_buttons = 0;
  buttons(&in->pad_pointer, in->pad_buttons, 0); in->pad_buttons = 0;
  for (unsigned i = 0; i < PS5WL_PAD_COUNT; ++i) release_pad(in, i);
  update_rumble(in, false);
  memset(&in->previous_pad, 0, sizeof(in->previous_pad));
  goto done;
 }
 if (snap->mouse_have) {
  const int dx = snap->dx, dy = snap->dy, wheel = snap->wheel, tilt = snap->tilt;
  const uint32_t next_buttons = snap->mouse_next_set ? snap->mouse_next : in->mouse_buttons;
  const bool changed = dx || dy || wheel || tilt || next_buttons != in->mouse_buttons;
  motion(&in->mouse, dx, dy); axis(&in->mouse, -wheel * 15, false, true);
  axis(&in->mouse, tilt * 15, true, true);
  buttons(&in->mouse, in->mouse_buttons, next_buttons); in->mouse_buttons = next_buttons;
#if PS5WL_LOG_VERBOSE
  if (dx || dy || wheel || tilt) ps5log("input mouse dx=%d dy=%d wheel=%d tilt=%d", dx, dy, wheel, tilt);
#endif
  if (changed)
   wl_signal_emit_mutable(&in->mouse.events.frame, &in->mouse);
 }
 const bool modal = hooks.modal && hooks.modal(hooks.data);
 const bool guest = running && !modal && hooks.guest_ready && hooks.guest_ready(hooks.data);
 if (running)
  for (unsigned i = 0; i < PS5WL_PAD_COUNT; ++i) apply_gamepad(in, i, &snap->pad[i], guest);
 update_rumble(in, guest);

 struct ps5_pad_data pad = {0};
 if (snap->pad[0].epoch & 1) pad = snap->pad[0].state;
 if (snap->pad[0].epoch != in->primary_epoch) {
  memset(&in->previous_pad, 0, sizeof(in->previous_pad));
  in->primary_epoch = snap->pad[0].epoch;
 }
#if PS5WL_INPUT_CORRELATION && PS5WL_LOG_VERBOSE
 if (pad.touch.fingers || in->previous_pad.touch.fingers)
  ps5log("input-corr pad applied sdk_ts=%llu connected=%u guest=%u modal=%u fingers=%u t0=%u,%u,%u t1=%u,%u,%u",
   (unsigned long long)pad.timestamp, pad.connected, guest, modal, pad.touch.fingers,
   pad.touch.touch[0].finger, pad.touch.touch[0].x, pad.touch.touch[0].y,
   pad.touch.touch[1].finger, pad.touch.touch[1].x, pad.touch.touch[1].y);
#endif
 if (modal || guest || !pad.connected) {
  if (in->pad_buttons) {
   buttons(&in->pad_pointer, in->pad_buttons, 0);
   in->pad_buttons = 0;
   wl_signal_emit_mutable(&in->pad_pointer.events.frame, &in->pad_pointer);
  }
 } else {
  /* Standalone: only the primary touch surface moves the compositor pointer. */
  if (pad.touch.fingers && in->previous_pad.touch.fingers &&
   pad.touch.touch[0].finger == in->previous_pad.touch.touch[0].finger)
   motion(&in->pad_pointer,
    ((int)pad.touch.touch[0].x - in->previous_pad.touch.touch[0].x) * 1.5,
    ((int)pad.touch.touch[0].y - in->previous_pad.touch.touch[0].y) * 1.5);
  uint32_t pressed = !!(pad.buttons & PS5WL_PAD_TOUCH_PRESS);
  buttons(&in->pad_pointer, in->pad_buttons, pressed);
  in->pad_buttons = pressed;
  wl_signal_emit_mutable(&in->pad_pointer.events.frame, &in->pad_pointer);
 }
 if (modal) {
  uint32_t edge = pad.buttons & ~in->previous_pad.buttons;
  if (edge & 0x4000) { key(&in->pad_keyboard, 28, true); key(&in->pad_keyboard, 28, false); }   /* Cross: Enter */
  if (edge & 0x2000) { key(&in->pad_keyboard, 1, true); key(&in->pad_keyboard, 1, false); }     /* Circle: Escape */
  if (edge & 0x8000) { key(&in->pad_keyboard, 33, true); key(&in->pad_keyboard, 33, false); } /* Square: F (Force off) */
 } else if ((pad.buttons & 9) == 9 && (in->previous_pad.buttons & 9) != 9) {
  ps5log("Options+Share: quit requested");
  if (hooks.quit_request) hooks.quit_request(hooks.data); else wl_display_terminate(in->display);
 }
 in->previous_pad = pad;
done: ;
#if PS5WL_PROFILE
 const struct gpud_profile_stamp profile_end = gpud_profile_now();
 gpud_profile_add(&in->input_profile, GPUD_POLL, profile_start, profile_end);
 gpud_profile_report(&in->input_profile, profile_end.wall_ns, 0);
#endif
}
void ps5_input_dispatch_pending(struct ps5_input *in) {
#if PS5WL_INPUT_THREAD
 PS5_SAFETY_MARK_CALLBACK("ps5_input_poll");
 pthread_mutex_lock(&in->mu);
 if (!in->shared.valid) {
  pthread_mutex_unlock(&in->mu);
  return;
 }
 /* Consuming before composition and consuming on fd readiness are the
  * same operation. Clear the wake while holding the publication lock so
  * we can never drain a later sample's wake. */
 char ready;
 while (read(in->ready[0], &ready, sizeof(ready)) < 0 && errno == EINTR) {}
 struct input_snap snap = in->shared;
 memset(&in->shared, 0, sizeof(in->shared));
 pthread_mutex_unlock(&in->mu);
 apply_snapshot(in, &snap);
#else
 (void)in;
#endif
}
#if PS5WL_INPUT_THREAD
static int input_ready(int fd, uint32_t mask, void *data) {
 (void)fd; (void)mask;
 ps5_input_dispatch_pending(data);
 return 0;
}
#else
static int poll_input(void *data) {
 PS5_SAFETY_MARK_CALLBACK("ps5_input_poll");
 struct ps5_input *in = data;
 struct input_snap snap;
 sample_devices(in, &snap, in->feedback);
 if (snap.valid) apply_snapshot(in, &snap);
 wl_event_source_timer_update(in->source, 4);
 return 0;
}
#endif
struct ps5_input *ps5_input_create(struct wlr_backend *backend, struct wl_display *display) {
 struct ps5_input *in = calloc(1, sizeof(*in)); if (!in) return NULL;
 in->backend = backend; in->display = display;
 in->keyboard_fd = in->mouse_fd = -1; in->user = 0xff;
 for (unsigned i = 0; i < PS5WL_PAD_COUNT; ++i)
  in->sdk_pad[i].user = in->sdk_pad[i].fd = -1;
 struct ps5_app_info app = {0};
 if (!sceKernelGetAppInfo(getpid(), &app)) in->own_app_id = app.app_id;
 in->foreground = in->sdk_foreground = true;
#if PS5WL_PROFILE
 static const char *const reasons[] = { "input-poll", "other", "other" };
 gpud_profile_init_reasons(&in->input_profile, "ps5wl-main-input", reasons);
#endif
 ps5log("sceUserServiceInitialize rc=%#x", sceUserServiceInitialize(NULL));
 int rc = sceUserServiceGetForegroundUser(&in->user);
 ps5log("input foreground user=%#x rc=%#x keyboard_init=%#x pad_init=%#x", in->user, rc, sceKeyboardInit(), scePadInit());
 if (rc != 0) in->user = -1;
 in->startup_user_valid = valid_user(in->user);
 Dl_info mouse_module = {0};
 int mouse_resolved = dladdr((void *)sceMouseInit, &mouse_module);
 ps5log("SDK native mouse import module=%s address=%p sceMouseInit rc=%#x",
  mouse_resolved && mouse_module.dli_fname ? mouse_module.dli_fname : "(dladdr unavailable)",
  (void *)sceMouseInit, sceMouseInit());
 wlr_keyboard_init(&in->keyboard, &keyboard_impl, "PS5 USB/Bluetooth keyboard");
 wlr_keyboard_init(&in->pad_keyboard, &keyboard_impl, "PS5 DualSense keys");
 wlr_pointer_init(&in->mouse, &pointer_impl, "PS5 USB/Bluetooth mouse");
 wlr_pointer_init(&in->pad_pointer, &pointer_impl, "PS5 DualSense pointer");
 struct wl_event_loop *loop = wl_display_get_event_loop(display);
#if PS5WL_INPUT_THREAD
 pthread_mutex_init(&in->mu, NULL); pthread_cond_init(&in->exited, NULL);
 in->ready[0] = in->ready[1] = -1;
 if (pipe(in->ready)) { ps5_input_destroy(in); return NULL; }
 for (unsigned i = 0; i < 2; ++i)
  if (fcntl(in->ready[i], F_SETFL, O_NONBLOCK) < 0 ||
      fcntl(in->ready[i], F_SETFD, FD_CLOEXEC) < 0) {
   ps5_input_destroy(in);
   return NULL;
  }
 in->source = wl_event_loop_add_fd(loop, in->ready[0], WL_EVENT_READABLE, input_ready, in);
#else
 in->source = wl_event_loop_add_timer(loop, poll_input, in);
#endif
 if (!in->source) { ps5_input_destroy(in); return NULL; }
 return in;
}
void ps5_input_revalidate(struct ps5_input *in, const char *reason, bool hard) {
 ps5log("input revalidate requested: %s hard=%u", reason, hard);
 if (hard) atomic_store(&in->revalidate_hard, true);
 atomic_fetch_add(&in->revalidate_request, 1);
}
void ps5_input_start(struct ps5_input *in) {
 wl_signal_emit_mutable(&in->backend->events.new_input, &in->keyboard.base);
 wl_signal_emit_mutable(&in->backend->events.new_input, &in->pad_keyboard.base);
 wl_signal_emit_mutable(&in->backend->events.new_input, &in->mouse.base);
 wl_signal_emit_mutable(&in->backend->events.new_input, &in->pad_pointer.base);
 ps5log("input enumerated keyboard mouse DualSense-keyboard DualSense-pointer sample=250Hz");
#if PS5WL_INPUT_THREAD
 if (pthread_create(&in->thread, NULL, reader_main, in)) ps5log("input reader thread failed: SDK input unavailable");
 else { in->thread_started = true; pthread_detach(in->thread); ps5log("input reader thread started (SDK HID calls off the main loop)"); }
#else
 wl_event_source_timer_update(in->source, 4);
#endif
}
void ps5_input_destroy(struct ps5_input *in) {
 if (!in) return;
 if (in->source) wl_event_source_remove(in->source);
#if PS5WL_INPUT_THREAD
 if (in->thread_started) {
  /* Never wait on a blocked SDK call: give the reader a second to notice the stop flag, otherwise leave it (and the
   * state it reads) alone rather than freeing memory under it. */
  struct timespec until; clock_gettime(CLOCK_REALTIME, &until); until.tv_sec += 1;
  pthread_mutex_lock(&in->mu);
  in->stop = true;
  while (!in->thread_exited && pthread_cond_timedwait(&in->exited, &in->mu, &until) == 0) {}
  bool exited = in->thread_exited;
  pthread_mutex_unlock(&in->mu);
  if (!exited) { ps5log("input reader thread blocked in an SDK call at shutdown; leaving it"); return; }
 }
 for (unsigned i = 0; i < 2; ++i)
  if (in->ready[i] >= 0) close(in->ready[i]);
 pthread_cond_destroy(&in->exited);
 pthread_mutex_destroy(&in->mu);
#else
 for (unsigned i = 0; i < PS5WL_PAD_COUNT; ++i) sdk_pad_close(&in->sdk_pad[i]);
#endif
 if (in->keyboard_fd >= 0) sceKeyboardClose(in->keyboard_fd);
 if (in->mouse_fd >= 0) sceMouseClose(in->mouse_fd);
 wlr_keyboard_finish(&in->keyboard); wlr_keyboard_finish(&in->pad_keyboard);
 wlr_pointer_finish(&in->mouse); wlr_pointer_finish(&in->pad_pointer);
 free(in);
}
