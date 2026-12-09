#ifndef PS5WL_NATIVE_CPU_H
#define PS5WL_NATIVE_CPU_H

void ps5wl_native_cpu_start(void);

#if defined(PS5WL_PF) && PS5WL_PF
#include "pf.h"

/* The comp writer calls this once for the window before sealing its buffer.
 * HCPU_STATUS.tid identifies the last accepted kinfo source:
 * 0 = none, 1 = kern.proc.pid_td, 2 = kern.proc.proc_td, 3 = kern.proc.all. */
void ps5wl_native_cpu_pf_drain(uint64_t w, ps5pf_rec_fn sink);
#endif

#endif
