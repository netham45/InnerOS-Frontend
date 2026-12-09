/* Frontend infrastructure kinds shared by the gpud and comp streams. */
/* 1 comp-main, 2 videoout, 3 render-wait, 4 flip, 5 vtest-client,
 * 6 vtest-worker, 7 context-worker, 8 ring-worker, 9 fence-watcher,
 * 10 radv-kick, 11 ring-monitor, 12 queue-sync, 13 gpud-accept,
 * 14 gpud-watchdog, 15 gpud-scanout, 16 gpud-proof,
 * 18 gpud-render-server, 19 pf-printer, 20 comp-sampler,
 * 21 comp-input, 22 comp-watchdog. */
PF_KIND(THR_CPU, 0x14f0, "tid=native BSD TID; t0=previous tick; t1=sample; a=role ID; b=CPU delta ns; c=absolute CLOCK_THREAD_CPUTIME_ID ns")
