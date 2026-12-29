/* See direct_scanout.h. */
#include "direct_scanout.h"

#include <string.h>

const char *ps5_scanout_path_name(enum ps5_scanout_path path) {
	static const char *const names[PS5_PATH_COUNT] = {
		[PS5_PATH_DIRECT] = "direct",
		[PS5_PATH_CURSOR] = "cursor",
		[PS5_PATH_OVERLAY] = "overlay",
		[PS5_PATH_NOT_IMAGE] = "wl-shm",
		[PS5_PATH_LINEAR] = "linear",
		[PS5_PATH_SIZE] = "size",
		[PS5_PATH_ALIGNMENT] = "alignment",
		[PS5_PATH_EXTENT] = "extent",
		[PS5_PATH_REGISTERING] = "registering",
		[PS5_PATH_REGISTER_FAILED] = "register-failed",
		[PS5_PATH_NO_SLOT] = "no-slot",
		[PS5_PATH_UNPROVEN] = "render-wait-failed",
	};
	return (unsigned)path < PS5_PATH_COUNT ? names[path] : "?";
}

/* The buffer sizes libSceVideoOut 10.60 takes from a PS5 process whatever the display's mode is, each set of buffers its own (its table at 0x26fd0); the display scales them. */
static bool takes_size(uint32_t width, uint32_t height) {
	static const uint16_t widths[] = { 3840, 3680, 3520, 3360, 3200, 2880, 2560, 2240, 1920 };
	for (unsigned i = 0; i < sizeof(widths) / sizeof(widths[0]); i++)
		if (width == widths[i] && height * 16 == width * 9)
			return true;
	return false;
}

enum ps5_scanout_path ps5_scanout_qualify(const struct ps5_scanout_image *image, uint32_t width, uint32_t height) {
	if (image->linear)
		return PS5_PATH_LINEAR;
	if ((image->width != width || image->height != height) &&
			(!takes_size(image->width, image->height) || width * 9 != height * 16 || image->width > width))
		return PS5_PATH_SIZE;
	if ((uintptr_t)image->data % PS5_VO_ALIGNMENT)
		return PS5_PATH_ALIGNMENT;
	if (image->scattered || image->bytes < ps5_vo_image_bytes(image->width, image->height))
		return PS5_PATH_EXTENT;
	return PS5_PATH_DIRECT;
}

void ps5_direct_init(struct ps5_direct *d, const struct ps5_direct_ops *ops) {
	memset(d, 0, sizeof(*d));
	d->ops = *ops;
}

int ps5_direct_find(struct ps5_direct *d, const void *key) {
	for (int i = 0; i < (int)PS5_VO_GUESTS; i++) {
		struct ps5_direct_guest *g = &d->guest[i];
		if (g->key == key && !g->forgetting && atomic_load_explicit(&g->state, memory_order_acquire) != PS5_GUEST_FREE) {
			g->used_w = ++d->tick_w;
			return i;
		}
	}
	return -1;
}

int ps5_direct_claim(struct ps5_direct *d, void *key, const struct ps5_scanout_image *image) {
	for (int i = 0; i < (int)PS5_VO_GUESTS; i++) {
		struct ps5_direct_guest *g = &d->guest[i];
		if (atomic_load_explicit(&g->state, memory_order_acquire) != PS5_GUEST_FREE)
			continue;
		g->key = key;
		g->image = *image;
		g->forgetting = false;
		g->used_w = ++d->tick_w;
		g->dead = false;
		g->waiting = false;
		g->set = 0;
		g->used_d = 0;
		atomic_store_explicit(&g->state, PS5_GUEST_WANTED, memory_order_release);
		return i;
	}
	return -1;
}

int ps5_direct_oldest(struct ps5_direct *d, const void *keep_a, const void *keep_b, const void *keep_c) {
	int oldest = -1;
	for (int i = 0; i < (int)PS5_VO_GUESTS; i++) {
		const struct ps5_direct_guest *g = &d->guest[i];
		if (g->forgetting || atomic_load_explicit(&g->state, memory_order_acquire) == PS5_GUEST_FREE)
			return -1;
		if (g->key == keep_a || g->key == keep_b || g->key == keep_c)
			continue;
		if (oldest < 0 || g->used_w < d->guest[oldest].used_w)
			oldest = i;
	}
	return oldest;
}

bool ps5_direct_want(struct ps5_direct *d, int i) {
	int expected = PS5_GUEST_UNSET;
	return atomic_compare_exchange_strong_explicit(&d->guest[i].state, &expected, PS5_GUEST_WANTED,
		memory_order_acq_rel, memory_order_acquire);
}

enum ps5_guest_state ps5_direct_state(struct ps5_direct *d, int i) {
	return (enum ps5_guest_state)atomic_load_explicit(&d->guest[i].state, memory_order_acquire);
}

void ps5_direct_free(struct ps5_direct *d, int i) {
	d->guest[i].key = NULL;
	d->guest[i].forgetting = false;
	atomic_store_explicit(&d->guest[i].state, PS5_GUEST_FREE, memory_order_release);
}

static void publish(struct ps5_direct_guest *g, enum ps5_guest_state state) {
	atomic_store_explicit(&g->state, state, memory_order_release);
}

static bool set_in_use(const struct ps5_direct *d, unsigned set, uint32_t in_use) {
	for (unsigned i = 0; i < PS5_VO_GUESTS; i++)
		if (d->guest[i].set == (int)set && (in_use & (1u << i)))
			return true;
	return false;
}

/* The longest run of slots no set holds. */
static unsigned free_run(const struct ps5_direct *d, unsigned *first) {
	unsigned best = 0, run = 0;
	for (unsigned slot = PS5_VO_FIRST_SLOT; slot < PS5_VO_SLOTS; slot++) {
		bool taken = false;
		for (unsigned k = 1; k < PS5_VO_SETS && !taken; k++)
			taken = d->set[k].n != 0 && slot >= d->set[k].first && slot < d->set[k].first + d->set[k].n;
		run = taken ? 0 : run + 1;
		if (run > best) {
			best = run;
			*first = slot + 1 - run;
		}
	}
	return best;
}

/* A lone image fills PS5_VO_SET_MIN slots with itself: VideoOut keeps a buffer per slot and flips name its first one.  set[].n counts slots, not images. */
static void register_group(struct ps5_direct *d, unsigned set, unsigned first, const int *members, unsigned n) {
	void *data[PS5_VO_GUESTS];
	const unsigned slots = n < PS5_VO_SET_MIN ? PS5_VO_SET_MIN : n;
	for (unsigned j = 0; j < slots; j++)
		data[j] = d->guest[members[j < n ? j : 0]].image.data;
	if (d->ops.register_set(d->ops.ctx, set, first, data, slots, &d->guest[members[0]].image) != 0) {
		for (unsigned j = 0; j < n; j++)
			publish(&d->guest[members[j]], PS5_GUEST_FAILED);
		return;
	}
	d->set[set].n = slots;
	d->set[set].first = first;
	for (unsigned j = 0; j < n; j++) {
		struct ps5_direct_guest *g = &d->guest[members[j]];
		g->set = (int)set;
		g->slot = first + j;
		publish(g, PS5_GUEST_REGISTERED);
	}
}

/* Unregisters a set nothing on screen uses; its live images are collected into members.  False: VideoOut kept the set. */
static bool drop_set(struct ps5_direct *d, unsigned set, int *members, unsigned *n, unsigned *released) {
	if (d->ops.unregister_set(d->ops.ctx, set) != 0)
		return false;
	d->set[set].n = 0;
	for (int i = 0; i < (int)PS5_VO_GUESTS; i++) {
		struct ps5_direct_guest *g = &d->guest[i];
		if (g->set != (int)set)
			continue;
		g->set = 0;
		if (g->dead) {
			publish(g, PS5_GUEST_RELEASED);
			(*released)++;
		} else {
			members[(*n)++] = i;
		}
	}
	return true;
}

/* One set holds buffers of one size and format. */
static bool alike(const struct ps5_scanout_image *a, const struct ps5_scanout_image *b) {
	return a->format == b->format && a->width == b->width && a->height == b->height;
}

void ps5_direct_add(struct ps5_direct *d, int i, uint32_t in_use) {
	struct ps5_direct_guest *g = &d->guest[i];
	g->waiting = false;
	if (g->dead)
		return;
	if (g->set != 0) {
		publish(g, PS5_GUEST_REGISTERED);
		return;
	}
	g->used_d = ++d->tick_d;
	unsigned first = 0;
	for (unsigned k = 1; k < PS5_VO_SETS; k++)
		if (d->set[k].n == 0 && free_run(d, &first) >= PS5_VO_SET_MIN) {
			register_group(d, k, first, &i, 1);
			return;
		}
	/* No set or no slots left: the images of every set not in use join this one, newest first. */
	int members[PS5_VO_GUESTS];
	unsigned n = 0, released = 0, target = 0, second = 0;
	members[n++] = i;
	for (unsigned k = 1; k < PS5_VO_SETS; k++) {
		if (d->set[k].n != 0 && (set_in_use(d, k, in_use) || !drop_set(d, k, members, &n, &released)))
			continue;
		if (target == 0)
			target = k;
		else if (second == 0)
			second = k;
	}
	if (target == 0) {
		g->waiting = true;
		return;
	}
	for (unsigned a = 2; a < n; a++) {          /* members[0] is the new image; the rest by last use */
		const int m = members[a];
		unsigned b = a;
		for (; b > 1 && d->guest[members[b - 1]].used_d < d->guest[m].used_d; b--)
			members[b] = members[b - 1];
		members[b] = m;
	}
	const unsigned run = free_run(d, &first), room = run >= PS5_VO_SET_MIN ? run : 0;
	unsigned kept = 0;
	for (unsigned a = 0; a < n; a++) {
		struct ps5_direct_guest *m = &d->guest[members[a]];
		if (kept < room && alike(&m->image, &g->image))
			members[kept++] = members[a];
		else
			publish(m, PS5_GUEST_UNSET);        /* asks again when it is next shown */
	}
	if (kept == 0)
		return;
	/* Every other one goes to a second set if there is one, and slots for both. */
	int others[PS5_VO_GUESTS];
	unsigned half = (kept + 1) / 2, rest = kept - half;
	const unsigned slots = half < PS5_VO_SET_MIN ? PS5_VO_SET_MIN : half;
	if (second == 0 || rest == 0 || slots + (rest < PS5_VO_SET_MIN ? PS5_VO_SET_MIN : rest) > run) {
		register_group(d, target, first, members, kept);
		return;
	}
	for (unsigned a = 0; a < kept; a++)
		if (a % 2 != 0)
			others[a / 2] = members[a];
		else
			members[a / 2] = members[a];
	register_group(d, target, first, members, half);
	register_group(d, second, first + slots, others, rest);
}

void ps5_direct_defer(struct ps5_direct *d, int i) {
	if (d->guest[i].set == 0 && !d->guest[i].dead)
		publish(&d->guest[i], PS5_GUEST_UNSET);
}

void ps5_direct_remove(struct ps5_direct *d, int i) {
	d->guest[i].dead = true;
}

unsigned ps5_direct_collect(struct ps5_direct *d, uint32_t in_use) {
	unsigned released = 0;
	for (unsigned k = 1; k < PS5_VO_SETS; k++) {
		bool dead = false;
		for (unsigned i = 0; i < PS5_VO_GUESTS; i++)
			dead |= d->guest[i].set == (int)k && d->guest[i].dead;
		if (!dead || set_in_use(d, k, in_use))
			continue;
		int members[PS5_VO_GUESTS];
		unsigned n = 0;
		const unsigned first = d->set[k].first;
		if (drop_set(d, k, members, &n, &released) && n != 0)
			register_group(d, k, first, members, n);
	}
	for (unsigned i = 0; i < PS5_VO_GUESTS; i++) {
		struct ps5_direct_guest *g = &d->guest[i];
		const int state = atomic_load_explicit(&g->state, memory_order_acquire);
		if (g->dead && g->set == 0 && state != PS5_GUEST_RELEASED && state != PS5_GUEST_FREE) {
			publish(g, PS5_GUEST_RELEASED);
			released++;
		}
	}
	return released;
}

bool ps5_direct_add_waiting(struct ps5_direct *d, uint32_t in_use) {
	bool any = false;
	for (int i = 0; i < (int)PS5_VO_GUESTS; i++)
		if (d->guest[i].waiting && !d->guest[i].dead) {
			ps5_direct_add(d, i, in_use);
			any = true;
		}
	return any;
}

void ps5_direct_touch(struct ps5_direct *d, int i) {
	d->guest[i].used_d = ++d->tick_d;
}

int ps5_direct_slot(const struct ps5_direct *d, int i) {
	return d->guest[i].set != 0 ? (int)d->guest[i].slot : -1;
}

void ps5_direct_reregister(struct ps5_direct *d) {
	for (unsigned k = 1; k < PS5_VO_SETS; k++) {
		if (d->set[k].n == 0)
			continue;
		int members[PS5_VO_GUESTS];
		unsigned n = 0;
		for (unsigned i = 0; i < PS5_VO_GUESTS; i++)
			if (d->guest[i].set == (int)k) {
				members[d->guest[i].slot - d->set[k].first] = (int)i;
				d->guest[i].set = 0;
				n++;
			}
		d->set[k].n = 0;
		register_group(d, k, d->set[k].first, members, n);
	}
}

void ps5_done_commit(struct ps5_done_gate *gate, uint32_t seq, bool direct, bool guest_on_screen) {
	*gate = (struct ps5_done_gate){ .seq = seq, .at_flip = direct || guest_on_screen, .rendered = direct, .ok = direct };
}

bool ps5_done_render(struct ps5_done_gate *gate, uint32_t seq, bool ok) {
	if (!gate->at_flip || seq != gate->seq)
		return ok;
	gate->rendered = true;
	gate->ok = ok;
	return ok && gate->flipped;
}

bool ps5_done_flip(struct ps5_done_gate *gate, uint32_t seq) {
	if (!gate->at_flip || seq != gate->seq || gate->flipped)
		return false;
	gate->flipped = true;
	return gate->rendered && gate->ok;
}

#define PATH_WINDOW_NS 10000000000ull
#define PATH_LINES 12u

void ps5_path_init(struct ps5_path_log *log) {
	memset(log, 0, sizeof(*log));
	log->last = -1;
}

bool ps5_path_note(struct ps5_path_log *log, enum ps5_scanout_path path, uint64_t now_ns, unsigned *suppressed) {
	if (log->last == (int)path)
		return false;
	if (now_ns - log->window_ns >= PATH_WINDOW_NS) {
		log->window_ns = now_ns;
		log->lines = 0;
	}
	if (log->lines >= PATH_LINES) {
		log->suppressed++;
		return false;       /* last stays: the path in use is written once the window opens */
	}
	log->lines++;
	log->last = (int)path;
	*suppressed = log->suppressed;
	log->suppressed = 0;
	return true;
}
