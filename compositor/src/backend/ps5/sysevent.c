#include "sysevent.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int32_t i32(const uint8_t *p) { int32_t v; memcpy(&v, p, sizeof(v)); return v; }

static size_t hex(char *out, size_t cap, const uint8_t *p, size_t n) {
 size_t at = 0;
 for (size_t i = 0; i < n && at + 3 <= cap; ++i)
  at += (size_t)snprintf(out + at, cap - at, "%s%02x", i ? "." : "", p[i]);
 return at;
}

static void resumed(struct ps5_sysevent_state *s, const struct ps5_sysevent_api *api, void *ctx) {
 if (!s->suspending) return;
 s->suspending = false;
 if (api->resumed) api->resumed(ctx);
}
static void lifecycle_event(struct ps5_sysevent_state *s, const struct ps5_sysevent_api *api, void *ctx, int32_t type) {
 if (type == PS5_SYSEVENT_RESUME) resumed(s, api, ctx);
 if (type != PS5_SYSEVENT_PRE_SUSPEND) return;
 if (api->pre_suspend) api->pre_suspend(ctx);
 s->suspending = true;
 s->suspending_polls = 0;
}

void ps5_sysevent_init(struct ps5_sysevent_state *s) {
 memset(s, 0, sizeof(*s));
}

void ps5_sysevent_poll(struct ps5_sysevent_state *s, const struct ps5_sysevent_api *api, void *ctx,
 struct ps5_sysevent_result *out) {
 *out = (struct ps5_sysevent_result){0};
 char line[256];
 ++s->polls;
 memset(s->status, 0, sizeof(s->status));
 const int rc = api->get_status(ctx, s->status);
 if (rc) {
  if (!s->have_status || rc != s->last_status_rc) {
   snprintf(line, sizeof(line), "sysevent GetStatus rc=%#x", (unsigned)rc);
   api->log(ctx, line);
   out->failed = true;
   out->revalidate = true;
  }
  s->last_status_rc = rc;
  s->have_status = true;
  return;
 }
 if (s->have_status && s->last_status_rc) {
  snprintf(line, sizeof(line), "sysevent GetStatus recovered rc=0 after rc=%#x", (unsigned)s->last_status_rc);
  api->log(ctx, line);
  out->revalidate = true;
 }
 s->last_status_rc = 0;
 const int32_t count = i32(s->status);
 const bool overlaid = s->status[4] != 0, background = s->status[5] != 0;
 /* The raw status is logged whenever its leading bytes change (the first poll, a flag flip, an event arriving). */
 const bool first = !s->have_status;
 if (first || memcmp(s->status_raw, s->status, sizeof(s->status_raw))) {
  char raw[64];
  hex(raw, sizeof(raw), s->status, sizeof(s->status_raw));
  snprintf(line, sizeof(line), "sysevent status eventNum=%d overlaid=%u background=%u raw=%s",
   (int)count, overlaid, background, raw);
  api->log(ctx, line);
  memcpy(s->status_raw, s->status, sizeof(s->status_raw));
 }
 if (!first && (overlaid != s->overlaid || background != s->background)) out->ui_changed = true;
 if (s->suspending && ++s->suspending_polls >= PS5_SYSEVENT_UNSUSPENDED_POLLS) resumed(s, api, ctx);
 if (background && !s->background && !s->suspending && api->background) api->background(ctx);
 s->overlaid = overlaid; s->background = background;
 s->have_status = true;
 unsigned n = count > 0 ? (unsigned)count : 0;
 if (n > PS5_SYSEVENT_MAX_PER_POLL) {
  snprintf(line, sizeof(line), "sysevent eventNum=%d capped to %d", (int)count, PS5_SYSEVENT_MAX_PER_POLL);
  api->log(ctx, line);
  n = PS5_SYSEVENT_MAX_PER_POLL;
 }
 for (unsigned i = 0; i < n; ++i) {
  memset(s->event, 0, sizeof(s->event));
  const int erc = api->receive(ctx, s->event);
  if (erc) {
   if (erc != s->last_receive_rc) {
    snprintf(line, sizeof(line), "sysevent ReceiveEvent rc=%#x at %u/%u", (unsigned)erc, i, n);
    api->log(ctx, line);
   }
   s->last_receive_rc = erc;
   break;
  }
  s->last_receive_rc = 0;
  char raw[PS5_SYSEVENT_RAW_LOG_BYTES * 3 + 4];
  hex(raw, sizeof(raw), s->event + 4, PS5_SYSEVENT_RAW_LOG_BYTES);
  snprintf(line, sizeof(line), "sysevent event %u/%u type=%#010x data=%s",
   i + 1, n, (unsigned)i32(s->event), raw);
  api->log(ctx, line);
  ++s->events; ++out->events;
  lifecycle_event(s, api, ctx, i32(s->event));
 }
 if (out->events || out->ui_changed) {
  if (out->ui_changed) {
   snprintf(line, sizeof(line), "sysevent ui overlaid=%u background=%u", overlaid, background);
   api->log(ctx, line);
  }
  out->revalidate = true;
 }
}

struct ps5_sysevent_monitor {
 struct ps5_sysevent_api api;
 void *ctx;
 unsigned period_ms;
 void (*thread_init)(void);
 atomic_bool stop;
 atomic_uint_fast64_t generation;
 atomic_bool overlaid, background;
 struct ps5_sysevent_state state;
};

static void sleep_ms(unsigned ms) {
 struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L };
 nanosleep(&t, NULL);
}

static void *monitor_main(void *data) {
 struct ps5_sysevent_monitor *m = data;
 if (m->thread_init) m->thread_init();
 while (!atomic_load(&m->stop)) {
  struct ps5_sysevent_result r;
  ps5_sysevent_poll(&m->state, &m->api, m->ctx, &r);
  if (atomic_load(&m->stop)) break;
  atomic_store(&m->overlaid, m->state.overlaid);
  atomic_store(&m->background, m->state.background);
  if (r.revalidate) atomic_fetch_add(&m->generation, 1);
  unsigned slept = 0;
  while (slept < m->period_ms && !atomic_load(&m->stop)) {
   const unsigned slice = m->period_ms - slept < 20 ? m->period_ms - slept : 20;
   sleep_ms(slice); slept += slice;
  }
 }
 if (m->api.stopped) m->api.stopped(m->ctx);
 free(m);
 return NULL;
}

struct ps5_sysevent_monitor *ps5_sysevent_monitor_start(const struct ps5_sysevent_api *api, void *ctx,
 unsigned period_ms, void (*thread_init)(void)) {
 struct ps5_sysevent_monitor *m = calloc(1, sizeof(*m));
 if (!m) return NULL;
 m->api = *api; m->ctx = ctx; m->period_ms = period_ms ? period_ms : 1; m->thread_init = thread_init;
 ps5_sysevent_init(&m->state);
 pthread_t thread;
 if (pthread_create(&thread, NULL, monitor_main, m)) { free(m); return NULL; }
 pthread_detach(thread);
 return m;
}

uint64_t ps5_sysevent_monitor_generation(const struct ps5_sysevent_monitor *m) {
 return atomic_load_explicit((atomic_uint_fast64_t *)&m->generation, memory_order_acquire);
}
bool ps5_sysevent_monitor_overlaid(const struct ps5_sysevent_monitor *m) {
 return atomic_load_explicit((atomic_bool *)&m->overlaid, memory_order_relaxed);
}
bool ps5_sysevent_monitor_background(const struct ps5_sysevent_monitor *m) {
 return atomic_load_explicit((atomic_bool *)&m->background, memory_order_relaxed);
}
void ps5_sysevent_monitor_stop(struct ps5_sysevent_monitor *m) {
 if (m) atomic_store(&m->stop, true);   /* the thread owns and frees the monitor from here */
}
