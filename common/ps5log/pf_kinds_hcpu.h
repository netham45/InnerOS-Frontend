/* Host-only observations, indexed by the BSD TID and sample timestamp. */
PF_KIND(HCPU_STATUS, 0x1400, "tid=source: 0 none, 1 pid_td, 2 proc_td, 3 all_td, 4 uid_td, 5 core tasks (endpoints only), 6 native plus core tasks, 7 plain PID process totals, 8 plain PID plus core tasks; a=attempted snapshots; b=accepted low32 and last core pid high32; c=last errno low32 and dropped observations high32")
PF_KIND(HCPU_NAME, 0x1401, "a=pid; b=name bytes 0-7; c=name bytes 8-15; little-endian NUL-padded")
PF_KIND(HCPU_TICKS, 0x1402, "a=timestamp offsets 1-2; b=offsets 3-4; c=offsets 5-6; paired u32 ns offsets low word first relative to t, zero padding")
/* Packed u32 thread sample: state [0:2], last CPU [3:7], on-CPU [8:12],
 * priority [13:20], runtime delta in us [21:31]. CPU 31 is unavailable or
 * off-CPU, and runtime 2047 means no baseline. SRUN (2) with on-CPU=31 is
 * runnable but not observed executing. CPU indices are the BSD kernel's. */
/* Source 5/6 endpoint-only observations use the core's cumulative Linux
 * utime+stime, not BSD ki_runtime; their state, CPUs and priority are unknown.
 * Source 5 does not claim compositor or native core-worker coverage. */
PF_KIND(HCPU_PACK, 0x1403, "a=packed samples 0-1; b=samples 2-3; c=samples 4-5; paired u32 words low first, count from ticks in [t,t+d]")
PF_KIND(HCPU_RUN, 0x1404, "a=one packed sample repeated for every tick in [t,t+d]; b=1 if first runtime has no baseline, else 0; c=0")
PF_KIND(HCPU_WIDE, 0x1405, "a=packed state/cpu/priority low21; b=runtime_delta_us; c=0")
PF_KIND(HCPU_CLOCK, 0x1406, "a=core 0-3 MHz in u16 lanes low first; b=core 4-7 MHz likewise; c=GFXCLK MHz; 0 unavailable")
PF_KIND(HCPU_THERM, 0x1407, "a=CPU degC; b=SoC sensor 0 degC; temperatures signed, UINT64_MAX unavailable; c=CPU rc low32 and SoC rc high32")
PF_KIND(HCPU_NAME_TAIL, 0x1408, "a=pid; b=little-endian name bytes 16-19; c=0; same t/tid as HCPU_NAME")
PF_KIND(HCPU_PROCESS_NAME, 0x1409, "tid=BSD pid; a=process name bytes 0-7; b=name bytes 8-15; c=0; little-endian NUL-padded")
PF_KIND(HCPU_PROCESS, 0x140a, "tid=BSD pid; a=absolute process ki_runtime in us, NOT per-thread; b=ki_numthreads; c=BSD parent pid; do not sum with endpoint thread CPU")
