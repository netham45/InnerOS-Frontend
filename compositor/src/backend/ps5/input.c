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
#include "guest_lane.h"
#include "pad_model.h"
#include "input_latency.h"
#include "../../keyroute.h"
#include "ps5log.h"
#if PS5WL_PF
#include "pf.h"
#endif
#ifdef __FreeBSD__
#include "thread_priority.h"
#endif
#include "../../thread_hb.h"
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
 * (the console build) a reader thread, at real-time priority, owns every SDK call; the compositor loop only ever consumes what the
 * thread leaves for it.  What the guest owns (guest_lane.h: keyboard, mouse, pads while its window is focused) the thread posts to the
 * core itself, straight after the SDK sample: it never passes the compositor loop, which renders, flips and drains gpud, nor the
 * core's GPU worker.  PS5WL_INPUT_THREAD=0 samples inside the poll timer (the lock-step host test of the mapping logic). */
#ifndef PS5WL_INPUT_THREAD
#define PS5WL_INPUT_THREAD 1
#endif
#ifndef PS5WL_INPUT_CORRELATION
#define PS5WL_INPUT_CORRELATION 0
#endif
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/interfaces/wlr_pointer.h>
/* What one SDK sampling pass observed (reader side). */
struct pad_snap {
 uint32_t epoch;                  /* odd = connected; changes across swaps even if snapshots collapse */
 const char *name;                /* pad_model.h: the connected model, NULL = unknown */
 struct ps5_pad_data state;
};
struct sdk_pad {
 int user, fd;
 uint32_t epoch;
 const char *name;
 unsigned idle_polls;             /* polls without a connected pad */
 int idle_device;                 /* the device id last logged while not connected */
 int idle_rc;                     /* and what asking for it returned */
 bool privileged;                 /* this pad reports only to a privileged reader */
 unsigned probe_polls;            /* polls without a connected pad, for the privileged look */
 int probe_rc, probe_read_rc;     /* what the last privileged look returned, logged on change */
 bool probe_connected;
 uint32_t data_seen;              /* the last sample logged of a privileged pad */
 unsigned data_logs;
 struct ps5_pad_vibration vibration;
 /* A DualShock 4 on Bluetooth: Sony's pad driver keeps its motors at zero for a PS5 app, so its rumble goes through the core
  * (hooks.pad_ds4_rumble), which writes it to the Bluetooth stack itself.  0 = scePadSetVibration. */
 uint64_t ds4_addr;
 unsigned player;
 uint64_t ds4_sent_ns;            /* when the core last took (or was asked for) this pad's levels */
 int ds4_rc;                      /* what the core last answered, logged on change */
};
/* Running motors are told to the core again this often: it stops them when it hears nothing for 2 s (core/target/ps5/ps5_bthid.c). */
#define DS4_RUMBLE_RENEW_NS 500000000ull
struct pad_feedback {
 uint32_t epoch;
 struct ps5_pad_vibration vibration;
};
struct raw_sample {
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
/* A key or button edge the guest does not own, for the compositor loop, in the order the SDK showed it. */
#define EDGE_KEY 0
#define EDGE_BUTTON 1
struct input_edge { uint16_t code; uint8_t kind, down; };   /* code: evdev key / mouse button bit (0 left, 1 right, 2 middle) */
#define EDGE_MAX 256
#define EDGE_PRESS_MAX 192       /* a press that finds the queue this full is dropped, so the release of every press already queued fits */
/* What the compositor loop applies: the residue of the polls since it last looked (see PS5WL_INPUT_THREAD).  Pointer motion adds up, the
 * edges queue in order, the newest pad sample wins. */
struct input_snap {
 bool valid;
 bool foreground;
 bool activity;                  /* input the guest lane took (the loop only ticks the power timer for it) */
 bool edges_lost;                /* the queue overflowed while the loop was away: it releases whatever it holds down */
 unsigned chords;                /* PS5WL_LANE_CHORD_*: compositor key chords the guest lane took from the keyboard */
 uint64_t sampled_ns;            /* host clock when the oldest poll in here was sampled (the loop's apply delay) */
 bool mouse_have;
 int dx, dy, wheel, tilt;
 unsigned nedges;
 struct input_edge edges[EDGE_MAX];
 struct pad_snap pad[PS5WL_PAD_COUNT];
};
struct ps5_input {
 struct wlr_backend *backend;
 struct wl_display *display;
 struct wl_event_source *source;
 struct wlr_keyboard keyboard, pad_keyboard;
 struct wlr_pointer mouse, pad_pointer;
 int keyboard_fd, mouse_fd, user;
 int listed_users[PS5WL_PAD_COUNT];  /* the login list as last logged (reader-owned) */
 struct sdk_pad sdk_pad[PS5WL_PAD_COUNT];
 uint32_t own_app_id;
 bool foreground;       /* the loop's view */
 bool sdk_foreground;   /* the sampler's view (reader-owned) */
 bool startup_user_valid;
 bool user_unresolved_logged;
 /* compositor-loop-owned: what it has delivered to its own clients */
 bool key_down[PS5WL_KEY_LIMIT];
 uint32_t mouse_buttons, pad_buttons;
 struct ps5wl_lane_route route;  /* the loop's copy of the route it published (ps5_input_set_route) */
 _Atomic uint64_t route_request;  /* the route the compositor wants (pack_route; 0: none yet): the reader applies it at the top of its next poll */
 uint64_t route_applied;          /* reader-owned */
 _Atomic bool route_pad;          /* in->route.pad for the loop's apply_snapshot */
 _Atomic bool activity_flag;      /* input happened: the display thread ticks the console's power timer (ps5_input_take_activity) */
 _Atomic uint64_t quit_req_ns, w_applied_ns;   /* a quit chord the reader saw / the last time the loop applied a snapshot */
 uint32_t chord_prev_buttons;     /* reader-owned */
 uint32_t primary_epoch;
 struct ps5_pad_data previous_pad;
 /* sampler-owned (the reader thread; the poll timer without PS5WL_INPUT_THREAD) */
 bool held[256];                 /* HID usages down at the last poll */
 uint32_t mouse_sdk;             /* the SDK's mouse buttons at the last poll */
 struct pad_feedback feedback[PS5WL_PAD_COUNT];
 struct pad_snap published_pad[PS5WL_PAD_COUNT];   /* what the loop last got, to tell a poll with nothing new */
 bool published_any, published_foreground;
 unsigned polls;       /* foreground / open cadence */
 uint64_t stats_due_ns;
 uint64_t activity_pub_ns;     /* when the loop last got the power-timer tick for input the guest lane took */
 /* the guest lane (guest_lane.h) and the one lock around it: the reader polls under it, the loop takes it only to publish a route */
 struct ps5wl_lane lane;
 pthread_mutex_t lane_mu;
 /* ps5_input_revalidate (any thread) bumps request; the reader folds it in at the top of its next poll. */
 _Atomic unsigned revalidate_request;
 _Atomic bool revalidate_hard;
 unsigned revalidate_seen;      /* reader-owned */
 unsigned keyboard_errors, mouse_errors; /* reader-owned: consecutive failed reads */
 bool devices_dirty;            /* reader-owned: a handle was closed, reopen at the next discovery poll */
 struct ps5_input_lat lat[PS5_INPUT_STAGES];
 atomic_ullong posts_window, applied_window;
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
 * while a compositor prompt is open the pad answers it (Cross = Enter, Circle = Escape) and moves nothing else, and the lane_*
 * calls are how the input thread reaches the guest (they run on that thread and touch no compositor state). */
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
 if (p->fd < 0)
  return;
 const bool same = p->vibration.large_motor == v.large_motor && p->vibration.small_motor == v.small_motor;
 if (p->ds4_addr && hooks.pad_ds4_rumble) {
  /* Not scePadSetVibration as well: each call makes Sony's driver send its own zero motors over the core's. */
  const uint64_t now = host_now_ns();
  if (same && ((!v.large_motor && !v.small_motor) || now - p->ds4_sent_ns < DS4_RUMBLE_RENEW_NS))
   return;
  const int rc = hooks.pad_ds4_rumble(p->player, p->ds4_addr, v.large_motor, v.small_motor);
  if (rc != p->ds4_rc) {
   ps5log("pad player=%u user=%#x DualShock 4 %012llx: the core %s its rumble %02x/%02x (%d)", p->player + 1, p->user,
    (unsigned long long)p->ds4_addr, rc ? "refused" : "took", v.large_motor, v.small_motor, rc);
   p->ds4_rc = rc;
  }
  if (rc == 0 || rc == -ENODEV) {
   /* -ENODEV: the core does not list this controller as a connected DualShock 4 (yet): asked again at the next renewal */
   p->vibration = v;
   p->ds4_sent_ns = now;
   return;
  }
  p->ds4_addr = 0;                /* this core cannot (an older one, or no Bluetooth facts): as before */
 }
 if (same)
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
  p->privileged = false;
  p->probe_polls = 0;
  p->ds4_addr = 0;
  p->ds4_rc = 0;
 }
 if (p->epoch & 1) p->epoch++;
}

static bool listed_user(const int users[PS5WL_PAD_COUNT], int user) {
 for (unsigned i = 0; i < PS5WL_PAD_COUNT; ++i)
  if (users[i] == user) return true;
 return false;
}

/* The system decides what a controller's port allows when the permit is made (and when the controller connects), and the core makes
 * a DualShock 4 permittable only after the system has registered it.  So while a player's pad is not connected the permit is repeated,
 * which makes the system look at its ports again. */
static void repeat_ds4_permit(const struct ps5_input *in) {
 for (unsigned i = 0; i < PS5WL_PAD_COUNT; ++i) {
  const struct sdk_pad *p = &in->sdk_pad[i];
  if (p->fd >= 0 && !(p->epoch & 1)) {
   const int rc = sceMbusSetHidPermittedUsableMode(1);
   if (rc) ps5log("DualShock 4 permit rc=%#x", rc);
   return;
  }
 }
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

/* Which model just connected.  Logged for every connect, with what the library answered.  `ds4_addr` (may be NULL): the Bluetooth
 * address of a DualShock 4 on Bluetooth, else 0. */
static const char *identify_pad(const struct sdk_pad *p, unsigned slot, unsigned connected, uint64_t *ds4_addr) {
 uint8_t info[PS5WL_PAD_INFO_BYTES] = {0};
 int device = -1;
 const int id_rc = scePadGetDeviceId(p->fd, &device);
 const int info_rc = id_rc ? id_rc : scePadGetDeviceInfo(device, info);
 const struct ps5wl_pad_ids ids = info_rc ? (struct ps5wl_pad_ids){0} : ps5wl_pad_info_ids(info);
 const char *name = ps5wl_pad_model_name(ids);
 const uint64_t bt = info_rc ? 0 : ps5wl_pad_info_bt_addr(info);
 ps5log("pad model player=%u user=%#x connected=%u id_rc=%#x device=%#x info_rc=%#x vendor=%04x product=%04x transport=%u bt=%012llx name=%s",
  slot + 1, p->user, connected, id_rc, device, info_rc, ids.vendor, ids.product, info[0], (unsigned long long)bt,
  name ? name : "(unknown: guest shows InnerOS Controller)");
 if (ds4_addr) *ds4_addr = ps5wl_pad_is_ds4(ids) ? bt : 0;
 return name;
}

/* A controller the library knows about but does not report as connected (a model this app is refused) is never published to the
 * guest: say so once per device, looking about every 4 s. */
static void report_unconnected_pad(struct sdk_pad *p, unsigned slot) {
 int device = -1;
 if (p->idle_polls++ % 1024) return;
 const int rc = scePadGetDeviceId(p->fd, &device);
 if (device == p->idle_device && rc == p->idle_rc && p->idle_polls != 1) return;
 p->idle_device = device;
 p->idle_rc = rc;
 ps5log("pad not connected player=%u user=%#x id_rc=%#x device=%#x", slot + 1, p->user, rc, device);
 if (!rc && device != -1) (void)identify_pad(p, slot, 0, NULL);
}

/* A DualShock 4 a PS5 title is refused does not report as connected: about every 2 s look at an unconnected pad as a privileged reader,
 * and if a DualShock 4 answers, keep reading it that way.  A pad that does not is left alone, so the DualSense path is as before. */
static void probe_privileged(struct sdk_pad *p, unsigned slot, struct ps5_pad_data *state) {
 if (p->probe_polls++ % 512) return;
 const int priv_rc = scePadSetProcessPrivilege(1);
 struct ps5_pad_data seen = {0};
 const int read_rc = scePadReadState(p->fd, &seen);
 const bool connected = !read_rc && seen.connected;
 if (priv_rc != p->probe_rc || read_rc != p->probe_read_rc || connected != p->probe_connected || p->probe_polls == 1) {
  ps5log("pad privileged look player=%u user=%#x privilege_rc=%#x read_rc=%#x connected=%u", slot + 1, p->user, priv_rc, read_rc, connected);
  p->probe_rc = priv_rc;
  p->probe_read_rc = read_rc;
  p->probe_connected = connected;
 }
 if (connected) {
  uint8_t info[PS5WL_PAD_INFO_BYTES] = {0};
  int device = -1;
  if (!scePadGetDeviceId(p->fd, &device) && !scePadGetDeviceInfo(device, info) && ps5wl_pad_is_ds4(ps5wl_pad_info_ids(info))) {
   p->privileged = true;
   p->data_logs = 0;
   *state = seen;
   return;                        /* the caller turns the privilege off after its own calls */
  }
 }
 (void)scePadSetProcessPrivilege(0);
}

static void sample_pad(struct sdk_pad *p, unsigned slot, struct pad_snap *out,
 const struct pad_feedback *feedback) {
 static const struct ps5_pad_color colors[PS5WL_PAD_COUNT] = {
  { 0, 64, 255, 255 }, { 255, 0, 0, 255 }, { 0, 255, 32, 255 }, { 255, 0, 160, 255 },
 };
 if (p->fd >= 0) {
  /* The plain path as soon as it works: the core's class change and the permit can enable the port after the privileged look. */
  if (p->privileged && ++p->probe_polls % 512 == 0) {
   struct ps5_pad_data plain = {0};
   if (!scePadReadState(p->fd, &plain) && plain.connected) {
    p->privileged = false;
    ps5log("pad player=%u user=%#x reports without privilege now", slot + 1, p->user);
   }
  }
  if (p->privileged) (void)scePadSetProcessPrivilege(1);
  int rc = scePadReadState(p->fd, &out->state);
  if (p->privileged && (rc || !out->state.connected)) {
   p->privileged = false;          /* gone: the next pad on this handle starts without it */
   (void)scePadSetProcessPrivilege(0);
  } else if (!p->privileged && !rc && !out->state.connected) {
   probe_privileged(p, slot, &out->state);
  }
  if (p->privileged) {
   const uint32_t data = out->state.buttons ^ (uint32_t)(out->state.lx >> 4) << 24 ^ (uint32_t)(out->state.ly >> 4) << 20;
   if (data != p->data_seen && p->data_logs < 16) {
    p->data_seen = data;
    p->data_logs++;
    ps5log("pad privileged data player=%u buttons=%#x left=%u,%u l2=%u r2=%u", slot + 1, out->state.buttons,
     out->state.lx, out->state.ly, out->state.l2, out->state.r2);
   }
  }
  if (rc) {
   ps5log("scePadReadState player=%u user=%#x rc=%#x", slot + 1, p->user, rc);
   sdk_pad_close(p);              /* discovery reopens invalid handles */
  } else if (!!out->state.connected != (p->epoch & 1)) {
   p->epoch++;
   if (out->state.connected) {
    int mode = scePadSetVibrationMode(p->fd, 2);
    int light = scePadSetLightBar(p->fd, &colors[slot]);
    ps5log("pad connected player=%u user=%#x vibration_mode=%#x light_bar=%#x", slot + 1, p->user, mode, light);
    p->name = identify_pad(p, slot, 1, &p->ds4_addr);
    p->player = slot;
    p->ds4_rc = 0;
    if (p->ds4_addr && hooks.pad_ds4_rumble)
     ps5log("pad player=%u DualShock 4 on Bluetooth %012llx: its rumble goes through the core (Sony's pad driver keeps a DualShock 4's motors "
      "at zero for a PS5 app)", slot + 1, (unsigned long long)p->ds4_addr);
   } else {
    ps5log("pad disconnected player=%u user=%#x", slot + 1, p->user);
   }
  }
  if (p->fd >= 0 && !(p->epoch & 1)) report_unconnected_pad(p, slot);
 }
 out->epoch = p->epoch;
 out->name = p->name;
 sdk_rumble(p, (p->epoch & 1) && p->epoch == feedback->epoch
  ? feedback->vibration : (struct ps5_pad_vibration){0});
 if (p->privileged) (void)scePadSetProcessPrivilege(0);
}

/* ---- the guest lane's sink: the compositor's thread-safe ctl calls (ps5_input_hooks.lane_*), timed ---- */
static int lane_post(void *data, unsigned kind, const struct ps5wl_pad_event *events, unsigned count) {
 struct ps5_input *in = data;
 if (!hooks.lane_post) return -ENXIO;
 const uint64_t t0 = host_now_ns();
 const int rc = hooks.lane_post(kind, events, count);
 ps5_input_lat_add(&in->lat[PS5_INPUT_STAGE_POST], host_now_ns() - t0);
 atomic_fetch_add_explicit(&in->posts_window, 1, memory_order_relaxed);
 if (rc >= 0) ps5_profile_input_event((uint32_t)(t0 / 1000000ull));
 return rc;
}
static int lane_pad_present(void *data, unsigned slot, bool connected, const char *name) {
 (void)data;
 return hooks.lane_pad_present ? hooks.lane_pad_present(slot, connected, name) : -ENXIO;
}
static int lane_pad_rumble(void *data, struct ps5wl_pad_rumble rumble[PS5WL_PAD_COUNT]) {
 (void)data;
 return hooks.lane_pad_rumble ? hooks.lane_pad_rumble(rumble) : -ENXIO;
}
static void lane_pad_error(void *data, const char *what, unsigned slot, unsigned kind, int rc) {
 (void)data;
 if (!strcmp(what, "post")) ps5log("input guest pad player=%u kind=%u error=%d", slot + 1, kind, rc);
 else ps5log("input guest pad player=%u presence=%u error=%d", slot + 1, kind, rc);
}

static void queue_edge(struct input_snap *res, uint8_t kind, uint16_t code, bool down) {
 if (res->nedges >= EDGE_MAX || (down && res->nedges >= EDGE_PRESS_MAX)) { res->edges_lost = true; return; }
 res->edges[res->nedges++] = (struct input_edge){ code, kind, down };
}
/* The modifiers the compositor's key table (keyroute.h) knows, from the HID modifier usages 224..231 (LCtrl LShift LAlt LGui RCtrl RShift RAlt RGui). */
static uint32_t kr_mods(const bool next[256]) {
 return ((next[224] || next[228]) ? KR_MOD_CTRL : 0) | ((next[226] || next[230]) ? KR_MOD_ALT : 0) |
  ((next[227] || next[231]) ? KR_MOD_LOGO : 0);
}
struct hid_ctx {
 struct ps5_input *in;
 struct input_snap *res;
 uint32_t mods;      /* KR_MOD_* once this poll's modifier changes are applied */
 uint32_t hid_mods;
 int count;
 const char *source;
};
/* One keyboard edge (ps5wl_hid_reconcile): the guest lane takes it while the guest owns the keyboard, else it is the compositor loop's. */
static void hid_edge(void *data, unsigned usage, uint16_t code, bool down, bool send) {
 struct hid_ctx *ctx = data;
#if PS5WL_LOG_VERBOSE
 ps5log("input HID usage=%u evdev=%u state=%u mods=%#x count=%d source=%s",
  usage, code, down, ctx->hid_mods, ctx->count, ctx->source);
#else
 (void)usage;
#endif
 if (!send) return;
 if (ps5wl_lane_key(&ctx->in->lane, code, down, ctx->mods, &ctx->res->chords)) ctx->res->activity = true;
 else queue_edge(ctx->res, EDGE_KEY, code, down);
}
static void button_edge(struct ps5_input *in, struct input_snap *res, unsigned bit, bool down) {
 if (ps5wl_lane_button(&in->lane, bit, down)) res->activity = true;
 else queue_edge(res, EDGE_BUTTON, (uint16_t)bit, down);
}
static void build_pad_in(const struct pad_snap *snap, unsigned slot, struct ps5wl_lane_pad_in *out) {
 memset(out, 0, sizeof(*out));
 out->epoch = snap->epoch;
 out->name = snap->name;
 if (!(snap->epoch & 1)) return;
 const struct ps5_pad_data *pad = &snap->state;
 out->sample = (struct ps5wl_pad_sample){
  .buttons = slot ? pad->buttons & ~PS5WL_PAD_TOUCH_PRESS : pad->buttons,
  .lx = pad->lx, .ly = pad->ly, .rx = pad->rx, .ry = pad->ry, .l2 = pad->l2, .r2 = pad->r2,
 };
 /* Only player 1 owns the compositor pointer and the single guest touchpad. */
 if (slot == 0) {
  out->sample.fingers = pad->touch.fingers;
  for (unsigned i = 0; i < 2; ++i) {
   out->sample.touch[i].x = pad->touch.touch[i].x;
   out->sample.touch[i].y = pad->touch.touch[i].y;
   out->sample.touch[i].id = pad->touch.touch[i].finger;
  }
 }
}

/* Sampler side, after every SDK sample: the guest's share is posted to the core now (under the lane lock, on this thread), what is the
 * compositor's is left in *res for the loop.  Keys and buttons are diffed here so each edge goes to exactly one owner, in order. */
static void process_sample(struct ps5_input *in, const struct raw_sample *raw, struct input_snap *res) {
 memset(res, 0, sizeof(*res));
 res->valid = true;
 res->foreground = raw->foreground;
 res->sampled_ns = host_now_ns();
 pthread_mutex_lock(&in->lane_mu);
 ps5wl_lane_retry(&in->lane);
 /* Failed reads, disconnection, or foreground loss have no trustworthy held state: everything is released (once). */
 bool next[256] = {0};
 if (raw->kb_valid) memcpy(next, raw->kb_next, sizeof(next));
 struct hid_ctx hid = { .in = in, .res = res, .mods = kr_mods(next), .hid_mods = raw->kb_mods, .count = raw->kb_count,
  .source = raw->kb_source };
 /* Preserve observed raw HID usages; invalid-sample releases are labeled
  * separately so they cannot be mistaken for physical HID release evidence.
  * PrintScreen remains usage 70 / KEY_SYSRQ. */
 ps5wl_hid_reconcile(in->held, next, hid_to_evdev, hid_edge, &hid);
 if (!raw->foreground) {
  for (unsigned bit = 0; bit < 3; ++bit)
   if (in->mouse_sdk & (1u << bit)) button_edge(in, res, bit, false);
  in->mouse_sdk = 0;
 } else if (raw->mouse_have) {
  const uint32_t next_buttons = raw->mouse_next_set ? raw->mouse_next : in->mouse_sdk;
  if (raw->dx || raw->dy || raw->wheel || raw->tilt) {
   if (ps5wl_lane_pointer(&in->lane, raw->dx, raw->dy, raw->wheel, raw->tilt)) res->activity = true;
   else {
    res->mouse_have = true;
    res->dx = raw->dx; res->dy = raw->dy; res->wheel = raw->wheel; res->tilt = raw->tilt;
   }
  }
  for (unsigned bit = 0; bit < 3; ++bit)
   if ((in->mouse_sdk ^ next_buttons) & (1u << bit)) button_edge(in, res, bit, next_buttons & (1u << bit));
  in->mouse_sdk = next_buttons;
 }
 struct ps5wl_lane_pad_in pads[PS5WL_PAD_COUNT];
 for (unsigned slot = 0; slot < PS5WL_PAD_COUNT; ++slot) build_pad_in(&raw->pad[slot], slot, &pads[slot]);
 ps5wl_lane_pads(&in->lane, raw->foreground, pads);
 struct ps5wl_lane_rumble rumble[PS5WL_PAD_COUNT];
 if (ps5wl_lane_rumble(&in->lane, res->sampled_ns, rumble))
  for (unsigned slot = 0; slot < PS5WL_PAD_COUNT; ++slot) {
   in->feedback[slot].epoch = rumble[slot].epoch;
   in->feedback[slot].vibration = (struct ps5_pad_vibration){ rumble[slot].large, rumble[slot].small };
  }
 pthread_mutex_unlock(&in->lane_mu);
 if (raw->foreground) memcpy(res->pad, raw->pad, sizeof(res->pad));
}
/* The parts of a pad sample the compositor loop uses (buttons for the prompt and the quit chord, the touch surface for the pointer). */
static bool pad_view_same(const struct pad_snap *a, const struct pad_snap *b) {
 if (a->epoch != b->epoch || a->state.connected != b->state.connected || a->state.buttons != b->state.buttons ||
     a->state.touch.fingers != b->state.touch.fingers) return false;
 for (unsigned i = 0; i < 2; ++i) {
  const struct ps5_pad_touch *x = &a->state.touch.touch[i], *y = &b->state.touch.touch[i];
  if (x->x != y->x || x->y != y->y || x->finger != y->finger) return false;
 }
 return true;
}
/* A poll with nothing for the compositor loop does not wake it: the loop is spared 250 wakes a second it has no work in.  Input the guest lane
 * took only has to tick the console's power timer, at most every INPUT_ACTIVITY_NS. */
#define INPUT_ACTIVITY_NS 250000000ull
static bool res_interesting(struct ps5_input *in, struct input_snap *res) {
 if (!in->published_any || res->foreground != in->published_foreground) return true;
 if (res->mouse_have || res->nedges || res->chords || res->edges_lost) return true;
 if (res->activity) {
  if (res->sampled_ns - in->activity_pub_ns >= INPUT_ACTIVITY_NS) { in->activity_pub_ns = res->sampled_ns; return true; }
  res->activity = false;
 }
 if (res->foreground)
  for (unsigned i = 0; i < PS5WL_PAD_COUNT; ++i)
   if (!pad_view_same(&res->pad[i], &in->published_pad[i])) return true;
 return false;
}
static void note_published(struct ps5_input *in, const struct input_snap *res) {
 in->published_any = true;
 in->published_foreground = res->foreground;
 if (res->foreground) memcpy(in->published_pad, res->pad, sizeof(in->published_pad));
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
static void sample_devices(struct ps5_input *in, struct raw_sample *snap) {
 memset(snap, 0, sizeof(*snap));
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
  if (logged_in && memcmp(users, in->listed_users, sizeof(users))) {
   memcpy(in->listed_users, users, sizeof(users));
   ps5log("login users %#x %#x %#x %#x", users[0], users[1], users[2], users[3]);
  }
  if (poll % 1250 == 0 || in->devices_dirty) {
   in->devices_dirty = false;
   open_devices(in, logged_in);
  }
  discover_pads(in, logged_in);
  if (poll % 500 == 0 && poll != 0) repeat_ds4_permit(in);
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
  sample_pad(&in->sdk_pad[i], i, &snap->pad[i], &in->feedback[i]);
#if PS5WL_INPUT_CORRELATION && PS5WL_LOG_VERBOSE
  if (snap->pad[i].epoch & 1)
   ps5log("input-corr pad player=%u poll_ns=%llu sdk_ts=%llu fingers=%u", i + 1,
    (unsigned long long)trace_poll_ns, (unsigned long long)snap->pad[i].state.timestamp, snap->pad[i].state.touch.fingers);
#endif
 }
}
#define INPUT_POLL_NS 4000000ull          /* the 250 Hz poll */
#define INPUT_STALL_NS 100000000ull       /* a poll this far behind (a blocked SDK call) re-anchors the cadence instead of catching up in a burst */
#define INPUT_STATS_NS 10000000000ull
/* One line per 10 s window that carried input (or saw a slow stage): the stage a lagging input sits in is the one whose p99 / max grew.
 * us p50/p99/max per stage, see input_latency.h; the core's side of the same event is `ps5: mw irq.ack.input`. */
static void stats_tick(struct ps5_input *in, uint64_t now_ns) {
 if (!in->stats_due_ns) { in->stats_due_ns = now_ns + INPUT_STATS_NS; return; }
 if (now_ns < in->stats_due_ns) return;
 in->stats_due_ns = now_ns + INPUT_STATS_NS;
 struct ps5_input_lat_summary s[PS5_INPUT_STAGES];
 for (unsigned i = 0; i < PS5_INPUT_STAGES; ++i) s[i] = ps5_input_lat_take(&in->lat[i]);
 const unsigned long long posts = atomic_exchange_explicit(&in->posts_window, 0, memory_order_relaxed);
 const unsigned long long applied = atomic_exchange_explicit(&in->applied_window, 0, memory_order_relaxed);
 if (!posts && !applied && s[PS5_INPUT_STAGE_WAKE].max_us < 20000 && s[PS5_INPUT_STAGE_SDK].max_us < 20000) return;
#define LAT(i) (unsigned long long)s[i].p50_us, (unsigned long long)s[i].p99_us, (unsigned long long)s[i].max_us
 ps5log("input latency 10s: polls=%llu guest_posts=%llu loop_applies=%llu us(p50/p99/max) wake=%llu/%llu/%llu sdk=%llu/%llu/%llu "
  "lane=%llu/%llu/%llu post=%llu/%llu/%llu loop=%llu/%llu/%llu",
  (unsigned long long)s[PS5_INPUT_STAGE_SDK].count, posts, applied, LAT(PS5_INPUT_STAGE_WAKE), LAT(PS5_INPUT_STAGE_SDK),
  LAT(PS5_INPUT_STAGE_LANE), LAT(PS5_INPUT_STAGE_POST), LAT(PS5_INPUT_STAGE_MAIN));
#undef LAT
}
/* ---- the route and the quit chords, without the compositor loop ---------------------------------------------------------------------------- */
/* The loop publishes the route as one atomic word (nothing it does can wait on lane_mu, which the reader holds across the core's ctl posts); the
 * reader applies it before it samples again, so a device that leaves the guest is released in the guest before any further event of it is posted. */
#define ROUTE_VALID (1ull << 63)
static uint64_t pack_route(const struct ps5_input_route *r) {
 return ROUTE_VALID | (r->running ? 1ull : 0) | (r->pointer ? 2ull : 0) | (r->keyboard ? 4ull : 0) | (r->pad ? 8ull : 0) |
  ((uint64_t)r->toplevels << 8);
}
static void apply_route_request(struct ps5_input *in) {
 const uint64_t req = atomic_load_explicit(&in->route_request, memory_order_acquire);
 if (!req || req == in->route_applied) return;
 const struct ps5wl_lane_route next = { .running = (req & 1) != 0, .pointer = (req & 2) != 0, .keyboard = (req & 4) != 0,
  .pad = (req & 8) != 0, .toplevels = (unsigned)((req >> 8) & 0xffffffffu) };
 pthread_mutex_lock(&in->lane_mu);
 ps5wl_lane_set_route(&in->lane, &next);
 in->route = in->lane.route;
 pthread_mutex_unlock(&in->lane_mu);
 in->route_applied = req;
 atomic_store_explicit(&in->route_pad, in->route.pad, memory_order_release);
}
/* Options+Share and the keyboard's quit chord ask the loop to show the Quit prompt (a wlroots scene overlay). When the loop applies nothing for this
 * long (it is stuck in a GPU call) the request goes straight to the session thread as a plain Quit (the guest's power button), so the chord works
 * when the screen cannot. */
#define INPUT_QUIT_ACK_NS 1500000000ull
static void chord_watch(struct ps5_input *in, const struct raw_sample *raw, const struct input_snap *res, uint64_t now) {
 const uint32_t buttons = raw->foreground && (raw->pad[0].epoch & 1) ? raw->pad[0].state.buttons : 0;
 const bool pad_edge = (buttons & 9) == 9 && (in->chord_prev_buttons & 9) != 9;
 in->chord_prev_buttons = buttons;
 if ((pad_edge || (res->chords & PS5WL_LANE_CHORD_QUIT)) && !atomic_load_explicit(&in->quit_req_ns, memory_order_relaxed))
  atomic_store_explicit(&in->quit_req_ns, now, memory_order_relaxed);
 const uint64_t req = atomic_load_explicit(&in->quit_req_ns, memory_order_relaxed);
 if (!req) return;
 if (atomic_load_explicit(&in->w_applied_ns, memory_order_relaxed) >= req) {
  atomic_store_explicit(&in->quit_req_ns, 0, memory_order_relaxed);      /* the loop has seen it */
 } else if (now - req >= INPUT_QUIT_ACK_NS) {
  atomic_store_explicit(&in->quit_req_ns, 0, memory_order_relaxed);
  ps5log("input: quit chord, the compositor loop applied no input for %llu ms: quitting through the session thread",
   (unsigned long long)((now - req) / 1000000ull));
  if (hooks.quit_direct) hooks.quit_direct(hooks.data);
 }
}
bool ps5_input_take_activity(struct ps5_input *in) {
 return in && atomic_exchange_explicit(&in->activity_flag, false, memory_order_relaxed);
}
#if PS5WL_INPUT_THREAD
/* Fold one poll's compositor-bound residue into what the loop has not consumed yet: pointer motion adds up, the key and button edges queue in
 * order (a press that does not fit is dropped, a release is not: EDGE_PRESS_MAX), the newest pad sample wins. */
static void snap_merge(struct input_snap *acc, const struct input_snap *n) {
 if (!acc->valid) acc->sampled_ns = n->sampled_ns;
 acc->valid = true;
 acc->foreground = n->foreground;
 acc->activity |= n->activity;
 acc->chords |= n->chords;
 acc->edges_lost |= n->edges_lost;
 if (n->mouse_have) {
  acc->mouse_have = true;
  acc->dx += n->dx; acc->dy += n->dy; acc->wheel += n->wheel; acc->tilt += n->tilt;
 }
 for (unsigned i = 0; i < n->nedges; ++i) {
  const struct input_edge *e = &n->edges[i];
  if (acc->nedges >= EDGE_MAX || (e->down && acc->nedges >= EDGE_PRESS_MAX)) { acc->edges_lost = true; continue; }
  acc->edges[acc->nedges++] = *e;
 }
 if (n->foreground) memcpy(acc->pad, n->pad, sizeof(acc->pad));
}
static void publish(struct ps5_input *in, const struct input_snap *res) {
 pthread_mutex_lock(&in->mu);
 int wake_error = 0;
 if (!in->shared.valid) {
  const char ready = 1;
  ssize_t n;
  do n = write(in->ready[1], &ready, sizeof(ready)); while (n < 0 && errno == EINTR);
  if (n < 0) wake_error = errno;
 }
 snap_merge(&in->shared, res);
 pthread_mutex_unlock(&in->mu);
 if (wake_error) ps5log("input reader wake failed errno=%d", wake_error);
}
static void *reader_main(void *arg) {
 struct ps5_input *in = arg;
 ps5_safety_thread_stack(4);
#ifdef __FreeBSD__
 ps5_rt_thread_priority("input");
#endif
 uint64_t due = host_now_ns();
 struct ps5_hb *hb = ps5_hb_register("input", 1000);
 for (;;) {
#if PS5WL_PF
  ps5pf_thread_cpu_tick("comp-input");
#endif
  pthread_mutex_lock(&in->mu);
  const bool stop = in->stop;
  pthread_mutex_unlock(&in->mu);
  if (stop) break;
  struct raw_sample raw;
  struct input_snap res;
  const uint64_t t0 = host_now_ns();
  if (t0 > due) ps5_input_lat_add(&in->lat[PS5_INPUT_STAGE_WAKE], t0 - due);
  ps5_hb_beat(hb);
  apply_route_request(in);
  ps5_hb_enter(hb, "sdk-sample");
  sample_devices(in, &raw); /* SDK calls can block; hold no lock */
  const uint64_t t1 = host_now_ns();
  ps5_input_lat_add(&in->lat[PS5_INPUT_STAGE_SDK], t1 - t0);
  process_sample(in, &raw, &res);
  const uint64_t t2 = host_now_ns();
  if (res.activity) atomic_store_explicit(&in->activity_flag, true, memory_order_relaxed);   /* before res_interesting thins it out */
  ps5_hb_leave(hb);
  chord_watch(in, &raw, &res, t2);
  ps5_input_lat_add(&in->lat[PS5_INPUT_STAGE_LANE], t2 - t1);
  if (res_interesting(in, &res)) { note_published(in, &res); publish(in, &res); }
  stats_tick(in, t2);
  due += INPUT_POLL_NS;
  if (t2 > due + INPUT_STALL_NS) due = t2 + INPUT_POLL_NS;
  if (t2 < due) {
   const uint64_t ns = due - t2;
   const struct timespec pause = { .tv_sec = (time_t)(ns / 1000000000ull), .tv_nsec = (long)(ns % 1000000000ull) };
   nanosleep(&pause, NULL);
  }
 }
 ps5_hb_idle(hb);                  /* ending: nothing left to watch */
 for (unsigned i = 0; i < PS5WL_PAD_COUNT; ++i) sdk_pad_close(&in->sdk_pad[i]);
 pthread_mutex_lock(&in->mu);
 in->thread_exited = true;
 pthread_cond_broadcast(&in->exited);
 pthread_mutex_unlock(&in->mu);
 return NULL;
}
#endif
/* Whatever the compositor loop holds down on behalf of its own clients is released: the queue overflowed while the loop was away. */
static void release_stuck(struct ps5_input *in) {
 for (unsigned code = 0; code < PS5WL_KEY_LIMIT; ++code)
  if (in->key_down[code]) { in->key_down[code] = false; key(&in->keyboard, code, false); }
 buttons(&in->mouse, in->mouse_buttons, 0); in->mouse_buttons = 0;
}
/* Compositor loop side: what the guest does not own (guest_lane.h), applied to the compositor's own pointer, keyboard and pad devices. */
static void apply_snapshot(struct ps5_input *in, const struct input_snap *snap) {
#if PS5WL_PROFILE
 const struct gpud_profile_stamp profile_start = gpud_profile_now();
#endif
 if (snap->sampled_ns) {
  const uint64_t now = host_now_ns();
  if (now > snap->sampled_ns) ps5_input_lat_add(&in->lat[PS5_INPUT_STAGE_MAIN], now - snap->sampled_ns);
 }
 atomic_fetch_add_explicit(&in->applied_window, 1, memory_order_relaxed);
 atomic_store_explicit(&in->w_applied_ns, host_now_ns(), memory_order_relaxed);
 in->foreground = snap->foreground;
#if PS5WL_POWER
 if (snap->activity) atomic_store_explicit(&in->activity_flag, true, memory_order_relaxed);
#endif
 if (snap->edges_lost) release_stuck(in);
 for (unsigned i = 0; i < snap->nedges; ++i) {
  const struct input_edge *e = &snap->edges[i];
  if (e->kind != EDGE_KEY) continue;
  if (e->code < PS5WL_KEY_LIMIT) in->key_down[e->code] = e->down;
  key(&in->keyboard, e->code, e->down);
 }
 if (snap->chords && hooks.key_action) hooks.key_action(hooks.data, snap->chords);
 bool mouse_frame = false;
 if (snap->mouse_have) {
  const int dx = snap->dx, dy = snap->dy, wheel = snap->wheel, tilt = snap->tilt;
  motion(&in->mouse, dx, dy); axis(&in->mouse, -wheel * 15, false, true);
  axis(&in->mouse, tilt * 15, true, true);
#if PS5WL_LOG_VERBOSE
  if (dx || dy || wheel || tilt) ps5log("input mouse dx=%d dy=%d wheel=%d tilt=%d", dx, dy, wheel, tilt);
#endif
  mouse_frame = dx || dy || wheel || tilt;
 }
 for (unsigned i = 0; i < snap->nedges; ++i) {
  const struct input_edge *e = &snap->edges[i];
  if (e->kind != EDGE_BUTTON) continue;
  const uint32_t bit = 1u << e->code;
  const uint32_t next = e->down ? in->mouse_buttons | bit : in->mouse_buttons & ~bit;
  buttons(&in->mouse, in->mouse_buttons, next); in->mouse_buttons = next;
  mouse_frame = true;
 }
 if (mouse_frame) wl_signal_emit_mutable(&in->mouse.events.frame, &in->mouse);
 if (!in->foreground) {
  buttons(&in->mouse, in->mouse_buttons, 0); in->mouse_buttons = 0;
  buttons(&in->pad_pointer, in->pad_buttons, 0); in->pad_buttons = 0;
  memset(&in->previous_pad, 0, sizeof(in->previous_pad));
  goto done;
 }
 const bool modal = hooks.modal && hooks.modal(hooks.data);
 const bool guest = atomic_load_explicit(&in->route_pad, memory_order_acquire) && !modal;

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
 struct raw_sample raw;
 struct input_snap res;
 apply_route_request(in);
 sample_devices(in, &raw);
 process_sample(in, &raw, &res);
 if (res.activity) atomic_store_explicit(&in->activity_flag, true, memory_order_relaxed);
 if (res_interesting(in, &res)) { note_published(in, &res); apply_snapshot(in, &res); }
 stats_tick(in, host_now_ns());
 wl_event_source_timer_update(in->source, 4);
 return 0;
}
#endif
/* The one input instance (the backend creates it once); the compositor publishes its route without holding a pointer to it. */
static struct ps5_input *active_input;
static struct ps5wl_lane_route pending_route;      /* published before the instance existed */
static struct ps5wl_lane_route to_lane_route(const struct ps5_input_route *r) {
 return (struct ps5wl_lane_route){ .running = r->running, .pointer = r->pointer, .keyboard = r->keyboard, .pad = r->pad,
  .toplevels = r->toplevels };
}
void ps5_input_set_route(const struct ps5_input_route *route) {
 struct ps5_input *in = active_input;
 if (!in) { pending_route = to_lane_route(route); return; }
 atomic_store_explicit(&in->route_request, pack_route(route), memory_order_release);
}
struct ps5_input *ps5_input_create(struct wlr_backend *backend, struct wl_display *display) {
 struct ps5_input *in = calloc(1, sizeof(*in)); if (!in) return NULL;
 in->backend = backend; in->display = display;
 pthread_mutex_init(&in->lane_mu, NULL);
 const struct ps5wl_lane_sink sink = { .post = lane_post, .pad_present = lane_pad_present, .pad_rumble = lane_pad_rumble,
  .pad_error = lane_pad_error, .data = in };
 ps5wl_lane_init(&in->lane, &sink);
 ps5wl_lane_set_route(&in->lane, &pending_route);
 in->route = in->lane.route;
 atomic_store(&in->route_pad, in->route.pad);
 active_input = in;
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
 const int pad_init = scePadInit();
 ps5log("input foreground user=%#x rc=%#x keyboard_init=%#x pad_init=%#x", in->user, rc, sceKeyboardInit(), pad_init);
 /* Before any pad is opened.  libSceMbus is only usable once scePadInit has initialised it. */
 if (pad_init >= 0) ps5log("DualShock 4 allowed for this app rc=%#x", sceMbusSetHidPermittedUsableMode(1));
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
 else { in->thread_started = true; pthread_detach(in->thread); ps5log("input reader thread started (SDK HID calls and the guest's keyboard, mouse and pads off the main loop)"); }
#else
 wl_event_source_timer_update(in->source, 4);
#endif
}
void ps5_input_destroy(struct ps5_input *in) {
 if (!in) return;
 if (active_input == in) active_input = NULL;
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
 pthread_mutex_destroy(&in->lane_mu);
 if (in->keyboard_fd >= 0) sceKeyboardClose(in->keyboard_fd);
 if (in->mouse_fd >= 0) sceMouseClose(in->mouse_fd);
 wlr_keyboard_finish(&in->keyboard); wlr_keyboard_finish(&in->pad_keyboard);
 wlr_pointer_finish(&in->mouse); wlr_pointer_finish(&in->pad_pointer);
 free(in);
}
