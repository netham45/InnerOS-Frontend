/* VideoOut recovery policy against a mock SDK: what is checked, what is re-opened and in what order, when it waits,
 * when it retries and when (only after repeated failure while we own the display) it gives up. */
#include "../src/backend/ps5/video_recover.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

struct mock {
 int foreground, probe_rc, open_rc, add_rc, rate_rc, register_rc;   /* open_rc < 0 fails; others nonzero fails */
 int next_handle;
 char calls[128]; unsigned ncalls;
 char log[32][160]; unsigned nlog;
};
static void note(struct mock *m, char c) { assert(m->ncalls < sizeof(m->calls) - 1); m->calls[m->ncalls++] = c; m->calls[m->ncalls] = 0; }
static int m_fg(void *c) { return ((struct mock *)c)->foreground; }
static int m_probe(void *c, int v) { (void)v; return ((struct mock *)c)->probe_rc; }
static int m_open(void *c) { struct mock *m = c; note(m, 'o'); return m->open_rc < 0 ? m->open_rc : m->next_handle++; }
static int m_close(void *c, int v) { (void)v; note(c, 'c'); return 0; }
static int m_add(void *c, int v) { (void)v; note(c, 'a'); return ((struct mock *)c)->add_rc; }
static int m_rate(void *c, int v) { (void)v; note(c, 'r'); return ((struct mock *)c)->rate_rc; }
static int m_reg(void *c, int v) { (void)v; note(c, 'g'); return ((struct mock *)c)->register_rc; }
static void m_log(void *c, const char *l) { struct mock *m = c; if (m->nlog < 32) snprintf(m->log[m->nlog++], 160, "%s", l); }
static const struct ps5_video_ops ops = { m_fg, m_probe, m_open, m_close, m_add, m_rate, m_reg, m_log };

static struct mock fresh(void) { struct mock m; memset(&m, 0, sizeof(m)); m.foreground = 1; m.next_handle = 10; return m; }
static bool logged(const struct mock *m, const char *s) { for (unsigned i = 0; i < m->nlog; ++i) if (strstr(m->log[i], s)) return true; return false; }

int main(void) {
 struct mock m = fresh();
 struct ps5_video_recovery r;
 int video;

 /* ---- check ---- */
 assert(ps5_video_check(&ops, &m, 5) == PS5_VIDEO_ALIVE);
 m.foreground = -1;                                    /* unknown ownership does not condemn a working handle */
 assert(ps5_video_check(&ops, &m, 5) == PS5_VIDEO_ALIVE);
 m.probe_rc = 0x80290001;
 assert(ps5_video_check(&ops, &m, 5) == PS5_VIDEO_DEAD);
 m.probe_rc = 0; m.foreground = 0;
 assert(ps5_video_check(&ops, &m, 5) == PS5_VIDEO_NOT_FOREGROUND);
 m.foreground = 1;
 assert(ps5_video_check(&ops, &m, -1) == PS5_VIDEO_DEAD);
 puts("PASS check: alive / dead / not-foreground, unknown ownership does not condemn");

 /* ---- full recovery, call order ---- */
 m = fresh(); memset(&r, 0, sizeof(r)); video = 5;
 assert(ps5_video_recover_step(&r, &ops, &m, 1000, &video) == PS5_VIDEO_RECOVERED);
 assert(!strcmp(m.calls, "coarg"));   /* close, open, add flip event, flip rate, register */
 assert(video == 10 && r.recoveries == 1 && r.unconfirmed && !r.active && r.failures == 0);
 puts("PASS recovery: close old, open, add flip event, flip rate, register buffers");

 /* ---- waiting is not failing ---- */
 m = fresh(); memset(&r, 0, sizeof(r)); video = 5; m.foreground = 0;
 for (unsigned i = 0; i < 20; ++i)
  assert(ps5_video_recover_step(&r, &ops, &m, 1000 + i * 500, &video) == PS5_VIDEO_RETRY);
 assert(!m.ncalls && video == 5 && r.failures == 0 && ps5_video_retry_delay_ms(&r) == 500);   /* untouched while another app owns it */
 assert(logged(&m, "another BigApp"));
 { unsigned waits = 0; for (unsigned i = 0; i < m.nlog; ++i) if (strstr(m.log[i], "waiting")) ++waits; assert(waits == 2); }   /* 10 s: one line per 5 s */
 m.foreground = 1;
 assert(ps5_video_recover_step(&r, &ops, &m, 20000, &video) == PS5_VIDEO_RECOVERED && video == 10);
 puts("PASS waiting for the foreground never fails, never touches the handle, resumes when the app is foreground again");

 /* ---- foreground unknown: wait, then try anyway ---- */
 m = fresh(); memset(&r, 0, sizeof(r)); video = 5; m.foreground = -1;
 assert(ps5_video_recover_step(&r, &ops, &m, 1000, &video) == PS5_VIDEO_RETRY && !m.ncalls);
 assert(ps5_video_recover_step(&r, &ops, &m, 1000 + PS5_VIDEO_UNKNOWN_FOREGROUND_MS - 1, &video) == PS5_VIDEO_RETRY && !m.ncalls);
 assert(ps5_video_recover_step(&r, &ops, &m, 1000 + PS5_VIDEO_UNKNOWN_FOREGROUND_MS, &video) == PS5_VIDEO_RECOVERED);
 puts("PASS unknown ownership is waited out for 30 s, then recovery proceeds");

 /* ---- open keeps failing while we own the display: five tries, then FATAL ---- */
 m = fresh(); memset(&r, 0, sizeof(r)); video = 5; m.open_rc = -1;
 unsigned delays[PS5_VIDEO_MAX_FAILURES] = {0};
 for (unsigned i = 0; i < PS5_VIDEO_MAX_FAILURES; ++i) {
  const enum ps5_video_step s = ps5_video_recover_step(&r, &ops, &m, 1000 + i, &video);
  assert(s == (i + 1 < PS5_VIDEO_MAX_FAILURES ? PS5_VIDEO_RETRY : PS5_VIDEO_FATAL));
  delays[i] = ps5_video_retry_delay_ms(&r);
 }
 assert(delays[0] == 250 && delays[1] == 500 && delays[3] == 1000 && video == -1);
 assert(ps5_video_recover_step(&r, &ops, &m, 9999, &video) == PS5_VIDEO_FATAL);   /* stays fatal, no more calls */
 assert(!strcmp(m.calls, "cooooo"));   /* the old handle is closed once; the fatal step made no call */
 puts("PASS open failing: retry with backoff, FATAL only after repeated failure");

 /* ---- a failed step closes the new handle and does not re-close the old one on retry ---- */
 m = fresh(); memset(&r, 0, sizeof(r)); video = 5; m.register_rc = 0x80290010;
 assert(ps5_video_recover_step(&r, &ops, &m, 1000, &video) == PS5_VIDEO_RETRY);
 assert(video == -1 && !strcmp(m.calls, "coargc"));
 m.calls[0] = 0; m.ncalls = 0; m.register_rc = 0;
 assert(ps5_video_recover_step(&r, &ops, &m, 2000, &video) == PS5_VIDEO_RECOVERED);
 assert(!strcmp(m.calls, "oarg") && video == 11 && r.failures == 1);
 puts("PASS partial failure: new handle closed, retry opens again without re-closing the old handle");

 m = fresh(); memset(&r, 0, sizeof(r)); video = 5; m.add_rc = 1;
 assert(ps5_video_recover_step(&r, &ops, &m, 1000, &video) == PS5_VIDEO_RETRY && !strcmp(m.calls, "coac"));
 m = fresh(); memset(&r, 0, sizeof(r)); video = 5; m.rate_rc = 1;
 assert(ps5_video_recover_step(&r, &ops, &m, 1000, &video) == PS5_VIDEO_RETRY && !strcmp(m.calls, "coarc"));

 /* ---- a handle that re-opens but cannot flip is not recovered forever ---- */
 m = fresh(); memset(&r, 0, sizeof(r)); video = 5;
 for (unsigned round = 0; round < PS5_VIDEO_MAX_FAILURES; ++round) {
  assert(ps5_video_recover_step(&r, &ops, &m, 1000 + round, &video) == PS5_VIDEO_RECOVERED);
  ps5_video_recovery_note_failure(&r);          /* the resubmit on the fresh handle failed */
 }
 assert(r.failures == PS5_VIDEO_MAX_FAILURES);
 assert(ps5_video_recover_step(&r, &ops, &m, 5000, &video) == PS5_VIDEO_FATAL);
 /* ... but one completed flip clears the streak */
 m = fresh(); memset(&r, 0, sizeof(r)); video = 5;
 for (unsigned round = 0; round < 20; ++round) {
  assert(ps5_video_recover_step(&r, &ops, &m, 1000 + round, &video) == PS5_VIDEO_RECOVERED);
  ps5_video_recovery_note_failure(&r); ps5_video_recovery_note_failure(&r);
  ps5_video_recovery_confirmed(&r);
  ps5_video_recovery_note_failure(&r);          /* unconfirmed is clear: a later failure is not this handle's */
  assert(r.failures == 0);
 }
 puts("PASS a recovered handle that cannot flip fails after 5 tries; a completed flip clears the streak");
 puts("VIDEO_RECOVER PASS");
 return 0;
}
