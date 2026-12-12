#ifndef PS5WL_HCPU_H
#define PS5WL_HCPU_H

#include <stdint.h>

/* Host CPU sampler for PF: one sample set per second, emitted as the
 * HCPU_* record kinds (pf_kinds_hcpu.h) through ps5pf_rec_comp and the
 * existing PF printer. All storage is static; nothing allocates per sample.
 * The thread is not realtime: it runs in the idle scheduling class (below
 * every guest and compositor thread) or does not run at all. */

#define HCPU_MAX_THREADS 1024u

struct hcpu_set;

struct hcpu_thread {
    uintptr_t identity;
    uint64_t runtime_us;
    uint32_t pid, tid;
    uint32_t info; /* hcpu_pack_info() */
    char name[20];
};

struct hcpu_process {
    uint32_t pid, ppid, threads;
    uint64_t runtime_us;
    char name[16];
};

struct hcpu_source {
    /* Fill the set with hcpu_add_*(); return 0, or an errno-style code. */
    int (*snapshot)(struct hcpu_set *set);
    /* Optional clocks/temperatures; fill with hcpu_set_hardware(). */
    void (*hardware)(struct hcpu_set *set);
};

uint32_t hcpu_pack_info(unsigned state, int lastcpu, int oncpu, unsigned priority);
void hcpu_add_thread(struct hcpu_set *set, const struct hcpu_thread *thread);
int hcpu_has_thread(const struct hcpu_set *set, uint32_t pid, uint32_t tid);
void hcpu_add_process(struct hcpu_set *set, const struct hcpu_process *process);
void hcpu_note_dropped(struct hcpu_set *set, uint32_t count);
/* source: HCPU_STATUS tid (see pf_kinds_hcpu.h); core_pid: 0 if unknown. */
void hcpu_set_source(struct hcpu_set *set, uint32_t source, uint32_t core_pid);
void hcpu_set_hardware(struct hcpu_set *set, uint64_t core_mhz0, uint64_t core_mhz1,
                       uint64_t gfx_mhz, uint64_t cpu_temp, uint64_t soc_temp,
                       uint64_t thermal_rc);

/* Starts the sampler thread; returns 0 or an errno-style code. */
int hcpu_start(const struct hcpu_source *source);

#endif
