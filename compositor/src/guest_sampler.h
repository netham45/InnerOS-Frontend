/* Read-only guest scripts run by session_ps5.c through the core's SPAWN, kept in a header so a host test (compositor/tests/guest-sampler.sh) can run
 * every one of them with mawk and busybox awk against a synthetic /proc and /sys.  Production leaves the three roots alone; the test overrides them:
 *   GS_PROC  the procfs root       GS_SYS  the sysfs root (debugfs and cgroup2 live below it)       GS_BIN  the directory of awk, ps, ls, ...
 *   GS_KMSG  where stage G writes (the host test must never write the host's /dev/kmsg)
 * Every script guards each operand it reads: mawk aborts the whole run when a file vanishes between the glob and the open (a thread that exits), so a
 * missing file must be skipped, never be an awk operand. */
#ifndef PS5WL_GUEST_SAMPLER_H
#define PS5WL_GUEST_SAMPLER_H

#ifndef GS_PROC
#define GS_PROC "/proc"
#endif
#ifndef GS_SYS
#define GS_SYS "/sys"
#endif
#ifndef GS_BIN
#define GS_BIN "/usr/bin"
#endif
#ifndef GS_KMSG
#define GS_KMSG "/dev/kmsg"
#endif

/* ---- the periodic sampler (GE1): one awk process, files as operands (they are fixed, always present procfs files) ----
 * /proc/stat is read in full: per-cpu and total ticks, ctxt, btime, processes, procs_running, procs_blocked, intr and softirq totals.
 * /proc/vmstat adds swap-in/out, oom_kill and the dirty counters and thresholds. */
#define GS_SAMPLE_AWK \
	"function chunk(t) { if (length(line)+length(t)+1 > 180) { " \
		"printf(\"guest-sample %s %s\\n\", name, line); line=\"\" } " \
		"line=line (line == \"\" ? \"\" : \" \") t } " \
	"function emit( i) { if (name == \"\") return; " \
		"if (name ~ /slabinfo$/) for (i=1; i<=10 && slab_name[i]!=\"\"; i++) " \
			"chunk(slab_name[i] \"=\" int(slab_bytes[i]/1024) \"k\"); " \
		"if (name ~ /(meminfo|vmstat|buddyinfo|slabinfo)$/ || name ~ /\\/stat$/ || name ~ /lkl_projection\\//) { " \
			"if (line!=\"\") printf(\"guest-sample %s %s\\n\", name, line); " \
		"} else printf(\"guest-sample %s %s%s\\n\", name, line, clipped ? \" [truncated]\" : \"\") } " \
	"function slab_rank(label, bytes, i, j) { for (i=1; i<=10; i++) " \
		"if (bytes > slab_bytes[i]) { " \
		"for (j=10; j>i; j--) { slab_bytes[j]=slab_bytes[j-1]; slab_name[j]=slab_name[j-1] } " \
		"slab_bytes[i]=bytes; slab_name[i]=substr(label,1,18); break } } " \
	"FNR == 1 { emit(); name=FILENAME; line=\"\"; clipped=0 } " \
	"FILENAME ~ /lkl_projection$/ { " \
		"key=$1; group=key ~ /^fault_/ ? \"fault\" : " \
			"key ~ /^pq_/ ? \"pq\" : " \
			"key ~ /^pstage_/ ? \"stages\" : " \
			"key ~ /^map2m_/ ? \"map2m\" : " \
			"key ~ /^sigbus_/ ? \"sigbus\" : \"general\"; " \
		"label=FILENAME \"/\" group; " \
		"if (name != label) { if (line != \"\") emit(); name=label; line=\"\" } " \
		"if ((group == \"pq\" || group == \"stages\") && line != \"\") { emit(); line=\"\" } " \
		"if (NF > 1) chunk($1 \"=\" $2); " \
		"for (i=3; i<=NF; i++) chunk($i); next } " \
	"FILENAME ~ /meminfo$/ { if ($1 ~ /^(MemTotal:|MemFree:|MemAvailable:|Buffers:|Cached:|SwapCached:|Active\\(file\\):|Inactive\\(file\\):|Active\\(anon\\):|Inactive\\(anon\\):|AnonPages:|Mapped:|AnonHugePages:|ShmemHugePages:|Slab:|SReclaimable:|SUnreclaim:|KernelStack:|PageTables:|Percpu:|VmallocUsed:|Unevictable:|Mlocked:|Zswap:|Zswapped:|SwapTotal:|SwapFree:|Shmem:|Dirty:|Writeback:)$/) " \
		"{ sub(/:$/, \"\", $1); chunk($1 \"=\" $2 \"k\") } next } " \
	"FILENAME ~ /vmstat$/ { if ($1 ~ /^(pgscan_|pgsteal_|allocstall_|workingset_refault|thp_|pswp(in|out)$|nr_(dirty|writeback|file_pages|shmem|free_pages|dirty_threshold|dirty_background_threshold|written|dirtied)$)/ || " \
		"$1 == \"pgfault\" || $1 == \"pgmajfault\" || $1 == \"oom_kill\" || " \
		"$1 == \"workingset_activate_file\" || " \
		"$1 == \"pgmigrate_success\" || $1 == \"pgmigrate_fail\" || $1 == \"nr_unevictable\" || $1 == \"nr_mlock\" || " \
		"$1 == \"compact_stall\" || $1 == \"compact_fail\" || $1 == \"compact_success\") " \
		"chunk($1 \"=\" $2); next } " \
	"FILENAME ~ /buddyinfo$/ { if (FNR > 0) { " \
		"zone=\"node\" $2 \":\" $4 \"=\"; sub(/,/, \"\", zone); " \
		"for (i=5; i<=NF; i++) zone=zone (i==5 ? \"\" : \",\") $i; chunk(zone) } next } " \
	"FILENAME ~ /\\/stat$/ { " \
		"if ($1 == \"cpu\") { s=$2; for (i=3; i<=NF && i<=10; i++) s=s \",\" $i; chunk(\"cpu=\" s) } " \
		"else if ($1 ~ /^cpu[0-9]+$/) chunk($1 \"=\" $2 \",\" $4 \",\" $5); " \
		"else if ($1 ~ /^(ctxt|btime|processes|procs_running|procs_blocked)$/) chunk($1 \"=\" $2); " \
		"else if ($1 == \"intr\" || $1 == \"softirq\") chunk($1 \"=\" $2); next } " \
	"{ text=$0; gsub(/[[:space:]]+/, \"=\", text); " \
		"if (length(line)+length(text)+1 > 420) { clipped=1; next } " \
		"line=line (line == \"\" ? \"\" : \" \") text } " \
	"END { emit(); name=\"" GS_PROC "/slabinfo\"; line=\"\"; " \
		"if ((getline slab_record < name) < 0) line=\"unreadable\"; " \
		"else while ((getline slab_record < name) > 0) { " \
		"split(slab_record, fields, /[[:space:]]+/); " \
		"if (fields[1] == \"#\" || fields[2] !~ /^[0-9]+$/) continue; " \
		"slab_rank(fields[1], fields[2]*fields[4]) } " \
		"emit(); close(name); " \
		"command=\"for f in " GS_PROC "/fs/jbd2/*/info; do [ -r \\\"$f\\\" ] && printf \\\"%s\\\\n\\\" \\\"$f\\\"; done\"; " \
		"while ((command | getline name) > 0) { " \
		"while ((getline record < name) > 0) { " \
		"line=\"\"; gsub(/[[:space:]]+/, \"=\", record); chunk(record); emit() } " \
		"close(name) } close(command) }"

#define GS_SAMPLE_FILES \
	GS_PROC "/loadavg\0" GS_PROC "/pressure/cpu\0" GS_PROC "/pressure/memory\0" GS_PROC "/pressure/io\0" \
	GS_PROC "/stat\0" GS_PROC "/lkl_projection\0" GS_PROC "/lkl_shmem\0" \
	GS_PROC "/meminfo\0" GS_PROC "/vmstat\0" GS_PROC "/buddyinfo\0"

/* ---- the GPU stall snapshot (D5) ----
 * The processes that matter to a guest GPU stall: the X and Wayland servers and compositors, the desktop shell, Steam, Wine and the game.  Each is printed
 * with every one of its threads (state, wchan, syscall; at most 96 threads), then every D thread of the system.  Pure shell builtins per thread; the only
 * execs are one awk per matched process and one head per D thread. */
#define GS_GPU_STALL_SH \
	"exec 2>/dev/null\n" \
	"n=0; t=0; for f in " GS_PROC "/[0-9]*/comm; do " \
	"IFS= read -r comm < \"$f\" || continue; " \
	"case \"$comm\" in Xorg|kwin_x11|kwin_wayland|Xwayland|plasmashell|steam|steamwebhelper|wine*|konsole|vkcube|game*|*Shipping*|*.exe) ;; *) continue;; esac; " \
	"p=${f#" GS_PROC "/}; p=${p%/comm}; " \
	"w=; IFS= read -r w < \"" GS_PROC "/$p/wchan\" || [ -n \"$w\" ] || w=unavailable; " \
	"s=$(" GS_BIN "/awk '$1==\"State:\" {print $2;exit}' \"" GS_PROC "/$p/status\" 2>/dev/null); " \
	"printf 'guest-gpu-stall pid=%s comm=%s state=%s wchan=%.70s\\n' \"$p\" \"$comm\" \"$s\" \"$w\"; " \
	"sys=$(" GS_BIN "/head -c 180 \"" GS_PROC "/$p/syscall\" 2>/dev/null); " \
	"printf 'guest-gpu-stall syscall pid=%s values=%.180s\\n' \"$p\" \"$sys\"; " \
	GS_BIN "/head -4 \"" GS_PROC "/$p/stack\" 2>/dev/null | " \
	GS_BIN "/awk '{print \"guest-gpu-stall stack \" substr($0,1,250)}'; " \
	"for tf in " GS_PROC "/$p/task/[0-9]*; do " \
	"[ \"$t\" -lt 96 ] || break; tid=${tf##*/}; [ \"$tid\" != \"$p\" ] || continue; " \
	"tc=; IFS= read -r tc 2>/dev/null < \"$tf/comm\"; " \
	"ts=; IFS= read -r ts 2>/dev/null < \"$tf/stat\"; ts=${ts##*) }; ts=${ts%% *}; " \
	"tw=; IFS= read -r tw 2>/dev/null < \"$tf/wchan\" || [ -n \"$tw\" ] || tw=unavailable; " \
	"tsys=; IFS= read -r tsys 2>/dev/null < \"$tf/syscall\"; " \
	"printf 'guest-gpu-stall thread pid=%s tid=%s comm=%s state=%s wchan=%.70s syscall=%.80s\\n' " \
	"\"$p\" \"$tid\" \"$tc\" \"$ts\" \"$tw\" \"$tsys\"; t=$((t+1)); done; " \
	"n=$((n+1)); [ \"$n\" -lt 12 ] || break; done; " \
	"printf 'guest-gpu-stall summary matched=%s threads=%s\\n' \"$n\" \"$t\"; " \
	GS_BIN "/ps -eLo tid=,stat= | " \
	GS_BIN "/awk '$2 ~ /^D/ {print $1}' | " \
	"while IFS= read -r p; do " \
	"IFS= read -r comm < \"" GS_PROC "/$p/comm\" || comm=?; " \
	"sys=$(" GS_BIN "/head -c 180 \"" GS_PROC "/$p/syscall\" 2>/dev/null); " \
	"printf 'guest-gpu-stall blocked tid=%s comm=%s syscall=%.180s\\n' \"$p\" \"$comm\" \"$sys\"; " \
	GS_BIN "/head -4 \"" GS_PROC "/$p/stack\" 2>/dev/null | " \
	GS_BIN "/awk '{print \"guest-gpu-stall blocked-stack \" substr($0,1,250)}'; " \
	"done"

/* ---- the soft-renderer scan (D3) ----
 * One minute, one read-only process. A path list is built by the shell with each operand tested readable, and the awk reads every file itself with
 * getline, so a thread that exits mid-scan costs one skipped file instead of mawk aborting the run (scanned=0 in 1198 of 1220 runs). The summary
 * carries the scan's own exit status. A program's open files are read by one ls: one readlink for each started 1,900 processes in a row beside a game. */
#define GS_SOFT_RENDER_SH \
	"scan=0; mapped=0; offenders=0; " \
	"list() { for f in " GS_PROC "/[0-9]*/maps " GS_PROC "/[0-9]*/task/[0-9]*/comm; do [ -r \"$f\" ] && printf '%s\\n' \"$f\"; done; }; " \
	"out=$(list | " GS_BIN "/awk '" \
	"function pid(path,a,n,i,r) { n=split(path,a,\"/\"); r=\"\"; " \
		"for (i=1; i<n; i++) if (a[i]==\"proc\") r=a[i+1]; return r } " \
	"{ f=$0; p=pid(f); if (p==\"\") next; " \
		"if (f ~ /\\/maps$/) { seen[p]=1; while ((getline l < f) > 0) { " \
			"if (index(l,\"/swrast_dri.so\")) sw[p]=1; " \
			"if (index(l,\"/kms_swrast_dri.so\")) kms[p]=1; " \
			"if (index(l,\"libvulkan_lvp.so\")) lvp[p]=1 } close(f); next } " \
		"if (f ~ /\\/comm$/) { if ((getline l < f) > 0) { " \
			"if (l ~ /^llvmpipe-/) ll[p]++; " \
			"if (l ~ /^(lavapipe|lvp-)/) lv[p]++ } close(f) } } " \
	"END { for (p in seen) { " \
		"name=\"?\"; file=\"" GS_PROC "/\" p \"/comm\"; " \
		"if ((getline value < file)>0) name=substr(value,1,16); close(file); " \
		"printf \"%s|%s|%u|%u|%u|%u|%u\\n\", " \
		"p,name,ll[p],lv[p],sw[p],kms[p],lvp[p] } }' 2>/dev/null); rc=$?; " \
	"printf '%s\\n' \"$out\" | { " \
	"while IFS='|' read -r p name ll lv sw kms lvp; do " \
	"[ -n \"$p\" ] || continue; " \
	"scan=$((scan+1)); [ $((ll+lv+sw+kms+lvp)) -ne 0 ] || continue; " \
	"hardware=0; case \"$(" GS_BIN "/ls -l \"" GS_PROC "/$p/fd\" 2>/dev/null)\" in *'-> /dev/dri/'*) hardware=1;; esac; " \
	"software=0; if [ $((ll+lv)) -gt 0 ] || " \
	"{ [ $((sw+kms+lvp)) -gt 0 ] && [ \"$hardware\" -eq 0 ]; }; then " \
	"software=1; offenders=$((offenders+1)); else mapped=$((mapped+1)); fi; " \
	"printf 'guest-soft-render pid=%s comm=%s llvmpipe=%s lavapipe=%s " \
	"swrast=%s kms_swrast=%s lvp=%s hardware_fd=%s selected=%s\\n' " \
	"\"$p\" \"$name\" \"$ll\" \"$lv\" \"$sw\" \"$kms\" \"$lvp\" \"$hardware\" \"$software\"; " \
	"done; printf 'guest-soft-render summary scanned=%s mapped_only=%s offenders=%s awk_rc=%s\\n' " \
	"\"$scan\" \"$mapped\" \"$offenders\" \"$rc\"; }"

/* ---- the per-process memory scan ----
 * Every 20 s, one read-only process: /proc/<pid>/status of every process (a path list built with each operand tested readable; the awk reads the files itself with
 * getline, so a process that exits mid-scan costs one skipped file). Kernel threads have no VmRSS and are skipped. Prints the guest-wide totals (RSS split into
 * anon / file / shmem, plus swapped-out anon+shmem), the eight processes with the most anon+swap, and the six process names (Wine renames its processes after the
 * exe) with the most anon+swap summed, so "what the guest's memory went to" is answered by name and by pid at the moment MemAvailable collapses.
 * The same pass reads /proc/<pid>/io: `guest-procmem io total_read=` (read_bytes of every process that is alive, KiB) and the six processes that read most (at least 20 MiB):
 * which process the guest's block reads belong to (the Steam start reads 1.2 to 2.2 GiB, and a start that verifies every executable reads 0.6 GiB more). */
#define GS_PROCMEM_SH \
	"list() { for f in " GS_PROC "/[0-9]*/status; do [ -r \"$f\" ] && printf '%s\\n' \"$f\"; done; }; " \
	"list | " GS_BIN "/awk '" \
	"{ f=$0; n=split(f, seg, \"/\"); p=seg[n-1]; nm=\"\"; rss=0; an=0; fl=0; sh=0; sw=0; " \
		"while ((getline l < f) > 0) { " \
			"if (l ~ /^Name:/) { nm=l; sub(/^Name:[[:space:]]*/, \"\", nm); gsub(/[[:space:]]/, \"_\", nm) } " \
			"else if (l ~ /^VmRSS:/) { split(l, v, /[[:space:]]+/); rss=v[2]+0 } " \
			"else if (l ~ /^RssAnon:/) { split(l, v, /[[:space:]]+/); an=v[2]+0 } " \
			"else if (l ~ /^RssFile:/) { split(l, v, /[[:space:]]+/); fl=v[2]+0 } " \
			"else if (l ~ /^RssShmem:/) { split(l, v, /[[:space:]]+/); sh=v[2]+0 } " \
			"else if (l ~ /^VmSwap:/) { split(l, v, /[[:space:]]+/); sw=v[2]+0 } } " \
		"close(f); if (rss + sw == 0) next; if (nm == \"\") nm=\"?\"; " \
		"procs++; Trss+=rss; Tan+=an; Tfl+=fl; Tsh+=sh; Tsw+=sw; ga[nm]+=an; gs[nm]+=sw; gh[nm]+=sh; gn[nm]++; k=an+sw; " \
		"io=f; sub(/status$/, \"io\", io); rb=0; rch=0; wb=0; wch=0; " \
		"while ((getline l < io) > 0) { " \
			"if (l ~ /^read_bytes:/) { split(l, v, /[[:space:]]+/); rb=int(v[2]/1024) } " \
			"else if (l ~ /^write_bytes:/) { split(l, v, /[[:space:]]+/); wb=int(v[2]/1024) } " \
			"else if (l ~ /^wchar:/) { split(l, v, /[[:space:]]+/); wch=int(v[2]/1024) } " \
			"else if (l ~ /^rchar:/) { split(l, v, /[[:space:]]+/); rch=int(v[2]/1024) } } " \
		"close(io); Trb+=rb; Twb+=wb; " \
		"for (i=1; i<=6; i++) if (wb >= 20480 && wb > wk[i]) { " \
			"for (j=6; j>i; j--) { wk[j]=wk[j-1]; wp[j]=wp[j-1]; wn[j]=wn[j-1]; wcs[j]=wcs[j-1] } " \
			"wk[i]=wb; wp[i]=p; wn[i]=nm; wcs[i]=wch; break } " \
		"for (i=1; i<=6; i++) if (rb >= 20480 && rb > rk[i]) { " \
			"for (j=6; j>i; j--) { rk[j]=rk[j-1]; rp[j]=rp[j-1]; rn[j]=rn[j-1]; rcs[j]=rcs[j-1] } " \
			"rk[i]=rb; rp[i]=p; rn[i]=nm; rcs[i]=rch; break } " \
		"for (i=1; i<=8; i++) if (k > pk[i]) { " \
			"for (j=8; j>i; j--) { pk[j]=pk[j-1]; pp[j]=pp[j-1]; pl[j]=pl[j-1] } " \
			"pk[i]=k; pp[i]=p; pl[i]=an \" \" sh \" \" fl \" \" sw \" \" nm; break } } " \
	"END { printf \"guest-procmem total procs=%d rss=%dk anon=%dk file=%dk shmem=%dk swap=%dk\\n\", procs, Trss, Tan, Tfl, Tsh, Tsw; " \
		"printf \"guest-procmem io total_read=%dk\\n\", Trb; " \
		"printf \"guest-procmem io total_write=%dk\\n\", Twb; " \
		"for (i=1; i<=6 && wk[i] > 0; i++) printf \"guest-procmem iow pid=%s comm=%s write=%dk wchar=%dk\\n\", wp[i], wn[i], wk[i], wcs[i]; " \
		"for (i=1; i<=6 && rk[i] > 0; i++) printf \"guest-procmem io pid=%s comm=%s read=%dk rchar=%dk\\n\", rp[i], rn[i], rk[i], rcs[i]; " \
		"for (i=1; i<=8 && pk[i] > 0; i++) { split(pl[i], q, \" \"); " \
			"printf \"guest-procmem proc pid=%s comm=%s anon=%dk shmem=%dk file=%dk swap=%dk\\n\", pp[i], q[5], q[1], q[2], q[3], q[4] } " \
		"for (g in gn) { k=ga[g]+gs[g]; for (i=1; i<=6; i++) if (k > gk[i]) { " \
			"for (j=6; j>i; j--) { gk[j]=gk[j-1]; gname[j]=gname[j-1] } gk[i]=k; gname[i]=g; break } } " \
		"for (i=1; i<=6 && gk[i] > 0; i++) { g=gname[i]; " \
			"printf \"guest-procmem group comm=%s n=%d anon=%dk shmem=%dk swap=%dk\\n\", g, gn[g], ga[g], gh[g], gs[g] } }'"

/* ---- the memory-class scan ----
 * Every 3 minutes, one read-only process, to answer "what is the biggest process's memory": the three processes with the most anon+swap get their /proc/<pid>/smaps_rollup
 * (Pss split into anon / file / shmem, swap), and the biggest one's /proc/<pid>/smaps is summed by what each mapping is (heap, anon, stack, the virtio-gpu / DRM device
 * (`dri`: blobs and dumb buffers mapped into the process), shared memory (memfd, /dev/shm, SysV), game assets (.pak/.utoc/.ucas), libraries, Windows images, cache files, other
 * files): `guest-memclass pid= comm= class= vmas= size= rss= anon= swap=` for the ten biggest classes by rss+swap.  The smaps read is bounded by `timeout -s KILL 30` when it exists
 * (seq_file hands the kernel's mmap lock back every few mappings, but a game with tens of thousands of mappings is a long read on a guest that is swapping).  The last line is the
 * guest's zswap (debugfs counters and module parameters, `na` where unreadable: the kernel may not have zswap, or debugfs may not be mounted): the pool's size against what it holds. */
/* Where the tmpfs scan looks and where the game's assets live (the host test points both at its fixture tree). */
#ifndef GS_TMPFS_DIRS
#define GS_TMPFS_DIRS "/dev/shm /run /tmp"
#endif
#ifndef GS_ASSET_ROOT
#define GS_ASSET_ROOT "/home"
#endif
#define GS_MEMCLASS_SH \
	"exec 2>/dev/null\n" \
	"list() { for f in " GS_PROC "/[0-9]*/status; do [ -r \"$f\" ] && printf '%s\\n' \"$f\"; done; }\n" \
	"top=$(list | " GS_BIN "/awk '" \
	"{ f=$0; n=split(f, seg, \"/\"); p=seg[n-1]; an=0; sw=0; " \
		"while ((getline l < f) > 0) { " \
			"if (l ~ /^RssAnon:/) { split(l, v, /[[:space:]]+/); an=v[2]+0 } " \
			"else if (l ~ /^VmSwap:/) { split(l, v, /[[:space:]]+/); sw=v[2]+0 } } " \
		"close(f); k=an+sw; for (i=1; i<=3; i++) if (k > pk[i]) { " \
			"for (j=3; j>i; j--) { pk[j]=pk[j-1]; pp[j]=pp[j-1] } pk[i]=k; pp[i]=p; break } } " \
	"END { for (i=1; i<=3; i++) if (pk[i] > 0) printf \"%s \", pp[i]; printf \"\\n\" }')\n" \
	"first=\n" \
	"for p in $top; do\n" \
	"[ -r " GS_PROC "/$p/smaps_rollup ] || continue\n" \
	"[ -n \"$first\" ] || first=$p\n" \
	"c=; IFS= read -r c < " GS_PROC "/$p/comm\n" \
	GS_BIN "/awk -v p=\"$p\" -v c=\"$c\" '" \
		"$1 == \"Rss:\" { rss=$2 } $1 == \"Pss:\" { pss=$2 } $1 == \"Pss_Anon:\" { pa=$2 } $1 == \"Pss_File:\" { pf=$2 } " \
		"$1 == \"Pss_Shmem:\" { ps=$2 } $1 == \"Swap:\" { sw=$2 } " \
		"END { gsub(/[[:space:]]/, \"_\", c); printf \"guest-memclass rollup pid=%s comm=%s rss=%dk pss=%dk anon=%dk file=%dk shmem=%dk swap=%dk\\n\", " \
			"p, c, rss, pss, pa, pf, ps, sw }' " GS_PROC "/$p/smaps_rollup\n" \
	"done\n" \
	"if [ -n \"$first\" ] && [ -r " GS_PROC "/$first/smaps ]; then\n" \
	"c=; IFS= read -r c < " GS_PROC "/$first/comm\n" \
	"t=; [ -x " GS_BIN "/timeout ] && t=\"" GS_BIN "/timeout -s KILL 30\"\n" \
	"$t " GS_BIN "/awk -v p=\"$first\" -v c=\"$c\" '" \
		"function cls(path) { " \
			"if (path == \"\") return \"anon\"; if (path == \"[heap]\") return \"heap\"; if (path ~ /^\\[stack/) return \"stack\"; " \
			"if (path ~ /^\\[/) return \"special\"; if (path ~ /^\\/dev\\/dri\\//) return \"dri\"; " \
			"if (path ~ /^\\/dev\\/shm\\// || path ~ /^\\/memfd:/ || path ~ /^\\/SYSV/ || path ~ /^\\/dev\\/zero/) return \"shm\"; " \
			"if (path ~ /\\.(pak|utoc|ucas)/) return \"assets\"; if (path ~ /\\.so(\\.[0-9.]+)?$/) return \"lib\"; " \
			"if (path ~ /\\.(dll|exe|drv|sys)(\\.so)?$/) return \"pe\"; if (path ~ /(cache|shader|\\.idx$|\\.db$)/) return \"cache\"; " \
			"return \"file\" } " \
		"$1 ~ /^[0-9a-f]+-[0-9a-f]+$/ { path=\"\"; for (i=6; i<=NF; i++) path=path (i > 6 ? \" \" : \"\") $i; k=cls(path); vm[k]++; next } " \
		"$1 == \"Size:\" { sz[k]+=$2 } $1 == \"Rss:\" { rs[k]+=$2 } $1 == \"Anonymous:\" { an[k]+=$2 } $1 == \"Swap:\" { sw[k]+=$2 } " \
		"END { gsub(/[[:space:]]/, \"_\", c); for (g in vm) { v=rs[g]+sw[g]; for (i=1; i<=10; i++) if (v > tv[i]) { " \
			"for (j=10; j>i; j--) { tv[j]=tv[j-1]; tn[j]=tn[j-1] } tv[i]=v; tn[i]=g; break } } " \
		"for (i=1; i<=10 && tv[i] > 0; i++) { g=tn[i]; " \
			"printf \"guest-memclass pid=%s comm=%s class=%s vmas=%d size=%dk rss=%dk anon=%dk swap=%dk\\n\", p, c, g, vm[g], sz[g], rs[g], an[g], sw[g] } }' " \
		GS_PROC "/$first/smaps\n" \
	"fi\n" \
	"z=; for f in pool_total_size stored_pages written_back_pages pool_limit_hit reject_compress_poor reject_alloc_fail; do v=; " \
		"[ -r " GS_SYS "/kernel/debug/zswap/$f ] && IFS= read -r v < " GS_SYS "/kernel/debug/zswap/$f; z=\"$z $f=${v:-na}\"; done\n" \
	"printf 'guest-memclass zswap-counters%s\\n' \"$z\"\n" \
	"z=; for f in enabled max_pool_percent compressor zpool; do v=; [ -r " GS_SYS "/module/zswap/parameters/$f ] && IFS= read -r v < " GS_SYS "/module/zswap/parameters/$f; z=\"$z $f=${v:-na}\"; done\n" \
	"printf 'guest-memclass zswap-params%s\\n' \"$z\"\n" \
	/* Who holds the memory that no process owns (meminfo Shmem and Unevictable against the processes' own shmem): dma-bufs by exporter, the biggest tmpfs directories and the assets' page cache. */ \
	"if [ -r " GS_SYS "/kernel/debug/dma_buf/bufinfo ]; then " GS_BIN "/awk '$1 ~ /^[0-9]+$/ && NF >= 5 { n[$5]++; t[$5]+=$1 } " \
		"END { for (e in n) printf \"guest-memclass dmabuf exporter=%s n=%d total=%dk\\n\", e, n[e], t[e]/1024 }' " GS_SYS "/kernel/debug/dma_buf/bufinfo; fi\n" \
	"if [ -x " GS_BIN "/du ] && [ -x " GS_BIN "/sort ] && [ -x " GS_BIN "/head ]; then t=; [ -x " GS_BIN "/timeout ] && t=\"" GS_BIN "/timeout -s KILL 20\"\n" \
	"$t " GS_BIN "/du -ak " GS_TMPFS_DIRS " | " GS_BIN "/sort -rn | " GS_BIN "/head -n 8 | " GS_BIN "/awk '{ k=$1; sub(/^[0-9]+[ \\t]+/, \"\"); printf \"guest-memclass tmpfs-top %dk %s\\n\", k, substr($0, 1, 120) }'\n" \
	"fi\n" \
	"if [ -x " GS_BIN "/fincore ] && [ -x " GS_BIN "/find ] && [ -x " GS_BIN "/xargs ] && [ -x " GS_BIN "/head ]; then t=; [ -x " GS_BIN "/timeout ] && t=\"" GS_BIN "/timeout -s KILL 20\"\n" \
	"$t " GS_BIN "/find " GS_ASSET_ROOT " -maxdepth 9 -type f \\( -name '*.pak' -o -name '*.utoc' -o -name '*.ucas' \\) | " GS_BIN "/head -n 400 | " GS_BIN "/xargs -r " GS_BIN "/fincore -b -n -o RES,SIZE 2>/dev/null | " \
		GS_BIN "/awk '{ r+=$1; s+=$2; n++ } END { printf \"guest-memclass assets-cache files=%d resident=%dk size=%dk\\n\", n, r/1024, s/1024 }'\n" \
	"fi\n" \
	/* What the game decided about memory: the engine's own log (OakGame.log under the Proton prefix), the lines about the RHI adapter and its memory, the streaming pool, memory stats and the memory bucket. */ \
	"if [ -x " GS_BIN "/find ] && [ -x " GS_BIN "/head ]; then t=; [ -x " GS_BIN "/timeout ] && t=\"" GS_BIN "/timeout -s KILL 20\"\n" \
	"u=$($t " GS_BIN "/find " GS_ASSET_ROOT " -maxdepth 14 -type f -name OakGame.log | " GS_BIN "/head -n 1)\n" \
	"if [ -n \"$u\" ] && [ -r \"$u\" ]; then $t " GS_BIN "/awk 'BEGIN { n=0 } n < 28 && /(LogRHI|LogD3D12|LogVulkan|LogMemory|LogStreaming|LogTextureStreaming|LogSynthBenchmark|LogInit).*(VRAM|Video|Memory|memory|Pool|pool|Adapter|Physical|Bucket|bucket|GB|MB)|r\\.Streaming|PoolSize/ " \
		"{ l=$0; sub(/^\\[[^]]*\\]\\[[ 0-9]*\\]/, \"\", l); printf \"guest-memclass uelog %s\\n\", substr(l, 1, 170); n++ }' \"$u\"; fi\n" \
	"fi\n"

/* ---- the deep snapshot, stage G (metrics plan section 4) ----
 * One process, at most 300 lines of at most 240 bytes, written to /dev/kmsg as `<6>ps5: deep id=N ...` (level 6 reaches the core's text ring, which drains
 * outside the CONSOLE ring); stdout when /dev/kmsg cannot be written. The runtime prepends `id=<n>; why='<reason>';`.
 * No per-thread exec: threads are read with shell builtins; the execs are ps and awk (selection), one ls+awk per top-6 process, up to 16 readlink and
 * 8 futex-map lookups, up to 4 dd+od for the kwin poll arrays, ss, and one `timeout -s KILL 3 sh` per debugfs group (a read that never returns costs
 * its own group, not the snapshot). Every operand is tested before it is read. */
#define GS_DEEP_HELPERS \
	"exec 2>/dev/null\n" \
	"P=" GS_PROC "; S=" GS_SYS "; B=" GS_BIN "; DBG=$S/kernel/debug\n" \
	"if [ -w " GS_KMSG " ]; then exec 3>" GS_KMSG "; else exec 3>&1; fi\n" \
	"rd() { x=; [ -r \"$2\" ] && IFS= read -r x < \"$2\"; eval \"$1=\\$x\"; }\n" \
	"isnum() { [ ${#1} -le 14 ] || return 1; case \"$1\" in *[!0-9a-fx]*|'') return 1;; 0x?*) return 0;; *) return 1;; esac; }\n" \
	"out=; tag=; add() { if [ ${#out} -gt 170 ]; then echo \"$tag$out\"; out=; fi; out=\"$out $1\"; }\n" \
	"flush() { [ -z \"$out\" ] || echo \"$tag$out\"; out=; }\n"

#define GS_DEEP_BODY \
	"rd up $P/uptime; rd la $P/loadavg\n" \
	"echo \"begin why=$why uptime=${up%% *} load=$la\"\n" \
	/* memory and reclaim */ \
	"tag=meminfo; if [ -r $P/meminfo ]; then while IFS=' :' read -r k v u; do case $k in MemFree|MemAvailable|Dirty|Writeback|AnonPages|Slab|SUnreclaim|Shmem|Mapped|SwapFree) add $k=$v;; esac; done < $P/meminfo; fi; flush\n" \
	"tag=vmstat; if [ -r $P/vmstat ]; then while read -r k v; do case $k in nr_dirty|nr_writeback|nr_dirty_threshold|nr_dirty_background_threshold|nr_written|nr_dirtied|pswpin|pswpout|oom_kill|allocstall_*|pgscan_direct|pgsteal_direct|pgscan_kswapd|pgsteal_kswapd|workingset_refault_anon|workingset_refault_file) add $k=$v;; esac; done < $P/vmstat; fi; flush\n" \
	"for f in $P/pressure/cpu $P/pressure/memory $P/pressure/io; do [ -r $f ] || continue; l=; while IFS= read -r a; do l=\"$l ${a%% total=*}\"; done < $f; echo \"psi ${f##*/}$l\"; done\n" \
	"c=0; for f in $S/fs/cgroup/memory.pressure $S/fs/cgroup/*/memory.pressure $S/fs/cgroup/*/*/memory.pressure $S/fs/cgroup/*/*/*/memory.pressure; do " \
	"[ -r \"$f\" ] || continue; c=$((c+1)); [ $c -le 24 ] || break; d=${f%/memory.pressure}; l=; " \
	"while IFS= read -r a; do l=\"$l ${a%% total=*}\"; done < \"$f\"; e=; " \
	"if [ -r \"$d/memory.events\" ]; then while IFS= read -r a; do e=\"$e ${a% *}=${a#* }\"; done < \"$d/memory.events\"; fi; " \
	"echo \"cg ${d#$S/fs/cgroup}$l |$e\"; done\n" \
	/* block layer */ \
	"for d in $S/block/*; do [ -r $d/inflight ] || continue; rd x $d/inflight; set -- $x; echo \"blk ${d##*/} inflight=$1/$2\"; done\n" \
	"if [ -r $P/diskstats ]; then while read -r a b dn rest; do case $dn in vd*|sd*|nvme*|mmcblk*) case $dn in *[0-9]) ;; *) echo \"disk $dn $rest\";; esac;; esac; done < $P/diskstats; fi\n" \
	"if [ -d $DBG/block ] || [ -d $DBG/bdi ]; then $B/timeout -s KILL 3 /bin/sh -c '" \
	"for h in \"$1\"/block/*/hctx*; do [ -d \"$h\" ] || continue; r=${h#$1/block/}; " \
	"for f in busy tags state dispatch; do [ -r \"$h/$f\" ] || continue; l=; n=0; " \
	"while IFS= read -r a && [ $n -lt 6 ]; do l=\"$l|$a\"; n=$((n+1)); done < \"$h/$f\"; echo \"hctx $r/$f $l\"; done; done; " \
	"for f in \"$1\"/block/*/rqos/wbt/* \"$1\"/block/*/rq_qos/wbt/*; do [ -r \"$f\" ] || continue; l=; read -r l < \"$f\"; echo \"wbt ${f#$1/block/} $l\"; done; " \
	"for f in \"$1\"/bdi/*/stats; do [ -r \"$f\" ] || continue; l=; n=0; " \
	"while IFS= read -r a && [ $n -lt 12 ]; do l=\"$l|$a\"; n=$((n+1)); done < \"$f\"; echo \"bdi ${f#$1/bdi/} $l\"; done' sh $DBG; fi\n" \
	/* the virtio-gpu and dma-buf state */ \
	"if [ -d $DBG/dri ]; then $B/timeout -s KILL 3 /bin/sh -c '" \
	"for f in \"$1\"/dri/0/virtio-gpu-irq-fence \"$1\"/dri/0/clients; do [ -r \"$f\" ] || continue; l=; n=0; " \
	"while IFS= read -r a && [ $n -lt 16 ]; do l=\"$l|$a\"; n=$((n+1)); done < \"$f\"; echo \"dri ${f#$1/dri/} $l\"; done' sh $DBG; fi\n" \
	"if [ -r $DBG/dma_buf/bufinfo ]; then $B/timeout -s KILL 3 /bin/sh -c '" \
	"n=0; while IFS= read -r a && [ $n -lt 40 ]; do echo \"dmabuf $a\"; n=$((n+1)); done < \"$1/dma_buf/bufinfo\"' sh $DBG; fi\n" \
	/* thread selection: every D thread and every thread of the six largest processes */ \
	"ps=$($B/ps -eLo tid=,pid=,stat=,rss=,comm= 2>/dev/null)\n" \
	"sel=$(printf '%s\\n' \"$ps\" | $B/awk '" \
	"{ tid=$1; pid=$2; st=$3; rss=$4; comm=$5; for (i=6;i<=NF;i++) comm=comm \"_\" $i; " \
	"rssof[pid]=rss+0; name[pid]=comm; thr[pid]=thr[pid] \" \" tid; if (st ~ /^D/) dd[tid]=pid } " \
	"END { for (r=0; r<6; r++) { best=\"\"; for (p in rssof) if (!(p in top) && (best==\"\" || rssof[p]>rssof[best])) best=p; " \
	"if (best==\"\") break; top[best]=1; printf \"top %s %s %d\\n\", best, name[best], rssof[best] } " \
	"for (t in dd) printf \"d %s %s\\n\", t, dd[t]; " \
	"n=0; for (p in top) { m=split(thr[p], a, \" \"); for (i=1;i<=m && n<64;i++) { printf \"t %s %s\\n\", a[i], p; n++ } } }')\n" \
	"kw=; for f in $P/[0-9]*/comm; do rd c $f; case $c in kwin_wayland|kwin_x11) kw=${f#$P/}; kw=${kw%/comm}; break;; esac; done\n" \
	"tops=; seen=' '; nthr=0; fdq=; fxq=; pq=; eq=\n" \
	"while read -r kind a b c; do case $kind in\n" \
	"top) echo \"top pid=$a comm=$b rss_kb=$c\"; tops=\"$tops $a\";;\n" \
	"t|d) tid=$a; pid=$b; case \"$seen\" in *\" $tid \"*) continue;; esac; seen=\"$seen$tid \"; [ $nthr -lt 64 ] || continue; nthr=$((nthr+1)); " \
	"f=$P/$pid/task/$tid; rd tc $f/comm; rd st $f/stat; st=${st##*) }; st=${st%% *}; rd wc $f/wchan; rd sc $f/syscall; " \
	"printf 'thr tid=%s pid=%s k=%s comm=%s st=%s wchan=%s sys=%.130s\\n' \"$tid\" \"$pid\" \"$kind\" \"$tc\" \"$st\" \"${wc:-0}\" \"$sc\"; " \
	"if [ \"$kind\" = d ] || [ \"$st\" = D ]; then n=0; if [ -r $f/stack ]; then while IFS= read -r l && [ $n -lt 4 ]; do echo \"stk tid=$tid $l\"; n=$((n+1)); done < $f/stack; fi; fi; " \
	"set -- $sc; nr=$1; a0=$2; a1=$3; " \
	"case \"$nr\" in 1|18|74|75|296) isnum \"$a0\" && fdq=\"$fdq $pid:$((a0))\";; 202) isnum \"$a0\" && fxq=\"$fxq $pid:$a0\";; " \
	"7|271) [ \"$pid\" = \"$kw\" ] && isnum \"$a0\" && isnum \"$a1\" && pq=\"$pq $tid:$pid:$a0:$a1\";; " \
	"232|281) [ \"$pid\" = \"$kw\" ] && isnum \"$a0\" && eq=\"$eq $pid:$((a0))\";; esac;;\n" \
	"esac; done <<EOF\n$sel\nEOF\n" \
	/* arg0 of the blocking write/fsync calls, resolved to a path */ \
	"n=0; done_fd=' '; for e in $fdq; do case \"$done_fd\" in *\" $e \"*) continue;; esac; done_fd=\"$done_fd$e \"; n=$((n+1)); [ $n -le 16 ] || break; " \
	"pid=${e%%:*}; fd=${e#*:}; lnk=$($B/readlink $P/$pid/fd/$fd 2>/dev/null); fi=; " \
	"if [ -r $P/$pid/fdinfo/$fd ]; then while read -r k v; do case $k in pos:|flags:) fi=\"$fi ${k%:}=$v\";; esac; done < $P/$pid/fdinfo/$fd; fi; " \
	"echo \"fd pid=$pid fd=$fd -> ${lnk:-?}$fi\"; done\n" \
	/* the kwin wait set: epoll interest lists and the ppoll arrays through /proc/<pid>/mem */ \
	"n=0; for e in $eq; do n=$((n+1)); [ $n -le 4 ] || break; pid=${e%%:*}; fd=${e#*:}; [ -r $P/$pid/fdinfo/$fd ] || continue; l=; m=0; " \
	"while IFS= read -r a && [ $m -lt 12 ]; do l=\"$l|$a\"; m=$((m+1)); done < $P/$pid/fdinfo/$fd; echo \"epoll pid=$pid fd=$fd $l\"; done\n" \
	"n=0; for e in $pq; do n=$((n+1)); [ $n -le 4 ] || break; tid=${e%%:*}; r=${e#*:}; pid=${r%%:*}; r=${r#*:}; a0=${r%%:*}; a1=${r#*:}; " \
	"cnt=$((a1)); addr=$((a0)); [ $cnt -gt 0 ] && [ $cnt -le 64 ] && [ -r $P/$pid/mem ] || continue; " \
	"l=$($B/dd if=$P/$pid/mem bs=8 skip=$((addr/8)) count=$cnt 2>/dev/null | $B/od -An -tx4 -w8 | $B/awk '{ s = s \" \" $1 \"/\" $2 } END { print s }'); " \
	"echo \"ppoll tid=$tid pid=$pid n=$cnt fds=$l\"; done\n" \
	"if [ -n \"$kw\" ]; then $B/ss -xn 2>/dev/null | $B/head -n 40 | while IFS= read -r l; do echo \"ss $l\"; done; fi\n" \
	/* futex groups, resolved through the maps of their process */ \
	"if [ -n \"$fxq\" ]; then printf '%s\\n' $fxq | $B/sort | $B/uniq -c | $B/sort -rn | $B/head -n 8 | while read -r cnt k; do " \
	"pid=${k%%:*}; ad=${k#*:}; m=; [ -r $P/$pid/maps ] && m=$($B/awk -v a=\"$ad\" '" \
	"function pad(h) { sub(/^0x/, \"\", h); h=tolower(h); while (length(h) < 16) h=\"0\" h; return h } " \
	"BEGIN { a=pad(a) } { split($1, r, \"-\"); if (pad(r[1]) <= a && a < pad(r[2])) { print $2 \" \" $6; exit } }' < $P/$pid/maps); " \
	"echo \"futex n=$cnt pid=$pid addr=$ad map=$m\"; done; fi\n" \
	/* fd types and I/O of the six largest processes */ \
	"for p in $tops; do [ -d $P/$p/fd ] || continue; $B/ls -l $P/$p/fd 2>/dev/null | $B/awk -v pid=$p 'NR > 1 { t=\"other\"; " \
	"if ($0 ~ /socket:\\[/) t=\"socket\"; else if ($0 ~ /pipe:\\[/) t=\"pipe\"; else if ($0 ~ /eventpoll/) t=\"epoll\"; " \
	"else if ($0 ~ /eventfd|timerfd|signalfd|inotify/) t=\"evt\"; else if ($0 ~ /\\/dev\\/dri/) t=\"dri\"; " \
	"else if ($0 ~ /dmabuf|dma_buf|sync_file/) t=\"dmabuf\"; else if ($0 ~ /\\/dev\\/shm|memfd|\\/tmp\\//) t=\"shm\"; " \
	"else if ($0 ~ /-> \\//) t=\"file\"; c[t]++; n++ } END { s=\"\"; for (k in c) s=s \" \" k \"=\" c[k]; print \"fdtypes pid=\" pid \" total=\" n s }'; done\n" \
	"for p in $tops; do l=; if [ -r $P/$p/io ]; then while IFS=': ' read -r k v; do case $k in wchar|write_bytes|cancelled_write_bytes|syscw) l=\"$l $k=$v\";; esac; done < $P/$p/io; fi; " \
	"rd ss $P/$p/schedstat; echo \"io pid=$p$l sched=$ss\"; done\n" \
	/* sockets and file tables */ \
	"if [ -r $P/net/sockstat ]; then l=; while IFS= read -r a; do l=\"$l|$a\"; done < $P/net/sockstat; echo \"sockstat $l\"; fi\n" \
	"rd fn $P/sys/fs/file-nr; rd an $P/sys/fs/aio-nr; echo \"files file-nr=$fn aio-nr=$an\"\n" \
	"echo end\n"

#define GS_DEEP_SH GS_DEEP_HELPERS "{\n" GS_DEEP_BODY "} 2>&1 | " GS_BIN "/head -n 300 | " GS_BIN \
	"/awk -v id=\"$id\" '{ printf \"<6>ps5: deep id=%s %s\\n\", id, substr($0,1,225); fflush() }' >&3\n"

#endif
