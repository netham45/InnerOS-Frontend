/* Triggers and rate limits of the deep snapshot (metrics plan section 4, H1/G).  Header-only and free of any ctl or log call so a host test drives it
 * (compositor/tests/deep-trigger.c); session_ps5.c owns the capture itself.
 *
 *   T1  scanout frames flat for 5 polls while the GPU request count rises        deep_t1_step     (replaces the idle-prone "requests flat" rule)
 *   T2  the main-loop heartbeat stalled                                           safety.c watchdog -> ps5wl_session_deep_request
 *   T3  the core's own deep dump: `ps5: trail a: ... deep=<id>/<mask>`            deep_core_line
 *   T4  reclaim storm: memory PSI full avg10 >= 1, allocstall delta >= 20 per sample, or MemFree < 32 MiB with pgsteal_direct rising
 *   T5  io PSI some avg10 >= 10
 *   T6  procs_blocked >= 8 in two consecutive samples                              deep_sample_line (the guest sampler's own lines)
 *   T7  journal markers: main thread was hanging / Key repeat discarded / Out of memory: Killed     deep_marker_line
 * Limits: once per 60 s per class, at most 3 per boot per class, one capture in flight; each capture takes an id. */
#ifndef PS5WL_DEEP_TRIGGER_H
#define PS5WL_DEEP_TRIGGER_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum deep_class {
	DEEP_NONE = 0,
	DEEP_T1_GPU_STALL,
	DEEP_T2_MAIN_STALL,
	DEEP_T3_CORE,
	DEEP_T4_RECLAIM,
	DEEP_T5_IO,
	DEEP_T6_BLOCKED,
	DEEP_T7_MARKER,
	DEEP_CLASSES
};
#define PS5WL_DEEP_T2_MAIN_STALL DEEP_T2_MAIN_STALL
#define DEEP_INTERVAL_MS 60000u
#define DEEP_PER_CLASS 3u

struct deep_gate {
	pthread_mutex_t mu;
	uint64_t last_ms[DEEP_CLASSES];   /* 0 = never */
	unsigned issued[DEEP_CLASSES];
	unsigned next_id;
	bool inflight;
};
#define DEEP_GATE_INIT { .mu = PTHREAD_MUTEX_INITIALIZER }

/* A capture id (> 0) when the trigger may run now; 0 when rate-limited, over the per-boot budget or another capture is in flight. now_ms must be > 0. */
static inline unsigned deep_gate_admit(struct deep_gate *g, unsigned cls, uint64_t now_ms) {
	if (cls == DEEP_NONE || cls >= DEEP_CLASSES)
		return 0;
	unsigned id = 0;
	pthread_mutex_lock(&g->mu);
	if (!g->inflight && g->issued[cls] < DEEP_PER_CLASS &&
			(!g->last_ms[cls] || now_ms - g->last_ms[cls] >= DEEP_INTERVAL_MS)) {
		g->inflight = true;
		g->issued[cls]++;
		g->last_ms[cls] = now_ms;
		id = ++g->next_id;
	}
	pthread_mutex_unlock(&g->mu);
	return id;
}
static inline void deep_gate_done(struct deep_gate *g) {
	pthread_mutex_lock(&g->mu);
	g->inflight = false;
	pthread_mutex_unlock(&g->mu);
}
/* A new boot: the per-boot budgets and intervals start over (ids keep counting). */
static inline void deep_gate_boot(struct deep_gate *g) {
	pthread_mutex_lock(&g->mu);
	memset(g->last_ms, 0, sizeof(g->last_ms));
	memset(g->issued, 0, sizeof(g->issued));
	pthread_mutex_unlock(&g->mu);
}

/* ---- T1 ---- */
struct deep_t1 {
	bool valid;
	uint64_t frames, requests_at_change;
	unsigned flat_polls, next_fire;   /* polls since the last frame; the poll count at which a repeat may fire */
};
/* One call per poll (1 s) while the user is logged in and frames were presented. True at the fifth flat poll with requests rising since the last frame,
 * then again once a minute (60 more flat polls) until a frame arrives. */
static inline bool deep_t1_step(struct deep_t1 *s, uint64_t frames, uint64_t requests) {
	if (!s->valid || frames != s->frames) {
		s->valid = true;
		s->frames = frames;
		s->requests_at_change = requests;
		s->flat_polls = 0;
		s->next_fire = 5;
		return false;
	}
	s->flat_polls++;
	if (s->flat_polls >= s->next_fire && requests > s->requests_at_change) {
		s->next_fire = s->flat_polls + 60;
		return true;
	}
	return false;
}
static inline void deep_t1_reset(struct deep_t1 *s) { memset(s, 0, sizeof(*s)); }

/* ---- T3: the core's dump ---- */
/* `... ps5: trail a: seq=.. deep=<id>/<mask hex> ...`: a new nonzero id is a dump the core started on its own. */
static inline unsigned deep_core_line(const char *line, uint32_t *last_id, char *why, size_t why_size) {
	const char *a = strstr(line, "ps5: trail a:");
	if (!a)
		return DEEP_NONE;
	const char *d = strstr(a, " deep=");
	if (!d)
		return DEEP_NONE;
	char *end;
	const unsigned long id = strtoul(d + 6, &end, 10);
	if (end == d + 6 || *end != '/' || !id || id == *last_id)
		return DEEP_NONE;
	const unsigned long mask = strtoul(end + 1, NULL, 16);
	*last_id = (uint32_t)id;
	snprintf(why, why_size, "core-deep-%lu-mask-%lx", id, mask);
	return DEEP_T3_CORE;
}

/* ---- T7: markers ---- */
static inline unsigned deep_marker_line(const char *line, char *why, size_t why_size) {
	static const struct { const char *text, *why; } markers[] = {
		{"main thread was hanging", "marker-main-thread-hanging"},
		{"Key repeat discarded", "marker-key-repeat-discarded"},
		{"Out of memory: Killed", "marker-oom-kill"},
	};
	for (unsigned i = 0; i < sizeof(markers) / sizeof(markers[0]); i++)
		if (strstr(line, markers[i].text)) {
			snprintf(why, why_size, "%s", markers[i].why);
			return DEEP_T7_MARKER;
		}
	return DEEP_NONE;
}

/* ---- T4 / T5 / T6: the sampler's own lines ---- */
#define DEEP_PREV_KEYS 8
struct deep_sample {
	unsigned blocked_streak;
	bool blocked_fired;
	struct { char key[24]; uint64_t value; bool valid; } prev[DEEP_PREV_KEYS];
	uint64_t alloc_delta, memfree_kb;
	bool direct_rising, memfree_valid;
	bool t4_fired;
};

static inline uint64_t *deep_prev(struct deep_sample *s, const char *key, size_t keylen, bool *had) {
	unsigned free_slot = DEEP_PREV_KEYS;
	for (unsigned i = 0; i < DEEP_PREV_KEYS; i++) {
		if (s->prev[i].valid && strlen(s->prev[i].key) == keylen && !memcmp(s->prev[i].key, key, keylen)) {
			*had = true;
			return &s->prev[i].value;
		}
		if (!s->prev[i].valid && free_slot == DEEP_PREV_KEYS)
			free_slot = i;
	}
	*had = false;
	if (free_slot == DEEP_PREV_KEYS || keylen >= sizeof(s->prev[0].key))
		return NULL;
	memcpy(s->prev[free_slot].key, key, keylen);
	s->prev[free_slot].key[keylen] = '\0';
	s->prev[free_slot].valid = true;
	s->prev[free_slot].value = 0;
	return &s->prev[free_slot].value;
}

/* One forwarded guest line. Only lines `guest-sample <file> k=v ...` matter. Returns the class to fire (DEEP_NONE otherwise) and why. */
static inline unsigned deep_sample_line(struct deep_sample *s, const char *line, char *why, size_t why_size) {
	const char *p = strstr(line, "guest-sample ");
	if (!p)
		return DEEP_NONE;
	p += 13;
	const char *space = strchr(p, ' ');
	if (!space)
		return DEEP_NONE;
	const size_t name_len = (size_t)(space - p);
	const char *rest = space + 1;
	if (name_len == 13 && !memcmp(p, "/proc/loadavg", 13)) {   /* the first file of a sample: a new sample begins */
		s->alloc_delta = 0;
		s->direct_rising = false;
		s->memfree_valid = false;
		s->t4_fired = false;
		return DEEP_NONE;
	}
	if (name_len == 21 && !memcmp(p, "/proc/pressure/memory", 21)) {
		const char *f = strstr(rest, "full=avg10=");
		if (f && strtod(f + 11, NULL) >= 1.0) {
			snprintf(why, why_size, "psi-memory-full-avg10-%.2f", strtod(f + 11, NULL));
			return DEEP_T4_RECLAIM;
		}
		return DEEP_NONE;
	}
	if (name_len == 17 && !memcmp(p, "/proc/pressure/io", 17)) {
		const char *f = strstr(rest, "some=avg10=");
		if (f && strtod(f + 11, NULL) >= 10.0) {
			snprintf(why, why_size, "psi-io-some-avg10-%.2f", strtod(f + 11, NULL));
			return DEEP_T5_IO;
		}
		return DEEP_NONE;
	}
	if (name_len == 10 && !memcmp(p, "/proc/stat", 10)) {
		const char *b = strstr(rest, "procs_blocked=");
		if (!b)
			return DEEP_NONE;
		const unsigned long blocked = strtoul(b + 14, NULL, 10);
		if (blocked < 8) {
			s->blocked_streak = 0;
			s->blocked_fired = false;
			return DEEP_NONE;
		}
		if (++s->blocked_streak >= 2 && !s->blocked_fired) {
			s->blocked_fired = true;
			snprintf(why, why_size, "procs-blocked-%lu", blocked);
			return DEEP_T6_BLOCKED;
		}
		return DEEP_NONE;
	}
	if (name_len == 12 && !memcmp(p, "/proc/vmstat", 12)) {
		for (const char *t = rest; *t;) {
			const char *eq = strchr(t, '=');
			const char *end = strchr(t, ' ');
			if (!end)
				end = t + strlen(t);
			if (eq && eq < end) {
				const size_t key_len = (size_t)(eq - t);
				const bool alloc = key_len > 11 && !memcmp(t, "allocstall_", 11);
				const bool direct = key_len == 14 && !memcmp(t, "pgsteal_direct", 14);
				if (alloc || direct) {
					bool had;
					uint64_t *prev = deep_prev(s, t, key_len, &had);
					const uint64_t value = strtoull(eq + 1, NULL, 10);
					if (prev) {
						if (had && value > *prev) {
							if (alloc)
								s->alloc_delta += value - *prev;
							else
								s->direct_rising = true;
						}
						*prev = value;
					}
				}
			}
			t = *end ? end + 1 : end;
		}
		if (s->alloc_delta >= 20 && !s->t4_fired) {
			s->t4_fired = true;
			snprintf(why, why_size, "allocstall-delta-%llu", (unsigned long long)s->alloc_delta);
			return DEEP_T4_RECLAIM;
		}
	}
	if (name_len == 13 && !memcmp(p, "/proc/meminfo", 13)) {
		const char *m = strstr(rest, "MemFree=");
		if (m) {
			s->memfree_kb = strtoull(m + 8, NULL, 10);
			s->memfree_valid = true;
		}
	}
	if ((name_len == 12 || name_len == 13) && s->memfree_valid && s->direct_rising && s->memfree_kb < 32768 && !s->t4_fired) {
		s->t4_fired = true;
		snprintf(why, why_size, "memfree-%lluk-direct-reclaim", (unsigned long long)s->memfree_kb);
		return DEEP_T4_RECLAIM;
	}
	return DEEP_NONE;
}

#endif
