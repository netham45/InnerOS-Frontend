/* SPDX-License-Identifier: MIT */
#include "vkr_common.h"
#include "vkr_object_table.h"

#define XXH_INLINE_ALL
#include "util/xxhash.h"

#include <emmintrin.h>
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


/* The leaf header is not read by a lookup: a slot answers for the ID it holds and no other, whatever block its leaf serves now. */
static void test_leaf_retarget(void)
{
    struct vkr_object_table t;
    struct vkr_object a, b, c;
    struct vkr_object_ref ref;
    assert(vkr_object_table_init(&t));
    const uint64_t block_a = 5, block_b = block_a + VKR_OT_DIR_SIZE;      /* the same directory entry */
    init_object(&a, block_a << VKR_OT_LEAF_BITS | 3);
    init_object(&b, block_b << VKR_OT_LEAF_BITS | 3);                    /* the same slot of the leaf */
    init_object(&c, block_b << VKR_OT_LEAF_BITS | 4);
    assert(vkr_object_table_insert(&t, a.id, &a));
    assert(!vkr_object_table_find(&t, b.id, &ref));                       /* the slot holds a's ID: a miss, not a's object */
    assert(vkr_object_table_remove(&t, a.id, &a));
    assert(!vkr_object_table_find(&t, a.id, &ref) && !vkr_object_table_find(&t, b.id, &ref));   /* the leaf is empty: both miss */
    assert(vkr_object_table_insert(&t, b.id, &b));                        /* the empty leaf now serves block b */
    assert(!vkr_object_table_find(&t, a.id, &ref));                       /* a's block no longer: still a miss */
    assert(vkr_object_table_find(&t, b.id, &ref) && ref.obj == &b);
    assert(!vkr_object_table_find(&t, c.id, &ref));                       /* a slot of the leaf that holds no ID */
    assert(vkr_object_table_insert(&t, c.id, &c) && vkr_object_table_find(&t, c.id, &ref) && ref.obj == &c);
    assert(vkr_object_table_insert(&t, a.id, &a));                        /* block a's leaf is taken: the overflow serves it */
    assert(vkr_object_table_find(&t, a.id, &ref) && ref.obj == &a);
    assert(vkr_object_table_tree_slot(&t, a.id) != NULL);                 /* the slot is handed out unchecked: whoever uses it compares the ID */
    assert(vkr_object_table_remove(&t, a.id, &a) && vkr_object_table_remove(&t, b.id, &b) && vkr_object_table_remove(&t, c.id, &c));
    vkr_object_table_fini(&t, NULL);
}

/* An ID in the overflow raises the counter of its directory entry, and only a lookup that misses the tree on an entry with a non-zero counter may take the overflow lock. */
static void test_overflow_counters(void)
{
    struct vkr_object_table t;
    struct vkr_object a, b, b2, c;
    struct vkr_object_ref ref;
    assert(vkr_object_table_init(&t));
    const uint64_t block_a = 9, block_b = block_a + VKR_OT_DIR_SIZE, block_c = block_a + 1;
    init_object(&a, block_a << VKR_OT_LEAF_BITS | 1);
    init_object(&b, block_b << VKR_OT_LEAF_BITS | 1);
    init_object(&b2, block_b << VKR_OT_LEAF_BITS | 2);
    init_object(&c, block_c << VKR_OT_LEAF_BITS | 1);
    const size_t d = vkr_object_table_dir_index(a.id);
    assert(d == vkr_object_table_dir_index(b.id) && d != vkr_object_table_dir_index(c.id));
    assert(vkr_object_table_insert(&t, a.id, &a) && vkr_object_table_insert(&t, c.id, &c));
    assert(!atomic_load(&t.ovf_dir[d]));
    assert(vkr_object_table_insert(&t, b.id, &b) && vkr_object_table_insert(&t, b2.id, &b2));    /* a holds the leaf: both overflow */
    assert(atomic_load(&t.ovf_dir[d]) == 2 && !atomic_load(&t.ovf_dir[vkr_object_table_dir_index(c.id)]));
    assert(vkr_object_table_find(&t, b.id, &ref) && ref.obj == &b);
    assert(vkr_object_table_find(&t, b2.id, &ref) && ref.obj == &b2);
    assert(vkr_object_table_find(&t, a.id, &ref) && ref.obj == &a);
    assert(!vkr_object_table_find(&t, (block_b << VKR_OT_LEAF_BITS) | 3, &ref));              /* a miss on the counted entry: the locked path says no */
    assert(!vkr_object_table_find(&t, (block_c << VKR_OT_LEAF_BITS) | 2, &ref));              /* a miss on an uncounted entry */
    assert(vkr_object_table_remove(&t, b.id, &b));
    assert(atomic_load(&t.ovf_dir[d]) == 1 && vkr_object_table_find(&t, b2.id, &ref) && ref.obj == &b2);
    assert(!vkr_object_table_find(&t, b.id, &ref));
    assert(vkr_object_table_remove(&t, b2.id, &b2));
    assert(!atomic_load(&t.ovf_dir[d]) && !t.ovf.count);
    assert(!vkr_object_table_find(&t, b2.id, &ref));
    assert(vkr_object_table_remove(&t, a.id, &a) && vkr_object_table_remove(&t, c.id, &c));
    vkr_object_table_fini(&t, NULL);
}

int main(int argc, char **argv)
{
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
    test_leaf_retarget();
    test_overflow_counters();
    puts("venus-object-table: basics, hostile IDs, overflow, churn, sliding window, concurrency, leaf retargeting and overflow counters passed");
    return 0;
}
