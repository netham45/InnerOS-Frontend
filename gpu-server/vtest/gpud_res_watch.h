/* What a guest GL context does with the textures of one shape (`gpud res watch`): the command sequence of Spotify's video frames, from its own stream.
 *
 * Why: Spotify's video (flatpak Electron, GL contexts of the Chromium GPU process) is corrupt from its first frame.  The log held the lifetime of its R10G10B10A2 / bind 0x14000a textures
 * (`gpud res create|attach|unref`), a sample of its transfers, and nothing of what the context then DID with them: which views it made of the texture and in which format, which context
 * rendered into it, which sampled it, what was copied into it and from where, in what order.  A resource the creating code marks as watched is followed through every submit stream:
 *   - CREATE_OBJECT of a SURFACE or SAMPLER_VIEW on it (the view's format, level, layers or swizzle) is remembered under its object handle, DESTROY_OBJECT forgets it;
 *   - SET_FRAMEBUFFER_STATE naming a remembered surface starts "rendering into" it; CLEAR and DRAW_VBO after that are counted against it until another framebuffer is set;
 *   - SET_SAMPLER_VIEWS naming a remembered view is a sample of it;
 *   - BLIT, RESOURCE_COPY_REGION, RESOURCE_INLINE_WRITE, CLEAR_TEXTURE, TRANSFER3D and COPY_TRANSFER3D that name it as source or destination are printed whole.
 * One line per submit batch that did any of it, the events in stream order.  Object handles are per guest context; the state belongs to the connection (a guest context), so a view made in one
 * batch is found in the next.
 *
 * Bounded: its own token bucket per connection (the first GPUD_WATCH_BURST lines, then GPUD_WATCH_PER_S a second, the dropped lines counted into `skipped=` of the next), at most
 * GPUD_WATCH_EVENTS events a line (the rest counted).  Pure helpers: no allocation, no locks, no logging (tests/vtest-res-watch.c drives them). */
#ifndef PS5WL_GPUD_RES_WATCH_H
#define PS5WL_GPUD_RES_WATCH_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "gpud_res_trace.h"

#define GPUD_WATCH_OBJS 32u             /* views of watched textures a connection remembers (the oldest is forgotten first) */
#define GPUD_WATCH_EVENTS 24u           /* events of one batch that are printed */
#define GPUD_WATCH_BURST 400u           /* lines a connection may print at once */
#define GPUD_WATCH_PER_S 10u            /* lines a second after that */

#define GPUD_CCMD_CREATE_OBJECT 1u
#define GPUD_CCMD_DESTROY_OBJECT 3u
#define GPUD_CCMD_SET_FRAMEBUFFER_STATE 5u
#define GPUD_CCMD_CLEAR 7u
#define GPUD_CCMD_DRAW_VBO 8u
#define GPUD_CCMD_RESOURCE_INLINE_WRITE 9u
#define GPUD_CCMD_SET_SAMPLER_VIEWS 10u
#define GPUD_CCMD_BLIT 16u
#define GPUD_CCMD_RESOURCE_COPY_REGION 17u
#define GPUD_CCMD_CLEAR_TEXTURE 47u
#define GPUD_OBJ_SAMPLER_VIEW 6u        /* enum virgl_object_type */
#define GPUD_OBJ_SURFACE 8u

struct gpud_watch_obj {
    uint32_t handle, res, type;         /* handle 0 = empty slot */
};

struct gpud_watch {
    struct gpud_watch_obj obj[GPUD_WATCH_OBJS];
    uint32_t next;                      /* the slot the next view takes when none is empty */
    uint32_t fb_res;                    /* the watched texture the framebuffer renders into now (0: none) */
    uint64_t at_ms;                     /* the last refill of the bucket */
    uint32_t tokens, skipped;
    bool started;
};

static inline bool gpud_watch_ready(struct gpud_watch *w, uint64_t now_ms)
{
    if (!w->started) {
        w->started = true;
        w->at_ms = now_ms;
        w->tokens = GPUD_WATCH_BURST;
    } else if (now_ms > w->at_ms) {
        const uint64_t add = (now_ms - w->at_ms) * GPUD_WATCH_PER_S / 1000u;

        if (add != 0) {
            w->tokens = w->tokens + add >= GPUD_WATCH_BURST ? GPUD_WATCH_BURST : w->tokens + (uint32_t)add;
            w->at_ms += add * 1000u / GPUD_WATCH_PER_S;
        }
    }
    return w->tokens != 0;
}

/* Spends a token and returns how many lines were dropped before it; UINT32_MAX (and the drop counted) without one. */
static inline uint32_t gpud_watch_take(struct gpud_watch *w, uint64_t now_ms)
{
    uint32_t skipped;

    if (!gpud_watch_ready(w, now_ms)) {
        w->skipped++;
        return UINT32_MAX;
    }
    w->tokens--;
    skipped = w->skipped;
    w->skipped = 0;
    return skipped;
}

static inline struct gpud_watch_obj *gpud_watch_find(struct gpud_watch *w, uint32_t handle, uint32_t type)
{
    uint32_t i;

    for (i = 0; i < GPUD_WATCH_OBJS; i++)
        if (w->obj[i].handle == handle && w->obj[i].type == type && handle != 0)
            return &w->obj[i];
    return NULL;
}

static inline void gpud_watch_remember(struct gpud_watch *w, uint32_t handle, uint32_t res, uint32_t type)
{
    struct gpud_watch_obj *o = gpud_watch_find(w, handle, type);
    uint32_t i;

    for (i = 0; o == NULL && i < GPUD_WATCH_OBJS; i++)
        if (w->obj[i].handle == 0)
            o = &w->obj[i];
    if (o == NULL) {
        o = &w->obj[w->next++ % GPUD_WATCH_OBJS];
    }
    o->handle = handle, o->res = res, o->type = type;
}

struct gpud_watch_scan {
    struct gpud_watch *w;
    bool (*is)(void *, uint32_t);       /* is this resource id watched */
    void *ctx;
    const uint32_t *dw;
    char *out;
    size_t cap, at;
    uint32_t events, shown, draws;      /* events seen, events printed, DRAW_VBOs pending against w->fb_res */
};

static inline void gpud_watch_say(struct gpud_watch_scan *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static inline void gpud_watch_say(struct gpud_watch_scan *s, const char *fmt, ...)
{
    va_list va;
    int n;

    s->events++;
    if (s->shown >= GPUD_WATCH_EVENTS || s->at + 1u >= s->cap)
        return;
    va_start(va, fmt);
    n = vsnprintf(s->out + s->at, s->cap - s->at, fmt, va);
    va_end(va);
    if (n < 0)
        return;
    s->at += (size_t)n < s->cap - s->at ? (size_t)n : s->cap - s->at - 1u;
    s->shown++;
}

static inline void gpud_watch_flush_draws(struct gpud_watch_scan *s)
{
    if (s->draws != 0 && s->w->fb_res != 0)
        gpud_watch_say(s, " draw>%u x%u", s->w->fb_res, s->draws);
    s->draws = 0;
}

/* word `i` of the command at `off`, 0 when the command is shorter (the walk has already proved off + len < words) */
static inline uint32_t gpud_watch_w(const struct gpud_watch_scan *s, uint32_t off, uint32_t len, uint32_t i)
{
    return i <= len ? s->dw[off + i] : 0;
}

static inline void gpud_watch_cmd(void *ctx, uint32_t off, uint32_t op, uint32_t len)
{
    struct gpud_watch_scan *s = ctx;
    struct gpud_watch *w = s->w;
    const uint32_t hdr = s->dw[off], type = (hdr >> 8) & 0xffu;
    uint32_t i;

    switch (op) {
    case GPUD_CCMD_CREATE_OBJECT:
        if ((type == GPUD_OBJ_SURFACE || type == GPUD_OBJ_SAMPLER_VIEW) && len >= 5u && s->is(s->ctx, s->dw[off + 2])) {
            gpud_watch_flush_draws(s);
            gpud_watch_remember(w, s->dw[off + 1], s->dw[off + 2], type);
            if (type == GPUD_OBJ_SURFACE)
                gpud_watch_say(s, " mk-surface h=%u res=%u fmt=%u lvl=%u layers=%#x", s->dw[off + 1], s->dw[off + 2], s->dw[off + 3], s->dw[off + 4], gpud_watch_w(s, off, len, 5));
            else
                gpud_watch_say(s, " mk-view h=%u res=%u fmt=%u layer=%u lvl=%#x swz=%#x", s->dw[off + 1], s->dw[off + 2], s->dw[off + 3], s->dw[off + 4], gpud_watch_w(s, off, len, 5),
                               gpud_watch_w(s, off, len, 6));
        }
        break;
    case GPUD_CCMD_DESTROY_OBJECT: {
        struct gpud_watch_obj *o = len >= 1u ? gpud_watch_find(w, s->dw[off + 1], type) : NULL;

        if (o != NULL) {
            gpud_watch_flush_draws(s);
            gpud_watch_say(s, " rm-%s h=%u res=%u", o->type == GPUD_OBJ_SURFACE ? "surface" : "view", o->handle, o->res);
            memset(o, 0, sizeof(*o));
        }
        break;
    }
    case GPUD_CCMD_SET_FRAMEBUFFER_STATE: {
        const uint32_t ncb = gpud_watch_w(s, off, len, 1);
        uint32_t res = 0;
        struct gpud_watch_obj *o = len >= 2u ? gpud_watch_find(w, s->dw[off + 2], GPUD_OBJ_SURFACE) : NULL;

        if (o != NULL)
            res = o->res;
        for (i = 0; res == 0 && i < ncb && 3u + i <= len; i++) {
            o = gpud_watch_find(w, s->dw[off + 3u + i], GPUD_OBJ_SURFACE);
            if (o != NULL)
                res = o->res;
        }
        if (res != w->fb_res) {
            gpud_watch_flush_draws(s);
            gpud_watch_say(s, res != 0 ? " fb=%u" : " fb-off(was %u)", res != 0 ? res : w->fb_res);
        }
        w->fb_res = res;
        break;
    }
    case GPUD_CCMD_CLEAR:
        if (w->fb_res != 0) {
            float c[4];

            for (i = 0; i < 4; i++) {
                const uint32_t bits = gpud_watch_w(s, off, len, 2 + i);

                memcpy(&c[i], &bits, sizeof(c[i]));
            }
            gpud_watch_flush_draws(s);
            gpud_watch_say(s, " clear>%u buffers=%#x rgba=%g,%g,%g,%g", w->fb_res, gpud_watch_w(s, off, len, 1), c[0], c[1], c[2], c[3]);
        }
        break;
    case GPUD_CCMD_DRAW_VBO:
        if (w->fb_res != 0)
            s->draws++;
        break;
    case GPUD_CCMD_SET_SAMPLER_VIEWS:
        for (i = 3; i <= len; i++) {
            const struct gpud_watch_obj *o = gpud_watch_find(w, s->dw[off + i], GPUD_OBJ_SAMPLER_VIEW);

            if (o != NULL) {
                gpud_watch_flush_draws(s);
                gpud_watch_say(s, " sample h=%u res=%u stage=%u slot=%u", o->handle, o->res, gpud_watch_w(s, off, len, 1), gpud_watch_w(s, off, len, 2) + (i - 3u));
            }
        }
        break;
    case GPUD_CCMD_BLIT:
        if (len >= 21u && (s->is(s->ctx, s->dw[off + 4]) || s->is(s->ctx, s->dw[off + 13]))) {
            gpud_watch_flush_draws(s);
            gpud_watch_say(s, " blit dst=%u(fmt %u lvl %u %u,%u+%ux%u) src=%u(fmt %u lvl %u %u,%u+%ux%u) mask=%#x", s->dw[off + 4], s->dw[off + 6], s->dw[off + 5], s->dw[off + 7], s->dw[off + 8],
                           s->dw[off + 10], s->dw[off + 11], s->dw[off + 13], s->dw[off + 15], s->dw[off + 14], s->dw[off + 16], s->dw[off + 17], s->dw[off + 19], s->dw[off + 20],
                           s->dw[off + 1] & 0xffu);
        }
        break;
    case GPUD_CCMD_RESOURCE_COPY_REGION:
        if (len >= 13u && (s->is(s->ctx, s->dw[off + 1]) || s->is(s->ctx, s->dw[off + 6]))) {
            gpud_watch_flush_draws(s);
            gpud_watch_say(s, " copy-region dst=%u(lvl %u %u,%u) src=%u(lvl %u %u,%u+%ux%u)", s->dw[off + 1], s->dw[off + 2], s->dw[off + 3], s->dw[off + 4], s->dw[off + 6], s->dw[off + 7],
                           s->dw[off + 8], s->dw[off + 9], s->dw[off + 11], s->dw[off + 12]);
        }
        break;
    case GPUD_CCMD_RESOURCE_INLINE_WRITE:
        if (len >= 11u && s->is(s->ctx, s->dw[off + 1])) {
            gpud_watch_flush_draws(s);
            gpud_watch_say(s, " inline-write res=%u lvl=%u box=%u,%u+%ux%u stride=%u data_dwords=%u", s->dw[off + 1], s->dw[off + 2], s->dw[off + 6], s->dw[off + 7], s->dw[off + 9], s->dw[off + 10],
                           s->dw[off + 4], len - 11u);
        }
        break;
    case GPUD_CCMD_CLEAR_TEXTURE:
        if (len >= 8u && s->is(s->ctx, s->dw[off + 1])) {
            gpud_watch_flush_draws(s);
            gpud_watch_say(s, " clear-texture res=%u lvl=%u box=%u,%u+%ux%u", s->dw[off + 1], s->dw[off + 2], s->dw[off + 3], s->dw[off + 4], s->dw[off + 6], s->dw[off + 7]);
        }
        break;
    case GPUD_CCMD_TRANSFER3D:
    case GPUD_CCMD_COPY_TRANSFER3D: {
        struct gpud_xfer x;

        if (gpud_xfer_decode(s->dw, off, op, len, &x) && (s->is(s->ctx, x.res) || (op == GPUD_CCMD_COPY_TRANSFER3D && s->is(s->ctx, x.src)))) {
            gpud_watch_flush_draws(s);
            if (op == GPUD_CCMD_COPY_TRANSFER3D)
                gpud_watch_say(s, " copy-xfer dst=%u %s src=%u box=%u,%u,%u+%ux%ux%u lvl=%u stride=%u layer_stride=%u off=%u flags=%#x", x.res, x.from_host ? "from-host" : "to-host", x.src, x.x, x.y, x.z,
                               x.w, x.h, x.d, x.level, x.stride, x.layer_stride, x.offset, x.flags);
            else
                gpud_watch_say(s, " xfer res=%u %s box=%u,%u,%u+%ux%ux%u lvl=%u stride=%u layer_stride=%u off=%u", x.res, x.from_host ? "from-host" : "to-host", x.x, x.y, x.z, x.w, x.h, x.d, x.level,
                               x.stride, x.layer_stride, x.offset);
        }
        break;
    }
    default:
        break;
    }
}

/* The events of one batch in stream order, written to `out` (each event starts with a space; "" when the batch did nothing to a watched texture).  Returns how many events the batch held. */
static inline uint32_t gpud_watch_scan_batch(struct gpud_watch *w, bool (*is)(void *, uint32_t), void *ctx, const uint32_t *dw, uint32_t words, uint32_t max_cmd, char *out, size_t cap)
{
    struct gpud_watch_scan s = { w, is, ctx, dw, out, cap, 0, 0, 0, 0 };

    if (cap == 0)
        return 0;
    out[0] = '\0';
    gpud_stream_walk(dw, words, max_cmd, gpud_watch_cmd, &s);
    gpud_watch_flush_draws(&s);
    if (s.events > s.shown && s.at + 1u < cap)
        snprintf(out + s.at, cap - s.at, " (+%u more)", s.events - s.shown);
    return s.events;
}

#endif
