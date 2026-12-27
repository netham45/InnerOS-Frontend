# Sourced by env/run and CI: INNEROS_PROFILE sets every profiling switch of the frontend (InnerOS-Kernel docs/BUILD_PROFILES.md).
# profiled (default): per-frame capture, gpud histograms, Venus timing and PC samples, heap accounting, CPU sampler.
# release: none of them, in the compositor, gpud, wlroots or Mesa. The fatal handler and the process heap are in both.
export INNEROS_PROFILE=${INNEROS_PROFILE:-profiled}
case $INNEROS_PROFILE in
    profiled)
        export PS5WL_PROFILING=1 PS5WL_PF=${PS5WL_PF:-1} PS5WL_HEAP_ACCOUNTING=1 PS5WL_ALLOC_CENSUS=true
        # Per-request phase, vrend fence and virgl-lock histograms (about 0.1-0.5 us per request, gpud_phase_hist.h) and
        # vrend draw-section timing (about 7 rdtsc per draw).
        export PS5WL_GPUD_PHASE_HIST=1 PS5WL_GPUD_DRAW_SECTIONS=1
        ;;
    release)
        export PS5WL_PROFILING=0 PS5WL_PF=0 PS5WL_HEAP_ACCOUNTING=0 PS5WL_ALLOC_CENSUS=false
        export PS5WL_GPUD_PHASE_HIST=0 PS5WL_GPUD_DRAW_SECTIONS=0
        ;;
    *) echo "INNEROS_PROFILE must be profiled or release, not $INNEROS_PROFILE" >&2; exit 2 ;;
esac
