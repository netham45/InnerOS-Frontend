/* Check real host-model aliases for the PS5 winsys fixed sparse bind path. */
#include "radv_ps5_winsys.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #test); return 1; } } while (0)

struct pending_bind {
   struct radv_ps5_queue *queue;
   bool (*wait_unlocked)(struct radv_ps5_queue *, uint64_t);
   atomic_bool started;
   atomic_bool completed;
};

static void *
wait_for_prior_gpu_work(void *opaque)
{
   struct pending_bind *bind = opaque;
   simple_mtx_lock(&bind->queue->submit_lock);
   atomic_store_explicit(&bind->started, true, memory_order_release);
   atomic_store_explicit(&bind->completed, bind->wait_unlocked(bind->queue, 1), memory_order_release);
   simple_mtx_unlock(&bind->queue->submit_lock);
   return NULL;
}

static void *
submit_later_signal(void *opaque)
{
   struct pending_bind *bind = opaque;
   simple_mtx_lock(&bind->queue->submit_lock);
   *bind->queue->marker = 1; /* Later submission unblocks the prior GPU work. */
   simple_mtx_unlock(&bind->queue->submit_lock);
   return NULL;
}

static int
test_bind_does_not_block_later_submit(void *library)
{
   struct radv_ps5_queue *(*queue_get)(void) = dlsym(library, "radv_ps5_queue_get");
   bool (*wait_unlocked)(struct radv_ps5_queue *, uint64_t) =
      dlsym(library, "radv_ps5_queue_wait_unlocked");
   CHECK(queue_get && wait_unlocked);
   struct radv_ps5_queue *queue = queue_get();
   CHECK(queue);
   simple_mtx_lock(&queue->submit_lock);
   queue->submitted_seq = 1;
   *queue->marker = 0; /* Model GPU work stalled on a later submit's signal. */
   simple_mtx_unlock(&queue->submit_lock);
   struct pending_bind bind = {.queue = queue, .wait_unlocked = wait_unlocked};
   pthread_t thread;
   CHECK(pthread_create(&thread, NULL, wait_for_prior_gpu_work, &bind) == 0);
   const struct timespec pause = {.tv_nsec = 1000000};
   for (unsigned i = 0; i < 1000 && !atomic_load_explicit(&bind.started, memory_order_acquire); i++)
      nanosleep(&pause, NULL);
   CHECK(atomic_load_explicit(&bind.started, memory_order_acquire));
   pthread_t signal_thread;
   CHECK(pthread_create(&signal_thread, NULL, submit_later_signal, &bind) == 0);
   for (unsigned i = 0; i < 1000 && !atomic_load_explicit(&bind.completed, memory_order_acquire); i++)
      nanosleep(&pause, NULL);
   CHECK(atomic_load_explicit(&bind.completed, memory_order_acquire)); /* A lock-held wait blocks later submit. */
   CHECK(pthread_join(signal_thread, NULL) == 0);
   CHECK(pthread_join(thread, NULL) == 0);
   return 0;
}

int main(int argc, char **argv)
{
   if (argc != 2)
      return 2;
   void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   CHECK(library);
   bool (*init)(void) = dlsym(library, "radv_ps5_platform_init");
   CHECK(init && init());
   bool (*alloc)(uint64_t, uint64_t, bool, struct radv_ps5_memory *) = dlsym(library, "radv_ps5_memory_alloc");
   void (*free_bo)(struct radv_ps5_memory *) = dlsym(library, "radv_ps5_memory_free");
   bool (*reserve)(uint64_t, bool, bool, uint64_t, struct radv_ps5_memory *) = dlsym(library, "radv_ps5_vrange_reserve");
   void (*release)(struct radv_ps5_memory *) = dlsym(library, "radv_ps5_vrange_release");
   bool (*bind)(void *, uint64_t, const struct radv_ps5_memory *, uint64_t) = dlsym(library, "radv_ps5_vrange_bind");
   bool (*unbind)(void *, uint64_t) = dlsym(library, "radv_ps5_vrange_unbind");
   CHECK(alloc && free_bo && reserve && release && bind && unbind);
   CHECK(test_bind_does_not_block_later_submit(library) == 0);

   const uint64_t page = RADV_PS5_PAGE_BYTES;
   struct radv_ps5_memory backing = {0};
   CHECK(alloc(page * 4, page, false, &backing));

   for (unsigned window32 = 0; window32 < 2; window32++) {
      memset(backing.cpu, 0x15, page);
      memset(backing.cpu + page, 0x26, page);
      memset(backing.cpu + 2 * page, 0x37, page);
      struct radv_ps5_memory sparse = {0};
      CHECK(reserve(page * 4, window32 != 0, false, 0, &sparse));
      /* Model independent aperture occupants and overlapping remaps. */
      struct radv_ps5_memory second = {0};
      CHECK(reserve(page * 2, window32 != 0, false, 0, &second));
      CHECK(second.cpu != sparse.cpu);
      /* Adjacent sparse ranges are legal: test an address beyond both. */
      const uintptr_t sparse_end = (uintptr_t)sparse.cpu + sparse.bytes;
      const uintptr_t second_end = (uintptr_t)second.cpu + second.bytes;
      void *outside = (void *)(uintptr_t)((sparse_end > second_end ? sparse_end : second_end) + page);
      CHECK(bind(second.cpu, page, &backing, 2 * page));
      CHECK(second.cpu[0] == 0x37);
      CHECK((uintptr_t)sparse.cpu % page == 0 && sparse.bytes >= 4 * page);
      CHECK(sparse.cpu[0] == 0);
      CHECK(!bind(sparse.cpu + 1, page, &backing, 0));
      CHECK(!bind(sparse.cpu, page - 1, &backing, 0));
      CHECK(!bind(sparse.cpu, page, &backing, 1));
      CHECK(!bind(sparse.cpu, page, &backing, backing.bytes));
      CHECK(!bind(outside, page, &backing, 0));
      CHECK(!unbind(sparse.cpu + 1, page));
      CHECK(!unbind(outside, page));
      CHECK(bind(sparse.cpu, 2 * page, &backing, 0));
      CHECK(sparse.cpu[0] == 0x15 && sparse.cpu[page] == 0x26);
      CHECK(bind(sparse.cpu, page, &backing, 0));
      CHECK(unbind(sparse.cpu, page));
      CHECK(sparse.cpu[0] == 0 && second.cpu[0] == 0x37);
      CHECK(bind(sparse.cpu, page, &backing, 0));
      sparse.cpu[page] = 0x48;
      CHECK(backing.cpu[page] == 0x48);
      CHECK(unbind(sparse.cpu + page, page));
      CHECK(sparse.cpu[page] == 0 && backing.cpu[page] == 0x48);
      sparse.cpu[page] = 0x59; /* Unbound writes must never touch BO pages. */
      CHECK(backing.cpu[page] == 0x48);
      CHECK(bind(sparse.cpu + page, page, &backing, 2 * page));
      CHECK(sparse.cpu[page] == 0x37);
      CHECK(bind(sparse.cpu, page, &backing, page));
      CHECK(sparse.cpu[0] == 0x48);
      CHECK(unbind(sparse.cpu, 2 * page));
      CHECK(sparse.cpu[0] == 0 && sparse.cpu[page] == 0);
      release(&sparse);
      CHECK(unbind(second.cpu, page));
      release(&second);
   }
   free_bo(&backing);
   CHECK(dlclose(library) == 0);
   puts("PASS sparse aliases and unlocked GPU completion wait");
   return 0;
}
