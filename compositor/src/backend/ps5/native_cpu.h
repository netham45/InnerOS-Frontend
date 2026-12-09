#ifndef PS5WL_NATIVE_CPU_H
#define PS5WL_NATIVE_CPU_H

void ps5wl_native_cpu_start(void);

#if defined(PS5WL_PF) && PS5WL_PF
#include "pf.h"

/* The comp writer calls this once for the window before sealing its buffer.
 * HCPU_STATUS.tid identifies the last accepted runtime source:
 * 0 = none, 1 = kern.proc.pid_td, 2 = kern.proc.proc_td,
 * 3 = kern.proc.all_td, 4 = kern.proc.uid_td,
 * 5 = core task CPU times (endpoint carriers only),
 * 6 = native sysctl enriched with core endpoint task CPU times,
 * 7 = plain PID process totals, 8 = plain PID totals plus core task CPU. */
void ps5wl_native_cpu_pf_drain(uint64_t w, ps5pf_rec_fn sink);
#endif

#endif
