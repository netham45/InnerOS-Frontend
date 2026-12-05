/* SPDX-License-Identifier: MIT */
#include "vkr_common.h"
#include "vkr_object_table.h"

#define XXH_INLINE_ALL
#include "util/xxhash.h"

#include <stdio.h>
#include <time.h>

static void test_wrapped_cluster(void)
{
    struct vkr_object_table t;
    struct vkr_object values[5] = {0};
    uint64_t keys[5];
    assert(vkr_object_table_init(&t));
    size_t found = 0;
    for (uint64_t id = 1; found < 5; id++) {
        if (vkr_object_table_home(&t, id) == t.mask)
            keys[found++] = id;
    }
    for (size_t i = 0; i < 5; i++)
        assert(vkr_object_table_insert(&t, keys[i], &values[i]));
    assert(t.slots[t.mask].id == keys[0] && t.slots[0].id == keys[1]);
    assert(!vkr_object_table_insert(&t, keys[2], &values[0]));
    assert(!vkr_object_table_insert(&t, 0, &values[0]));
    assert(!vkr_object_table_remove(&t, keys[2], &values[0]));
    assert(vkr_object_table_remove(&t, keys[1], &values[1]));
    assert(vkr_object_table_remove(&t, keys[0], &values[0]));
    assert(!vkr_object_table_remove(&t, keys[1], &values[1]));
    assert(!vkr_object_table_lookup(&t, keys[0]) && !vkr_object_table_lookup(&t, 0));
    for (size_t i = 2; i < 5; i++)
        assert(vkr_object_table_lookup(&t, keys[i]) == &values[i]);
    assert(t.count == 3 && !t.slots[2].id);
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
    enum { OBJECTS = 1024, ITERATIONS = 120000 };
    struct vkr_object_table t;
    struct vkr_object values[OBJECTS] = {0};
    bool live[OBJECTS] = {0};
    uint32_t random = 0x12345678;
    assert(vkr_object_table_init(&t));
    for (unsigned i = 0; i < OBJECTS; i++) {
        values[i].id = i & 1 ? (UINT64_C(0x7f9820010000) + 4096 * i) : i + 1;
        if (i == 0)
            values[i].id = UINT64_MAX;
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
    assert(t.count == 0 && t.mask > 15);
    for (size_t i = 0; i <= t.mask; i++)
        assert(!t.slots[i].id);
    vkr_object_table_fini(&t, NULL);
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
        objects[i].id = base + i * stride;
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
    /* Interleave pool-like batches, maintaining the same live population
     * between batches. Avoid taking a timestamp for every object.
     */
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
           label, old ? "mesa" : "numeric", (double)lookup_ns / LOOKUPS,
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

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--bench")) {
        for (unsigned old = 0; old < 2; old++) {
            bench("sequential", 1, 1, old);
            bench("aligned", UINT64_C(0x7f9820010000), 64, old);
        }
        return 0;
    }
    test_wrapped_cluster();
    test_churn();
    puts("venus-object-table: wrapped collisions, duplicates, growth and churn passed");
    return 0;
}
