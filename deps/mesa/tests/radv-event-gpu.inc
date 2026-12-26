/* radv-event-wait.sh puts this into the host model of a scratch tree's radv_ps5_platform.c, in place of its radv_ps5_submit and radv_ps5_submit_part: one GPU
 * queue for the process that runs what it is handed in order, as the console's does. It runs the packets that order memory (WAIT_REG_MEM, WRITE_DATA,
 * RELEASE_MEM) and CP DMA fills, and skips the rest. What a RELEASE_MEM writes for an event (the value 1) lands RADV_EVENT_GPU_MS later, while the queue goes on: a
 * wait that finds the 1 before that was let through by somebody else ("early"). */
#include <pthread.h>

struct model_words {
   struct model_words *next;
   uint32_t *words;
   uint32_t count;
};

static pthread_mutex_t model_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t model_cond = PTHREAD_COND_INITIALIZER;
static struct model_words *model_first, **model_last = &model_first;
static unsigned model_early;

static uint32_t *model_late_at;
static uint64_t model_late_ns;

__attribute__((visibility("default"))) unsigned ps5wl_radv_event_gpu_early(void);

unsigned
ps5wl_radv_event_gpu_early(void)
{
   return __atomic_load_n(&model_early, __ATOMIC_ACQUIRE);
}

static void
model_land(bool now)
{
   if (!model_late_at || (!now && radv_ps5_now_ns() < model_late_ns))
      return;
   __atomic_store_n(model_late_at, 1, __ATOMIC_RELEASE);
   model_late_at = NULL;
}

static void
model_run(const uint32_t *at, const uint32_t *end, uint64_t late_ns)
{
   while (at < end) {
      if (at[0] >> 30 != 3) {
         at++;
         continue;
      }
      const uint32_t op = at[0] >> 8 & 0xff, body = (at[0] >> 16 & 0x3fff) + 1;
      const uint32_t *const next = op == 0x10 && body == 0x4000 ? at + 1 : at + 1 + body;
      if (op == 0x3c && at[1] & 0x10) { /* WAIT_REG_MEM, memory */
         uint32_t *const memory = (uint32_t *)(uintptr_t)(((uint64_t)at[3] << 32) | (at[2] & ~3u));
         const uint32_t function = at[1] & 7, want = at[4], mask = at[5];
         for (;;) {
            const uint32_t value = __atomic_load_n(memory, __ATOMIC_ACQUIRE) & mask;
            if (function == 3 ? value == want : function == 5 ? value >= want : function == 4 ? value != want : true)
               break;
            model_land(false);
            radv_ps5_sleep_us(20);
         }
         if (memory == model_late_at)
            __atomic_fetch_add(&model_early, 1, __ATOMIC_ACQ_REL);
      } else if (op == 0x37 && (at[1] >> 8 & 0xf) != 0) { /* WRITE_DATA, memory */
         uint32_t *const memory = (uint32_t *)(uintptr_t)(((uint64_t)at[3] << 32) | at[2]);
         for (uint32_t i = 0; i < body - 3; i++)
            __atomic_store_n(&memory[i], at[4 + i], __ATOMIC_RELEASE);
      } else if (op == 0x49 && at[2] >> 29) { /* RELEASE_MEM */
         uint32_t *const memory = (uint32_t *)(uintptr_t)(((uint64_t)at[4] << 32) | at[3]);
         const uint32_t what = at[2] >> 29;
         model_land(true);
         if (what == 1 && at[5] == 1 && late_ns) {
            model_late_at = memory;
            model_late_ns = radv_ps5_now_ns() + late_ns;
         } else if (what == 1) {
            __atomic_store_n(memory, at[5], __ATOMIC_RELEASE);
         } else {
            const uint64_t value = what == 2 ? ((uint64_t)at[6] << 32) | at[5] : radv_ps5_now_ns() / 10;
            __atomic_store_n((uint64_t *)memory, value, __ATOMIC_RELEASE);
         }
      } else if (op == 0x50 && (at[1] >> 29 & 3) == 2) { /* DMA_DATA, a fill */
         uint32_t *const memory = (uint32_t *)(uintptr_t)(((uint64_t)at[5] << 32) | at[4]);
         for (uint32_t i = 0; i < (at[6] & 0x3ffffff) / 4; i++)
            __atomic_store_n(&memory[i], at[2], __ATOMIC_RELEASE);
      }
      at = next;
   }
}

static void *
model_thread(void *unused)
{
   (void)unused;
   const char *const late = getenv("RADV_EVENT_GPU_MS");
   const uint64_t late_ns = late ? strtoull(late, NULL, 10) * 1000000 : 0;
   for (;;) {
      pthread_mutex_lock(&model_lock);
      while (!model_first) {
         if (!model_late_at) {
            pthread_cond_wait(&model_cond, &model_lock);
            continue;
         }
         pthread_mutex_unlock(&model_lock);
         radv_ps5_sleep_us(20);
         model_land(false);
         pthread_mutex_lock(&model_lock);
      }
      struct model_words *const words = model_first;
      model_first = words->next;
      if (!model_first)
         model_last = &model_first;
      pthread_mutex_unlock(&model_lock);
      model_run(words->words, words->words + words->count, late_ns);
      free(words);
   }
   return NULL;
}

int
radv_ps5_submit_part(uint32_t *words, uint32_t count)
{
   static bool started;
   struct model_words *const item = malloc(sizeof(*item));
   *item = (struct model_words){.words = words, .count = count};
   pthread_mutex_lock(&model_lock);
   if (!started) {
      pthread_t thread;
      started = pthread_create(&thread, NULL, model_thread, NULL) == 0;
   }
   *model_last = item;
   model_last = &item->next;
   pthread_cond_signal(&model_cond);
   pthread_mutex_unlock(&model_lock);
   return 0;
}

int
radv_ps5_submit(uint32_t *words, uint32_t count, volatile uint32_t *marker, uint32_t marker_value)
{
   (void)marker;
   (void)marker_value; /* the words end with the packet that writes it */
   return radv_ps5_submit_part(words, count);
}
