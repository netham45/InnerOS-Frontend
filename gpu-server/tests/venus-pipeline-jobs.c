/* Pipeline creation beside the main ring (vkr 0170, core vkr_pipeline_jobs.c): the real ring thread, the real pipeline handlers and decoder, a fake driver whose
 * vkCreateComputePipelines "compiles" for a while, and a guest that writes the Venus driver's own encoding of vkCreateComputePipelines (async: no reply), vkDestroyPipeline,
 * vkDestroyShaderModule and vkResetDescriptorPool into the ring.  Every scenario runs with the jobs off (the old way: the ring thread compiles) and on; what must hold:
 *  1. the ring goes on: commands behind a compile are done long before it ends (on), and wait for it (off);
 *  2. a vkDestroyPipeline of a pipeline being made waits for it and destroys the native handle the create made (the decoder's lookup);
 *  3. vkDestroyShaderModule waits for a compile that names the module: the native destroy comes after the native create ended;
 *  4. the native calls are the same calls, in an order the same dependencies make (parity, compared by object);
 *  5. several creates run on several workers at once (on: about count/workers compiles long; off: the sum);
 *  6. a create that asks for a reply is run inline (the guest waits for the handle);
 *  7. a create the driver fails leaves no object and makes a later use fatal, in both modes;
 *  8. stopping the ring with a compile in flight ends and does not lose the context.
 * Built against the Venus driver's encoders (meson option venus_driver_dir).  Timing margins are wide (compile 150 ms); a loaded host only makes the "off" figures larger. */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "venus_metrics.h"
#include "vkr_context.h"
#include "vkr_descriptor_set.h"
#include "vkr_device.h"
#include "vkr_pipeline.h"
#include "vkr_pipeline_jobs.h"
#include "vkr_render_pass.h"
#include "vkr_ring.h"
#include "enc.h"

enum { RING_BYTES = 128 * 1024, HEAD_OFF = 0, TAIL_OFF = 64, STATUS_OFF = 128, BUFFER_OFF = 192, EXTRA_BYTES = 64, REPLY_BYTES = 4096 };
enum { DEV = 513, LAYOUT = 600, MODULE = 650, CACHE = 660, POOL = 100, COMPILE_MS = 150 };

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec;
}
static void sleep_ms(unsigned ms)
{
    struct timespec t = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    nanosleep(&t, NULL);
}

/* ---- the fake driver: an ordered log of what the native calls saw ---- */
enum event_kind { EV_CREATE_BEGIN, EV_CREATE_END, EV_DESTROY_PIPELINE, EV_DESTROY_MODULE, EV_DESTROY_LAYOUT, EV_RESET, EV_DESTROY_CACHE };
struct event { uint64_t t; enum event_kind kind; uint64_t a, b; };
static struct event events[1024];
static unsigned nevents;
static pthread_mutex_t events_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint_fast64_t next_native;
static unsigned compile_ms, fail_native_layout_calls;
static atomic_uint resets;

static void log_event(enum event_kind kind, uint64_t a, uint64_t b)
{
    pthread_mutex_lock(&events_lock);
    assert(nevents < 1024);
    events[nevents++] = (struct event){ now_ns(), kind, a, b };
    pthread_mutex_unlock(&events_lock);
}

static VKAPI_ATTR VkResult VKAPI_CALL fake_create_compute(VkDevice dev, VkPipelineCache cache, uint32_t count, const VkComputePipelineCreateInfo *infos,
                                                          const VkAllocationCallbacks *alloc, VkPipeline *out)
{
    /* what the driver was handed: the native handles of the layout and the module (a == module, b == layout) */
    log_event(EV_CREATE_BEGIN, (uint64_t)(uintptr_t)infos[0].stage.module, (uint64_t)(uintptr_t)infos[0].layout);
    /* the pipelines on layout 601 (native 7001) are the slow ones */
    sleep_ms((uint64_t)(uintptr_t)infos[0].layout == 7001 ? 2 * compile_ms : compile_ms);
    VkResult result = VK_SUCCESS;
    for (uint32_t i = 0; i < count; i++) {
        if (fail_native_layout_calls && (uint64_t)(uintptr_t)infos[i].layout == 9999) {
            out[i] = VK_NULL_HANDLE;
            result = VK_ERROR_INITIALIZATION_FAILED;
        } else {
            out[i] = (VkPipeline)atomic_fetch_add(&next_native, 1);
        }
    }
    log_event(EV_CREATE_END, (uint64_t)(uintptr_t)out[0], (uint64_t)(uintptr_t)infos[0].stage.module);
    return result;
}
static VKAPI_ATTR void VKAPI_CALL fake_destroy_pipeline(VkDevice dev, VkPipeline p, const VkAllocationCallbacks *a) { log_event(EV_DESTROY_PIPELINE, (uint64_t)(uintptr_t)p, 0); }
static VKAPI_ATTR void VKAPI_CALL fake_destroy_module(VkDevice dev, VkShaderModule m, const VkAllocationCallbacks *a) { log_event(EV_DESTROY_MODULE, (uint64_t)(uintptr_t)m, 0); }
static VKAPI_ATTR void VKAPI_CALL fake_destroy_layout(VkDevice dev, VkPipelineLayout l, const VkAllocationCallbacks *a) { log_event(EV_DESTROY_LAYOUT, (uint64_t)(uintptr_t)l, 0); }
static VKAPI_ATTR void VKAPI_CALL fake_destroy_cache(VkDevice dev, VkPipelineCache c, const VkAllocationCallbacks *a) { log_event(EV_DESTROY_CACHE, (uint64_t)(uintptr_t)c, 0); }
static VKAPI_ATTR VkResult VKAPI_CALL fake_reset(VkDevice dev, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags)
{
    atomic_fetch_add(&resets, 1);
    return VK_SUCCESS;
}

/* ---- the rig ---- */
struct rig {
    struct vkr_context *c;
    struct vkr_ring *ring;
    uint8_t *mem;
    uint32_t cur;
    struct vkr_resource memory;
    struct vkr_device dev;
    struct vkr_object *layout, *bad_layout, *module, *cache, *module2, *layout2;
    struct vkr_descriptor_pool *pool;
    uint64_t next_id;
};

static struct rig *rig_start(unsigned workers)
{
    struct rig *r = calloc(1, sizeof(*r));
    struct vkr_context *c = calloc(1, sizeof(*c));
    assert(r && c);
    r->c = c;
    c->ctx_id = 45;
    c->stream_workers = 3;
    c->pipeline_workers = workers;
    assert(mtx_init(&c->object_mutex, mtx_plain) == thrd_success);
    assert(mtx_init(&c->resource_mutex, mtx_plain) == thrd_success);
    assert(mtx_init(&c->lane_guard, mtx_plain) == thrd_success);
    assert(mtx_init(&c->wait_ring.mutex, mtx_plain) == thrd_success);
    assert(cnd_init(&c->wait_ring.cond) == thrd_success);
    list_inithead(&c->rings);
    assert(vkr_object_table_init(&c->object_table));
    assert(vkr_object_table_init(&c->set_table));
    c->resource_table = _mesa_hash_table_create(NULL, _mesa_hash_u32, _mesa_key_u32_equal);
    assert(c->resource_table);
    vkr_pjobs_init(&c->pjobs);
    atomic_init(&c->cs_fatal_error, false);
    assert(vkr_cs_decoder_init(&c->decoder, c) == thrd_success);
    c->dispatch.data = c;
    c->dispatch.decoder = (struct vn_cs_decoder *)&c->decoder;
    vkr_context_init_descriptor_pool_dispatch(c);
    vkr_context_init_descriptor_set_dispatch(c);
    vkr_context_init_shader_module_dispatch(c);
    vkr_context_init_pipeline_layout_dispatch(c);
    vkr_context_init_pipeline_cache_dispatch(c);
    vkr_context_init_pipeline_dispatch(c);

    r->dev = (struct vkr_device){ .base = { .id = DEV, .type = VK_OBJECT_TYPE_DEVICE, .handle.device = (VkDevice)(uintptr_t)13 },
        .proc_table = { .CreateComputePipelines = fake_create_compute, .DestroyPipeline = fake_destroy_pipeline, .DestroyShaderModule = fake_destroy_module, .DestroyPipelineLayout = fake_destroy_layout, .DestroyPipelineCache = fake_destroy_cache,
                        .ResetDescriptorPool = fake_reset } };
    assert(mtx_init(&r->dev.object_mutex, mtx_plain) == thrd_success);
    list_inithead(&r->dev.objects);
    vkr_context_add_object(c, &r->dev.base);
    /* heap objects that belong to the device, as the handlers' own are: a destroy frees them */
    struct vkr_object **objs[] = { &r->layout, &r->bad_layout, &r->module, &r->module2, &r->cache, &r->layout2 };
    const struct { uint64_t id; VkObjectType type; uint64_t native; } specs[] = {
        { LAYOUT, VK_OBJECT_TYPE_PIPELINE_LAYOUT, 7000 }, { 9999, VK_OBJECT_TYPE_PIPELINE_LAYOUT, 9999 }, { MODULE, VK_OBJECT_TYPE_SHADER_MODULE, 7100 },
        { MODULE + 1, VK_OBJECT_TYPE_SHADER_MODULE, 7101 }, { CACHE, VK_OBJECT_TYPE_PIPELINE_CACHE, 7200 }, { 601, VK_OBJECT_TYPE_PIPELINE_LAYOUT, 7001 },
    };
    for (unsigned i = 0; i < 6; i++) {
        *objs[i] = calloc(1, sizeof(struct vkr_object));
        **objs[i] = (struct vkr_object){ .id = specs[i].id, .type = specs[i].type, .handle.u64 = specs[i].native };
        vkr_device_add_object(c, &r->dev, *objs[i]);
    }
    r->pool = calloc(1, sizeof(*r->pool));
    r->pool->base = (struct vkr_object){ .id = POOL, .type = VK_OBJECT_TYPE_DESCRIPTOR_POOL, .handle.u64 = 2000 };
    vkr_context_add_object(c, &r->pool->base);

    const size_t total = BUFFER_OFF + RING_BYTES + EXTRA_BYTES + REPLY_BYTES;
    r->mem = aligned_alloc(4096, (total + 4095) & ~4095ul);
    assert(r->mem);
    memset(r->mem, 0, total);
    r->memory = (struct vkr_resource){ .res_id = 1, .fd_type = VIRGL_RESOURCE_FD_SHM, .u.data = r->mem, .size = total };
    assert(_mesa_hash_table_insert(c->resource_table, &r->memory.res_id, &r->memory));
    struct vkr_ring_layout rl = {
        .resource = &r->memory, .head = { HEAD_OFF, HEAD_OFF + 4 }, .tail = { TAIL_OFF, TAIL_OFF + 4 }, .status = { STATUS_OFF, STATUS_OFF + 4 },
        .buffer = { BUFFER_OFF, BUFFER_OFF + RING_BYTES }, .extra = { BUFFER_OFF + RING_BYTES, BUFFER_OFF + RING_BYTES + EXTRA_BYTES },
    };
    r->ring = vkr_ring_create(&rl, c, UINT64_C(1) << 40);
    assert(r->ring);
    r->ring->id = 7;
    list_add(&r->ring->head, &c->rings);
    vkr_cs_encoder_set_stream(&r->ring->encoder, &r->memory, BUFFER_OFF + RING_BYTES + EXTRA_BYTES, REPLY_BYTES);
    vkr_ring_start(r->ring);
    assert(r->ring->started);
    r->next_id = 5000;
    return r;
}

static atomic_uint *head_of(struct rig *r) { return (atomic_uint *)(r->mem + HEAD_OFF); }

static void submit(struct rig *r, const uint8_t *data, size_t n)
{
    const size_t off = r->cur & (RING_BYTES - 1);
    assert(r->cur + n - atomic_load(head_of(r)) <= RING_BYTES);
    if (off + n <= RING_BYTES) {
        memcpy(r->mem + BUFFER_OFF + off, data, n);
    } else {
        memcpy(r->mem + BUFFER_OFF + off, data, RING_BYTES - off);
        memcpy(r->mem + BUFFER_OFF, data + (RING_BYTES - off), n - (RING_BYTES - off));
    }
    r->cur += n;
    atomic_store_explicit((atomic_uint *)(r->mem + TAIL_OFF), r->cur, memory_order_release);
}

/* ms until the head reaches the tail; -1 when it does not within the limit */
static double wait_head(struct rig *r, unsigned limit_ms)
{
    const uint64_t t0 = now_ns();
    while ((int32_t)(atomic_load_explicit(head_of(r), memory_order_acquire) - r->cur) < 0) {
        if (now_ns() - t0 > limit_ms * 1000000ull)
            return -1;
        sched_yield();
    }
    return (now_ns() - t0) / 1e6;
}

static void create(struct rig *r, uint64_t pipeline, uint64_t layout, uint64_t module, uint32_t flags)
{
    uint8_t buf[4096];
    submit(r, buf, enc_create_compute(buf, flags, DEV, CACHE, layout, module, pipeline));
}
static void destroy_pipeline(struct rig *r, uint64_t pipeline)
{
    uint8_t buf[4096];
    submit(r, buf, enc_destroy_pipeline(buf, DEV, pipeline));
}
static void destroy_module(struct rig *r, uint64_t module)
{
    uint8_t buf[4096];
    submit(r, buf, enc_destroy_module(buf, DEV, module));
}
static void destroy_layout(struct rig *r, uint64_t layout)
{
    uint8_t buf[4096];
    submit(r, buf, enc_destroy_layout(buf, DEV, layout));
}
static void destroy_cache(struct rig *r, uint64_t cache)
{
    uint8_t buf[4096];
    submit(r, buf, enc_destroy_cache(buf, DEV, cache));
}
static void resets_n(struct rig *r, unsigned n)
{
    uint8_t buf[4096];
    for (unsigned i = 0; i < n; i++)
        submit(r, buf, enc_reset(buf, DEV, POOL));
}

/* the jobs end (a stop would drop the queued ones and wait for the running ones) */
static void drain(struct rig *r)
{
    for (unsigned i = 0; i < 2000 && atomic_load(&r->c->pjobs.pending); i++)
        sleep_ms(5);
    assert(!atomic_load(&r->c->pjobs.pending));
}

static void rig_stop(struct rig *r)
{
    assert(vkr_ring_stop(r->ring));
}

static void events_reset(void)
{
    pthread_mutex_lock(&events_lock);
    nevents = 0;
    pthread_mutex_unlock(&events_lock);
    atomic_store(&resets, 0);
    atomic_store(&next_native, 70000);
}

static const struct event *find(enum event_kind kind, unsigned nth)
{
    for (unsigned i = 0; i < nevents; i++)
        if (events[i].kind == kind && !nth--)
            return &events[i];
    return NULL;
}
static unsigned count(enum event_kind kind)
{
    unsigned n = 0;
    for (unsigned i = 0; i < nevents; i++)
        n += events[i].kind == kind;
    return n;
}

/* ---- the scenarios, each for workers = 0 (the ring compiles) and 3 ---- */

/* 1: the ring goes on behind a compile */
static double scenario_goes_on(unsigned workers)
{
    events_reset();
    struct rig *r = rig_start(workers);
    create(r, 5001, LAYOUT, MODULE, 0);
    resets_n(r, 300);
    const double ms = wait_head(r, 5000);
    assert(ms >= 0);
    /* the head passed the last reset: with the jobs, 300 resets did not wait for the compile; either way all 300 ran */
    assert(atomic_load(&resets) == 300);
    for (unsigned i = 0; i < 1000 && atomic_load(&r->c->pjobs.pending); i++)
        sleep_ms(5);
    rig_stop(r);
    assert(!vkr_context_get_fatal(r->c));
    assert(vkr_context_get_object(r->c, 5001));  /* made, inline or by a job */
    return ms;
}

/* 2 and 3: destroys wait for what they must wait for; returns the milliseconds the ring took to get past them and fills the order of the events */
struct order { double ms; uint64_t native_pipeline, destroyed_pipeline, destroyed_module; uint64_t create_end, destroy_module_at, destroy_pipeline_at; unsigned creates; bool fatal; };
static struct order scenario_destroys(unsigned workers)
{
    events_reset();
    struct rig *r = rig_start(workers);
    create(r, 5001, LAYOUT, MODULE, 0);        /* uses MODULE */
    destroy_module(r, MODULE);                  /* may not run before the compile that names it ends */
    create(r, 5002, LAYOUT, MODULE + 1, 0);     /* a second one, on module 2 */
    destroy_pipeline(r, 5001);                  /* the id is being made: the lookup waits, the handle the create made is destroyed */
    resets_n(r, 10);
    struct order o = { .ms = wait_head(r, 10000) };
    assert(o.ms >= 0);
    drain(r);
    rig_stop(r);
    /* the pipeline made on MODULE (native 7100) is 5001's */
    const struct event *ce = NULL, *dm = find(EV_DESTROY_MODULE, 0), *dp = find(EV_DESTROY_PIPELINE, 0);
    for (unsigned i = 0; i < nevents; i++)
        if (events[i].kind == EV_CREATE_END && events[i].b == 7100)
            ce = &events[i];
    assert(ce && dm && dp);
    o.native_pipeline = ce->a;
    o.create_end = ce->t;
    o.destroyed_module = dm->a;
    o.destroy_module_at = dm->t;
    o.destroyed_pipeline = dp->a;
    o.destroy_pipeline_at = dp->t;
    o.creates = count(EV_CREATE_BEGIN);
    o.fatal = vkr_context_get_fatal(r->c);
    assert(!vkr_context_get_object(r->c, 5001));      /* destroyed */
    assert(vkr_context_get_object(r->c, 5002));
    return o;
}

/* 3b: the destroy of a module (or a layout) a compile names does not hold the ring up: it goes at once from the table and natively after the compile ends */
struct late { double ms; uint64_t create_end, destroyed_at, destroyed_handle; bool gone; };
static struct late scenario_late_destroy(unsigned workers, bool layout)
{
    events_reset();
    struct rig *r = rig_start(workers);
    create(r, 5001, layout ? 601 : LAYOUT, MODULE, 0);
    if (layout)
        destroy_layout(r, 601);
    else
        destroy_module(r, MODULE);
    resets_n(r, 300);
    struct late l = { .ms = wait_head(r, 10000) };
    assert(l.ms >= 0 && atomic_load(&resets) == 300);
    drain(r);
    /* the object is gone from the table once the destroy has run (with a job: after the compile, which still has to find it) */
    l.gone = !vkr_context_get_object(r->c, layout ? 601 : MODULE);
    rig_stop(r);
    const struct event *ce = find(EV_CREATE_END, 0), *d = find(layout ? EV_DESTROY_LAYOUT : EV_DESTROY_MODULE, 0);
    assert(ce && d);
    l.create_end = ce->t;
    l.destroyed_at = d->t;
    l.destroyed_handle = d->a;
    assert(!vkr_context_get_fatal(r->c));
    return l;
}

/* 3c: two compiles name the module, the older one the slower: the destroy waits for both, not only for the newest */
static void scenario_two_naming(unsigned workers)
{
    events_reset();
    struct rig *r = rig_start(workers);
    create(r, 5001, 601, MODULE, 0);       /* slow, older */
    create(r, 5002, LAYOUT, MODULE, 0);    /* fast, newer */
    destroy_module(r, MODULE);
    resets_n(r, 50);
    assert(wait_head(r, 10000) >= 0);
    drain(r);
    rig_stop(r);
    uint64_t last_end = 0;
    for (unsigned i = 0; i < nevents; i++)
        if (events[i].kind == EV_CREATE_END && events[i].t > last_end)
            last_end = events[i].t;
    assert(count(EV_CREATE_END) == 2);
    const struct event *d = find(EV_DESTROY_MODULE, 0);
    assert(d && d->t >= last_end);
    assert(!vkr_context_get_object(r->c, MODULE) && !vkr_context_get_fatal(r->c));
}

/* 3d: the destroy of the pipeline cache a compile uses waits for it (the cache is used while the driver compiles) */
static void scenario_cache_destroy(unsigned workers)
{
    events_reset();
    struct rig *r = rig_start(workers);
    create(r, 5001, LAYOUT, MODULE, 0);     /* passes CACHE */
    destroy_cache(r, CACHE);
    resets_n(r, 20);
    assert(wait_head(r, 10000) >= 0);
    drain(r);
    rig_stop(r);
    const struct event *ce = find(EV_CREATE_END, 0), *d = find(EV_DESTROY_CACHE, 0);
    assert(ce && d && d->t >= ce->t);
    assert(!vkr_context_get_object(r->c, CACHE) && !vkr_context_get_fatal(r->c));
}

/* 5: several creates at once */
static double scenario_parallel(unsigned workers, unsigned n)
{
    events_reset();
    struct rig *r = rig_start(workers);
    const uint64_t t0 = now_ns();
    for (unsigned i = 0; i < n; i++)
        create(r, 6000 + i, LAYOUT, MODULE, 0);
    for (unsigned i = 0; i < n; i++)
        destroy_pipeline(r, 6000 + i);   /* every one is waited for */
    assert(wait_head(r, 20000) >= 0);
    const double ms = (now_ns() - t0) / 1e6;
    drain(r);
    assert(count(EV_CREATE_BEGIN) == n && count(EV_DESTROY_PIPELINE) == n);
    /* every native handle the creates made was destroyed once */
    for (unsigned i = 0; i < n; i++) {
        bool seen = false;
        for (unsigned j = 0; j < nevents; j++)
            seen |= events[j].kind == EV_DESTROY_PIPELINE && events[j].a == 70000 + i;
        assert(seen);
    }
    rig_stop(r);
    assert(!vkr_context_get_fatal(r->c));
    return ms;
}

/* 6: a reply is asked for: the command runs inline, the handle is in the reply, the jobs were not used */
static void scenario_reply_inline(unsigned workers)
{
    events_reset();
    struct rig *r = rig_start(workers);
    create(r, 5101, LAYOUT, MODULE, VK_COMMAND_GENERATE_REPLY_BIT_EXT);
    assert(wait_head(r, 5000) >= 0);
    drain(r);
    rig_stop(r);
    assert(r->c->pjobs.stats.jobs == 0);
    assert(vkr_context_get_object(r->c, 5101));
    assert(!vkr_context_get_fatal(r->c));
}

/* 7: a create the driver fails */
static bool scenario_failure(unsigned workers)
{
    events_reset();
    fail_native_layout_calls = 1;
    struct rig *r = rig_start(workers);
    create(r, 5201, 9999, MODULE, 0);
    resets_n(r, 3);
    assert(wait_head(r, 5000) >= 0);
    /* the compile ended (inline: before the resets; a job: wait for it through the counter) */
    for (unsigned i = 0; i < 400 && atomic_load(&r->c->pjobs.pending); i++)
        sleep_ms(5);
    assert(!vkr_context_get_object(r->c, 5201));
    assert(!vkr_context_get_fatal(r->c));
    destroy_pipeline(r, 5201);                 /* a use of the id that does not exist */
    wait_head(r, 2000);
    const bool fatal = vkr_context_get_fatal(r->c);
    vkr_ring_stop(r->ring);   /* a fatal context ends the ring thread on its own */
    fail_native_layout_calls = 0;
    return fatal;
}

/* 8: stop with a compile in flight */
static double scenario_stop(unsigned workers)
{
    events_reset();
    compile_ms = 300;
    struct rig *r = rig_start(workers);
    create(r, 5301, LAYOUT, MODULE, 0);
    create(r, 5302, LAYOUT, MODULE, 0);
    create(r, 5303, LAYOUT, MODULE, 0);
    sleep_ms(50);
    const uint64_t t0 = now_ns();
    rig_stop(r);
    const double ms = (now_ns() - t0) / 1e6;
    compile_ms = COMPILE_MS;
    return ms;
}

int main(void)
{
    setenv("PS5WL_VENUS_PROFILE", "0 0 0 0 3", 0);
    venus_profile_start();
    compile_ms = COMPILE_MS;

    /* 1 */
    const double off_ms = scenario_goes_on(0), on_ms = scenario_goes_on(3);
    printf("behind one %d ms compile, 300 resets done after %.1f ms with the ring compiling, %.1f ms with a job\n", COMPILE_MS, off_ms, on_ms);
    assert(off_ms > COMPILE_MS * 0.8);
    assert(on_ms < COMPILE_MS * 0.4);

    /* 2, 3, 4 */
    const struct order a = scenario_destroys(0), b = scenario_destroys(3);
    printf("destroys: ring %.1f ms (module destroyed %.1f ms after the compile ended), job %.1f ms (%.1f ms)\n", a.ms, (a.destroy_module_at - a.create_end) / 1e6, b.ms,
           ((double)b.destroy_module_at - (double)b.create_end) / 1e6);
    for (unsigned i = 0; i < 2; i++) {
        const struct order *o = i ? &b : &a;
        assert(!o->fatal && o->creates == 2);
        assert(o->destroyed_pipeline == o->native_pipeline);     /* the native handle the create made */
        assert(o->destroyed_module == 7100);
        assert(o->destroy_module_at >= o->create_end);           /* never from under the compile that names it */
        assert(o->ms >= COMPILE_MS * 0.8);                       /* the destroys of a pipeline being made waited for it */
    }

    /* 3b */
    for (unsigned layout = 0; layout < 2; layout++) {
        const struct late x = scenario_late_destroy(0, layout), y = scenario_late_destroy(3, layout);
        printf("%s destroy behind a compile: 300 resets done after %.1f ms with the ring compiling, %.1f ms with a job (native destroy %.1f ms after the compile ended)\n",
               layout ? "layout" : "module", x.ms, y.ms, ((double)y.destroyed_at - (double)y.create_end) / 1e6);
        assert(x.ms > COMPILE_MS * 0.8 && y.ms < COMPILE_MS * 0.4);
        assert(x.gone && y.gone);
        assert(x.destroyed_at >= x.create_end && y.destroyed_at >= y.create_end);   /* never from under the compile */
        assert(x.destroyed_handle == y.destroyed_handle && x.destroyed_handle == (layout ? 7001u : 7100u));
    }

    /* 3c */
    scenario_two_naming(0);
    scenario_two_naming(3);

    /* 3d */
    scenario_cache_destroy(0);
    scenario_cache_destroy(3);

    /* 5 */
    const double serial = scenario_parallel(0, 6), parallel = scenario_parallel(3, 6);
    printf("6 compiles of %d ms: %.0f ms on the ring thread, %.0f ms on 3 workers\n", COMPILE_MS, serial, parallel);
    assert(serial > COMPILE_MS * 6 * 0.9);
    assert(parallel < COMPILE_MS * 6 * 0.55);

    /* 6 */
    scenario_reply_inline(0);
    scenario_reply_inline(3);

    /* 7 */
    const bool fatal_off = scenario_failure(0), fatal_on = scenario_failure(3);
    assert(fatal_off && fatal_on);

    /* 8 */
    const double stop_ms = scenario_stop(3);
    printf("stop with 3 compiles of 300 ms queued on 3 workers: %.0f ms\n", stop_ms);
    assert(stop_ms < 1500);

    puts("venus-pipeline-jobs: the ring goes on behind a compile, destroys wait for what they name, the same native calls, workers in parallel, replies inline, failure and stop agree");
    return 0;
}
