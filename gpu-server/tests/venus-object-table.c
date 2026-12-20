/* SPDX-License-Identifier: MIT */
#include "vkr_common.h"
#include "vkr_object_table.h"

#define XXH_INLINE_ALL
#include "util/xxhash.h"

#include <pthread.h>
#include <stdio.h>
#include <time.h>

static void init_object(struct vkr_object *o, uint64_t id)
{
    memset(o, 0, sizeof(*o));
    o->id = id;
    o->type = VK_OBJECT_TYPE_BUFFER;
    o->handle.u64 = id ^ UINT64_C(0xabcdef0000);
}

static size_t leaf_count(const struct vkr_object_table *t)
{
    size_t n = 0;
    for (size_t d = 0; d < VKR_OT_DIR_SIZE; d++)
        n += atomic_load(&t->dir[d]) != NULL;
    return n;
}

static void test_basics(void)
{
    struct vkr_object_table t;
    struct vkr_object a, b;
    struct vkr_object_ref ref;
    assert(vkr_object_table_init(&t));
    init_object(&a, 5);
    init_object(&b, 6);
    assert(!vkr_object_table_lookup(&t, 5) && !vkr_object_table_lookup(&t, 0));
    assert(vkr_object_table_insert(&t, 5, &a));
    assert(vkr_object_table_insert(&t, 6, &b));
    assert(!vkr_object_table_insert(&t, 5, &b));      /* duplicate */
    assert(!vkr_object_table_insert(&t, 0, &b));      /* zero ID */
    assert(vkr_object_table_lookup(&t, 5) == &a);
    assert(vkr_object_table_find(&t, 6, &ref));
    assert(ref.obj == &b && ref.type == VK_OBJECT_TYPE_BUFFER && ref.native_handle == b.handle.u64);
    assert(!vkr_object_table_remove(&t, 5, &b));      /* wrong object */
    assert(!vkr_object_table_remove(&t, 7, &b));      /* absent */
    assert(!vkr_object_table_remove(&t, 0, &b));
    assert(vkr_object_table_remove(&t, 5, &a));
    assert(!vkr_object_table_remove(&t, 5, &a));      /* already gone */
    assert(!vkr_object_table_lookup(&t, 5) && t.count == 1);
    assert(vkr_object_table_insert(&t, 5, &a));       /* slot reused */
    struct vkr_object set;
    init_object(&set, 9);
    set.type = VK_OBJECT_TYPE_DESCRIPTOR_SET;
    assert(vkr_object_table_insert(&t, 9, &set));
    vkr_object_table_remove_published(&t, &set);
    assert(!vkr_object_table_lookup(&t, 9));
    vkr_object_table_fini(&t, NULL);
}

/* Hostile IDs: extremes, pointer-like values, IDs sharing a directory entry,
 * and a flood of widely spaced IDs. */
static void test_hostile_ids(void)
{
    struct vkr_object_table t;
    assert(vkr_object_table_init(&t));

    static const uint64_t ids[] = {
        1, UINT64_MAX, UINT64_MAX - 1, UINT64_C(1) << 63, (UINT64_C(1) << 63) | 1,
        UINT64_C(0x7f9820010000), UINT64_C(0x7f9820010040), UINT64_C(0x7f9820011000),
        UINT64_C(1) << 32, (UINT64_C(1) << 32) + 63, 63, 64, 65,
    };
    enum { N = sizeof(ids) / sizeof(ids[0]) };
    struct vkr_object objs[N];
    for (unsigned i = 0; i < N; i++) {
        init_object(&objs[i], ids[i]);
        assert(vkr_object_table_insert(&t, ids[i], &objs[i]));
    }
    for (unsigned i = 0; i < N; i++)
        assert(vkr_object_table_lookup(&t, ids[i]) == &objs[i]);
    assert(t.count == N);
    for (unsigned i = 0; i < N; i++)
        assert(vkr_object_table_remove(&t, ids[i], &objs[i]));
    assert(t.count == 0 && atomic_load(&t.ovf_count) == 0);

    /* Blocks that map to one directory entry while the first still has live
     * objects: the later ones overflow, are found, duplicates are refused
     * across tree and overflow, and erase backward-shifts the cluster. */
    enum { CLUSTER = 200 };
    struct vkr_object *c = calloc(CLUSTER, sizeof(*c));
    assert(c);
    const size_t leaves_before = leaf_count(&t);
    for (unsigned i = 0; i < CLUSTER; i++) {
        const uint64_t id = ((uint64_t)i * VKR_OT_DIR_SIZE << VKR_OT_LEAF_BITS) + 3;
        init_object(&c[i], id ? id : 3);
        assert(vkr_object_table_insert(&t, c[i].id, &c[i]));
    }
    assert(atomic_load(&t.ovf_count) == CLUSTER - 1 && leaf_count(&t) == leaves_before);
    for (unsigned i = 0; i < CLUSTER; i++) {
        assert(vkr_object_table_lookup(&t, c[i].id) == &c[i]);
        assert(!vkr_object_table_insert(&t, c[i].id, &c[i]));
    }
    for (unsigned i = 1; i < CLUSTER; i += 2)
        assert(vkr_object_table_remove(&t, c[i].id, &c[i]));
    for (unsigned i = 0; i < CLUSTER; i++)
        assert(vkr_object_table_lookup(&t, c[i].id) == (i & 1 ? NULL : &c[i]));
    for (unsigned i = 0; i < CLUSTER; i += 2)
        assert(vkr_object_table_remove(&t, c[i].id, &c[i]));
    assert(t.count == 0 && atomic_load(&t.ovf_count) == 0);
    /* The emptied leaf is re-targeted to a different block. */
    assert(vkr_object_table_insert(&t, c[7].id, &c[7]));
    assert(atomic_load(&t.ovf_count) == 0 && vkr_object_table_lookup(&t, c[7].id) == &c[7]);
    assert(vkr_object_table_remove(&t, c[7].id, &c[7]));
    free(c);

    /* One object per block across far more blocks than the directory holds:
     * memory stays at one leaf per directory entry at most. */
    enum { FLOOD = 3 * VKR_OT_DIR_SIZE };
    struct vkr_object *f = calloc(FLOOD, sizeof(*f));
    assert(f);
    for (unsigned i = 0; i < FLOOD; i++) {
        init_object(&f[i], ((uint64_t)i << VKR_OT_LEAF_BITS) * 7919 + 1);
        assert(vkr_object_table_insert(&t, f[i].id, &f[i]));
    }
    assert(leaf_count(&t) <= VKR_OT_DIR_SIZE && t.count == FLOOD);
    for (unsigned i = 0; i < FLOOD; i++)
        assert(vkr_object_table_lookup(&t, f[i].id) == &f[i]);
    for (unsigned i = 0; i < FLOOD; i++)
        assert(vkr_object_table_remove(&t, f[i].id, &f[i]));
    assert(t.count == 0 && atomic_load(&t.ovf_count) == 0);
    free(f);
    vkr_object_table_fini(&t, NULL);
}

static uint32_t random_next(uint32_t *state)
{
    *state ^= *state << 13;
    *state ^= *state >> 17;
    *state ^= *state << 5;
    return *state;
}

static void test_churn(void)
{
    enum { OBJECTS = 4096, ITERATIONS = 400000 };
    struct vkr_object_table t;
    struct vkr_object *values = calloc(OBJECTS, sizeof(*values));
    bool *live = calloc(OBJECTS, sizeof(*live));
    uint32_t random = 0x12345678;
    assert(values && live && vkr_object_table_init(&t));
    for (unsigned i = 0; i < OBJECTS; i++) {
        uint64_t id;
        switch (i % 4) {
        case 0: id = i + 1; break;
        case 1: id = UINT64_C(0x7f9820010000) + 4096 * i; break;
        case 2: id = ((uint64_t)i * VKR_OT_DIR_SIZE << VKR_OT_LEAF_BITS) + (i % 61) + 1; break;
        default: id = UINT64_MAX - i; break;
        }
        init_object(&values[i], id);
    }
    for (unsigned n = 0; n < ITERATIONS; n++) {
        const unsigned i = random_next(&random) & (OBJECTS - 1);
        struct vkr_object *v = &values[i];
        assert(vkr_object_table_lookup(&t, v->id) == (live[i] ? v : NULL));
        if (live[i])
            assert(vkr_object_table_remove(&t, v->id, v));
        else
            assert(vkr_object_table_insert(&t, v->id, v));
        live[i] = !live[i];
    }
    for (unsigned i = 0; i < OBJECTS; i++)
        assert(vkr_object_table_remove(&t, values[i].id, &values[i]) == live[i]);
    assert(t.count == 0 && atomic_load(&t.ovf_count) == 0);
    vkr_object_table_fini(&t, NULL);
    free(values);
    free(live);
}

/* Sliding window of sequential IDs, as the guest counter produces: the table
 * must keep serving everything from leaves, never the overflow. */
static void test_sliding_window(void)
{
    enum { WINDOW = 5000, TOTAL = 400000 };
    struct vkr_object_table t;
    struct vkr_object *ring = calloc(WINDOW, sizeof(*ring));
    assert(ring && vkr_object_table_init(&t));
    for (uint64_t id = 1; id <= TOTAL; id++) {
        struct vkr_object *o = &ring[id % WINDOW];
        if (id > WINDOW)
            assert(vkr_object_table_remove(&t, o->id, o));
        init_object(o, id);
        assert(vkr_object_table_insert(&t, id, o));
        if (id > 1000)
            assert(vkr_object_table_lookup(&t, id - 1000) == &ring[(id - 1000) % WINDOW]);
    }
    assert(atomic_load(&t.ovf_count) == 0 && t.count == WINDOW);
    vkr_object_table_fini(&t, NULL);
    free(ring);
}

/* Readers race a writer that inserts and erases other IDs in the same leaves,
 * in colliding blocks (overflow) and the very ID being read. Stable IDs must
 * always hit with the right entry; racing IDs must give NULL or their own
 * object, never another object's data. */
enum { STABLE = 512, RACERS = 512, READERS = 4 };
struct race {
    struct vkr_object_table *t;
    struct vkr_object *stable;
    struct vkr_object *racers;
    atomic_bool stop;
    atomic_ulong bad;
    atomic_ulong lookups;
};

static void *reader_main(void *arg)
{
    struct race *r = arg;
    uint32_t rnd = 0x9e3779b9u ^ (uint32_t)(uintptr_t)&rnd;
    unsigned long n = 0;
    while (!atomic_load_explicit(&r->stop, memory_order_relaxed)) {
        unsigned i = random_next(&rnd) % STABLE;
        struct vkr_object_ref ref;
        if (!vkr_object_table_find(r->t, r->stable[i].id, &ref) || ref.obj != &r->stable[i] ||
            ref.native_handle != r->stable[i].handle.u64 || ref.type != VK_OBJECT_TYPE_BUFFER)
            atomic_fetch_add(&r->bad, 1), fprintf(stderr, "bad stable %u\n", i);
        i = random_next(&rnd) % RACERS;
        if (vkr_object_table_find(r->t, r->racers[i].id, &ref) &&
            (ref.obj != &r->racers[i] || ref.native_handle != r->racers[i].handle.u64 ||
             ref.type != VK_OBJECT_TYPE_BUFFER))
            atomic_fetch_add(&r->bad, 1), fprintf(stderr, "bad racer %u obj=%p want=%p\n", i, (void *)ref.obj, (void *)&r->racers[i]);
        /* Absent and hostile IDs. */
        if (vkr_object_table_lookup(r->t, 0) ||
            vkr_object_table_lookup(r->t, UINT64_MAX - (random_next(&rnd) & 0xffff) * 3 - 100000))
            atomic_fetch_add(&r->bad, 1), fprintf(stderr, "bad absent\n");
        n += 3;
    }
    atomic_fetch_add(&r->lookups, n);
    return NULL;
}

static void test_concurrency(void)
{
    struct vkr_object_table t;
    struct race r = {.t = &t};
    r.stable = calloc(STABLE, sizeof(*r.stable));
    r.racers = calloc(RACERS, sizeof(*r.racers));
    assert(r.stable && r.racers && vkr_object_table_init(&t));
    atomic_init(&r.stop, false);
    atomic_init(&r.bad, 0);
    atomic_init(&r.lookups, 0);

    /* Stable IDs: dense blocks plus colliding blocks that live in overflow. */
    for (unsigned i = 0; i < STABLE; i++) {
        const uint64_t id = i < STABLE / 2 ? 1000 + i
                                           : ((uint64_t)(i - STABLE / 2 + 1) * VKR_OT_DIR_SIZE
                                              << VKR_OT_LEAF_BITS) + 1000 + (i & 63);
        init_object(&r.stable[i], id);
        assert(vkr_object_table_insert(&t, id, &r.stable[i]));
    }
    /* Three racer families, unique IDs: A and B sit in two blocks of one
     * directory entry, so the leaf is re-targeted between them whenever it
     * empties; C collides with the stable blocks and lives in the overflow. */
    for (unsigned i = 0; i < RACERS; i++) {
        const uint64_t k = i / 3;
        const uint64_t id = i % 3 == 0 ? (UINT64_C(1) << 20) + k
                          : i % 3 == 1 ? (UINT64_C(1) << 20) + ((uint64_t)VKR_OT_DIR_SIZE << VKR_OT_LEAF_BITS) + k
                                       : (UINT64_C(1) << 40) + 1000 + k;
        init_object(&r.racers[i], id);
    }

    pthread_t th[READERS];
    for (unsigned i = 0; i < READERS; i++)
        assert(!pthread_create(&th[i], NULL, reader_main, &r));

    uint32_t rnd = 77;
    bool live[RACERS] = {0};
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    unsigned long ops = 0;
    for (;;) {
        for (unsigned k = 0; k < 1000; k++, ops++) {
            const unsigned i = random_next(&rnd) % RACERS;
            if (live[i])
                assert(vkr_object_table_remove(&t, r.racers[i].id, &r.racers[i]));
            else
                (void)vkr_object_table_insert(&t, r.racers[i].id, &r.racers[i]);
            live[i] = live[i] ? false : vkr_object_table_lookup(&t, r.racers[i].id) == &r.racers[i];
        }
        struct timespec t1;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        if (t1.tv_sec - t0.tv_sec >= 1)
            break;
    }
    atomic_store(&r.stop, true);
    for (unsigned i = 0; i < READERS; i++)
        pthread_join(th[i], NULL);
    assert(atomic_load(&r.bad) == 0);
    printf("  concurrency: %lu writer ops, %lu lookups, 0 bad\n", ops, atomic_load(&r.lookups));
    for (unsigned i = 0; i < RACERS; i++)
        if (live[i])
            assert(vkr_object_table_remove(&t, r.racers[i].id, &r.racers[i]));
    for (unsigned i = 0; i < STABLE; i++)
        assert(vkr_object_table_remove(&t, r.stable[i].id, &r.stable[i]));
    assert(t.count == 0);
    vkr_object_table_fini(&t, NULL);
    free(r.stable);
    free(r.racers);
}

static uint32_t old_hash(const void *p) { return XXH32(p, sizeof(uint64_t), 0); }
static bool old_equal(const void *a, const void *b)
{
    return *(const uint64_t *)a == *(const uint64_t *)b;
}

static uint64_t now(void)
{
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC, &t));
    return UINT64_C(1000000000) * t.tv_sec + t.tv_nsec;
}

static void bench(const char *label, uint64_t base, uint64_t stride, bool old)
{
    enum { LIVE = 6144, LOOKUPS = 1000000, BATCH = 64, CHURN = 131072 };
    struct vkr_object_table t = {0};
    struct hash_table *ht = NULL;
    if (old) {
        ht = _mesa_hash_table_create(NULL, old_hash, old_equal);
        assert(ht);
    } else {
        assert(vkr_object_table_init(&t));
    }

    struct vkr_object *objects = calloc(LIVE, sizeof(*objects));
    assert(objects);
    for (unsigned i = 0; i < LIVE; i++) {
        init_object(&objects[i], base + i * stride);
        if (old)
            assert(_mesa_hash_table_insert(ht, &objects[i].id, &objects[i]));
        else
            assert(vkr_object_table_insert(&t, objects[i].id, &objects[i]));
    }

    uint32_t random = 0x12345678;
    uintptr_t sum = 0;
    uint64_t start = now();
    for (unsigned i = 0; i < LOOKUPS; i++) {
        const unsigned pos = ((uint64_t)random_next(&random) * LIVE) >> 32;
        const uint64_t key = objects[pos].id;
        if (old)
            sum += (uintptr_t)_mesa_hash_table_search(ht, &key)->data;
        else
            sum += (uintptr_t)vkr_object_table_lookup(&t, key);
    }
    uint64_t lookup_ns = now() - start;
    uint64_t remove_ns = 0, insert_ns = 0;
    for (unsigned i = 0, pos = 0; i < CHURN; i += BATCH) {
        struct vkr_object *batch = objects + pos;
        start = now();
        for (unsigned j = 0; j < BATCH; j++) {
            struct vkr_object *obj = batch + j;
            if (old)
                _mesa_hash_table_remove_key(ht, &obj->id);
            else
                assert(vkr_object_table_remove(&t, obj->id, obj));
        }
        const uint64_t removed = now();
        for (unsigned j = 0; j < BATCH; j++) {
            struct vkr_object *obj = batch + j;
            obj->id = base + (LIVE + i + j) * stride;
            if (old)
                assert(_mesa_hash_table_insert(ht, &obj->id, obj));
            else
                assert(vkr_object_table_insert(&t, obj->id, obj));
        }
        const uint64_t inserted = now();
        remove_ns += removed - start;
        insert_ns += inserted - removed;
        pos += BATCH;
        if (pos == LIVE)
            pos = 0;
    }
    printf("%-10s %-7s hit %.1f ns, remove %.1f ns, insert %.1f ns (sum=%" PRIuPTR ")\n",
           label, old ? "mesa" : "sparse", (double)lookup_ns / LOOKUPS,
           (double)remove_ns / CHURN, (double)insert_ns / CHURN, sum);
    if (old) {
        assert(_mesa_hash_table_num_entries(ht) == LIVE);
        _mesa_hash_table_destroy(ht, NULL);
    } else {
        assert(t.count == LIVE);
        vkr_object_table_fini(&t, NULL);
    }
    free(objects);
}


/* The decoder's lookup cache (vkr_object_cache): a hit is what the table would answer, and a removal of a cacheable object is never answered from the cache afterwards. */
static void test_cache(void)
{
    struct vkr_object_table t;
    struct vkr_object_cache *c = calloc(1, sizeof(*c));
    struct vkr_object view, sampler, other, set;
    struct vkr_object_ref ref;
    assert(c && vkr_object_table_init(&t));
    init_object(&view, 100);
    view.type = VK_OBJECT_TYPE_IMAGE_VIEW;
    init_object(&sampler, 101);
    sampler.type = VK_OBJECT_TYPE_SAMPLER;
    init_object(&other, 100);
    other.type = VK_OBJECT_TYPE_IMAGE_VIEW;
    other.handle.u64 = 0x1234;
    init_object(&set, 102);
    set.type = VK_OBJECT_TYPE_DESCRIPTOR_SET;
    assert(vkr_object_table_insert(&t, 100, &view) && vkr_object_table_insert(&t, 101, &sampler) && vkr_object_table_insert(&t, 102, &set));
    assert(!vkr_object_cache_find(c, &t, 0, &ref) && !vkr_object_cache_find(c, &t, 7, &ref));      /* zero and absent: misses, nothing cached */
    for (unsigned i = 0; i < 3; i++) {                                                         /* the second and third are hits */
        assert(vkr_object_cache_find(c, &t, 100, &ref) && ref.obj == &view && ref.type == VK_OBJECT_TYPE_IMAGE_VIEW && ref.native_handle == view.handle.u64);
        assert(vkr_object_cache_find(c, &t, 101, &ref) && ref.obj == &sampler);
    }
    /* a descriptor set is never cached: its removal bumps nothing, and it is not answered afterwards */
    assert(vkr_object_cache_find(c, &t, 102, &ref) && ref.obj == &set);
    const uint64_t gen = t.erase_gen;
    vkr_object_table_remove_published(&t, &set);
    assert(t.erase_gen == gen && !vkr_object_cache_find(c, &t, 102, &ref));
    /* a cacheable object that goes is not answered from the cache; the ID taken by another object answers that one */
    assert(vkr_object_table_remove(&t, 100, &view) && t.erase_gen == gen + 1);
    assert(!vkr_object_cache_find(c, &t, 100, &ref));
    assert(vkr_object_table_insert(&t, 100, &other));
    assert(vkr_object_cache_find(c, &t, 100, &ref) && ref.obj == &other && ref.native_handle == 0x1234);
    assert(vkr_object_cache_find(c, &t, 101, &ref) && ref.obj == &sampler);                  /* the flush only dropped the entries: the others are found again */
    /* two IDs that share a cache slot replace each other, and both stay right */
    struct vkr_object many[2000];
    for (unsigned i = 0; i < 2000; i++) {
        init_object(&many[i], 1000 + i);
        many[i].type = i & 1 ? VK_OBJECT_TYPE_BUFFER : VK_OBJECT_TYPE_IMAGE_VIEW;
        assert(vkr_object_table_insert(&t, many[i].id, &many[i]));
    }
    for (unsigned round = 0; round < 3; round++)
        for (unsigned i = 0; i < 2000; i++)
            assert(vkr_object_cache_find(c, &t, many[i].id, &ref) && ref.obj == &many[i] && ref.type == many[i].type);
    for (unsigned i = 0; i < 2000; i += 3)
        assert(vkr_object_table_remove(&t, many[i].id, &many[i]));
    for (unsigned i = 0; i < 2000; i++)
        assert(vkr_object_cache_find(c, &t, many[i].id, &ref) == (i % 3 != 0));
    for (unsigned i = 0; i < 2000; i++)
        if (i % 3)
            assert(vkr_object_table_remove(&t, many[i].id, &many[i]));
    vkr_object_table_remove(&t, 100, &other);
    vkr_object_table_remove(&t, 101, &sampler);
    vkr_object_table_fini(&t, NULL);
    free(c);
}

/* Lookups of objects a frame ago, the way a descriptor write meets them: the main ring streams megabytes of commands between two uses, so the table's lines are cold. */
static void bench_cold(void)
{
    enum { LIVE = 3000, ROUNDS = 3000, PER = 400, FLUSH = 3u << 20 };
    struct vkr_object_table t;
    struct vkr_object_cache *c = calloc(1, sizeof(*c));
    struct vkr_object *objects = calloc(LIVE, sizeof(*objects));
    volatile uint8_t *noise = malloc(FLUSH);
    struct vkr_object_ref ref;
    assert(c && objects && noise && vkr_object_table_init(&t));
    for (unsigned i = 0; i < LIVE; i++) {
        init_object(&objects[i], 5000 + i * 3);
        objects[i].type = VK_OBJECT_TYPE_IMAGE_VIEW;
        assert(vkr_object_table_insert(&t, objects[i].id, &objects[i]));
    }
    for (unsigned cached = 0; cached < 2; cached++) {
        uint32_t random = 0x2468ace1;
        uint64_t total = 0, sum = 0;
        for (unsigned r = 0; r < ROUNDS; r++) {
            for (size_t i = 0; i < FLUSH; i += 64)
                noise[i] = (uint8_t)(noise[i] + r);
            const uint64_t start = now();
            for (unsigned i = 0; i < PER; i++) {
                const uint64_t id = objects[((uint64_t)random_next(&random) * (LIVE / 8)) >> 32].id;   /* a hot set of a few hundred, as a frame's views */
                if (cached)
                    assert(vkr_object_cache_find(c, &t, id, &ref));
                else
                    assert(vkr_object_table_find(&t, id, &ref));
                sum += (uintptr_t)ref.obj;
            }
            total += now() - start;
        }
        printf("cold lookups: %-6s %.1f ns each (sum=%" PRIuPTR ")\n", cached ? "cached" : "table", (double)total / ((double)ROUNDS * PER), (uintptr_t)sum);
    }
    for (unsigned i = 0; i < LIVE; i++)
        assert(vkr_object_table_remove(&t, objects[i].id, &objects[i]));
    vkr_object_table_fini(&t, NULL);
    free(c);
    free(objects);
    free((void *)noise);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--bench-cold")) {
        bench_cold();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--bench")) {
        for (unsigned old = 0; old < 2; old++) {
            bench("sequential", 1, 1, old);
            bench("aligned", UINT64_C(0x7f9820010000), 64, old);
        }
        return 0;
    }
    test_basics();
    test_hostile_ids();
    test_churn();
    test_sliding_window();
    test_concurrency();
    test_cache();
    puts("venus-object-table: basics, hostile IDs, overflow, churn, sliding window, concurrency and the lookup cache passed");
    return 0;
}
