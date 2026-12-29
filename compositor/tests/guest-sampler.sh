#!/bin/sh
# The guest scripts of src/guest_sampler.h run against a synthetic /proc and /sys, once per awk the guest could have (mawk, busybox awk; an
# implementation that is not installed is skipped, and at least one must run).  Covers: the periodic sampler (full /proc/stat, vmstat swap/oom/dirty,
# line length), the GPU stall snapshot (kwin_wayland / Xwayland / steam / game with every thread, D threads), the soft-renderer scan (a vanished file
# must not abort it, exit status in the summary) and stage G of the deep snapshot (line count, line length, /dev/kmsg framing).
#   CC=<compiler>  TMPDIR=<dir for the fixture tree>  GS_SH=<shell under test, default /bin/sh>
set -u
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
T=$(mktemp -d "${TMPDIR:-.}/guest-sampler.XXXXXX") || exit 2
[ -n "${GS_KEEP:-}" ] || trap 'rm -rf "$T"' EXIT   # GS_KEEP=1 leaves the fixture tree and every script output for inspection
SH=${GS_SH:-/bin/sh}
fail=0
ok() { printf 'ok   %s\n' "$1"; }
bad() { printf 'FAIL %s\n' "$1"; fail=$((fail + 1)); }
# check <name> <file> <fixed string> [absent]
has() { if grep -qF -- "$3" "$2"; then ok "$1"; else bad "$1: missing '$3'"; fi; }
hasnt() { if grep -qF -- "$3" "$2"; then bad "$1: unexpected '$3'"; else ok "$1"; fi; }

P=$T/proc S=$T/sys B=$T/bin K=$T/kmsg
mkdir -p "$P" "$S" "$B"
: > "$K"
${CC:-cc} -w "-DGS_PROC=\"$P\"" "-DGS_SYS=\"$S\"" "-DGS_BIN=\"$B\"" "-DGS_KMSG=\"$K\"" "-DGS_TMPFS_DIRS=\"$T/shm\"" "-DGS_ASSET_ROOT=\"$T/none\"" "$HERE/guest-sampler-dump.c" -o "$T/dump" || exit 2
for tool in readlink dd od sort uniq ls head timeout tr cat du find; do ln -s "$(command -v $tool)" "$B/$tool"; done

# ---- fixtures ----
w() { mkdir -p "$(dirname "$1")"; cat > "$1"; }
w $P/loadavg <<'E'
0.52 0.30 0.20 2/300 999
E
w $P/pressure/cpu <<'E'
some avg10=0.10 avg60=0.20 avg300=0.30 total=11
E
w $P/pressure/memory <<'E'
some avg10=2.00 avg60=1.00 avg300=0.50 total=22
full avg10=1.25 avg60=0.60 avg300=0.20 total=33
E
w $P/pressure/io <<'E'
some avg10=12.00 avg60=5.00 avg300=1.00 total=44
full avg10=3.00 avg60=1.00 avg300=0.10 total=55
E
w $P/stat <<'E'
cpu  1000 20 300 40000 50 0 7 0 0 0
cpu0 250 5 75 10000 12 0 2 0 0 0
cpu1 250 5 75 10000 13 0 1 0 0 0
cpu2 250 5 75 10000 12 0 2 0 0 0
cpu3 250 5 75 10000 13 0 2 0 0 0
intr 987654321 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30 31 32 33 34 35 36 37 38 39 40 41 42 43 44 45 46 47 48 49 50 51 52 53 54 55 56 57 58 59 60 61 62 63 64 65 66 67 68 69 70 71 72 73 74 75 76 77 78 79 80
ctxt 1234567
btime 1700000000
processes 4321
procs_running 3
procs_blocked 9
softirq 555555 1 2 3 4 5 6 7 8 9 10
E
w $P/lkl_projection <<'E'
fault_calls 10
sigbus_erange 0
pq_anon_w n=8 lock=1 flush=2 lookup=3 project=4
map2m_sent 1
E
w $P/lkl_shmem <<'E'
alloc_folio 0
E
w $P/meminfo <<'E'
MemTotal:       16000000 kB
MemFree:           31000 kB
MemAvailable:    1600000 kB
Dirty:              2048 kB
Writeback:             0 kB
AnonPages:        990000 kB
Slab:              75000 kB
SUnreclaim:        31000 kB
Zswap:              4096 kB
Zswapped:          12288 kB
Mlocked:          281000 kB
Active(anon):        500 kB
E
w $P/vmstat <<'E'
nr_free_pages 8000
nr_dirty 512
nr_writeback 3
nr_dirty_threshold 40000
nr_dirty_background_threshold 20000
nr_written 123456
nr_dirtied 123999
pswpin 11
pswpout 22
oom_kill 2
allocstall_normal 40
allocstall_movable 5
pgsteal_direct 900
pgscan_kswapd 1200
pgsteal_kswapd 1000
pgfault 5000
pgmajfault 46
thp_fault_alloc 8
pgmigrate_success 700
pgmigrate_fail 13
nr_unevictable 90000
nr_mlock 8
E
w $P/buddyinfo <<'E'
Node 0, zone   Normal  3 4 5 6 7 8 9 10 11 12 13
E
w $P/slabinfo <<'E'
slabinfo - version: 2.1
# name            <active_objs> <num_objs> <objsize> <objperslab>
kmalloc-64        1000   1000   64  64 : tunables 0 0 0 : slabdata 1 1 0
dentry            2000   2000  192  21 : tunables 0 0 0 : slabdata 1 1 0
E
w $P/fs/jbd2/vda-8/info <<'E'
123 transactions (123 requested), each up to 8192 blocks
average:
  0ms waiting for transaction
E

# a process: proc <pid> <comm> <state>   (its task 'pid' and extra threads are added by thread)
proc() {
	d=$P/$1; mkdir -p "$d/task" "$d/fd"
	printf '%s\n' "$2" > "$d/comm"
	printf 'Name:\t%s\nState:\t%s (x)\n' "$2" "$3" > "$d/status"
	: > "$d/wchan"; printf '0 0x0\n' > "$d/syscall"
	thread "$1" "$1" "$2" "$3"
}
thread() { # pid tid comm state
	t=$P/$1/task/$2; mkdir -p "$t"
	printf '%s\n' "$3" > "$t/comm"
	printf '%s (%s) %s 1 1 1 0 -1 4194304 0 0\n' "$2" "$3" "$4" > "$t/stat"
	printf 'ep_poll\n' > "$t/wchan"
	printf '7 0x0 0x0 0x0 0x0 0x0 0x0 0x7ffe0 0x1\n' > "$t/syscall"
}
proc 100 kwin_wayland S
thread 100 101 kwin_wayland D
thread 100 102 kwin-worker S
proc 200 bash S
proc 300 steam S
proc 400 Xwayland S
proc 500 GameWin64-Shipping S
w $P/100/task/101/stack <<'E'
[<0>] wait_for_completion+0x10/0x20
[<0>] virtio_gpu_fence_wait+0x5/0x9
[<0>] ret_from_fork+0x1/0x2
[<0>] one_more+0x1/0x2
[<0>] too_deep+0x1/0x2
E
cp $P/100/task/101/stack $P/100/stack
printf '[<0>] steam_wait+0x1/0x2\n' > $P/300/stack
# thread 101: write(1) to fd 5, which is a dri node; thread 102: ppoll(addr 0x10, n 2) on a pollfd array in /proc/100/mem; thread 100: futex on 0x1000
printf '1 0x5 0x0 0x10 0x0 0x0 0x0 0x7ffe0 0x1\n' > $P/100/task/101/syscall
printf '271 0x10 0x2 0x0 0x0 0x0 0x0 0x7ffe0 0x1\n' > $P/100/task/102/syscall
printf '202 0x1000 0x80 0x0 0x0 0x0 0x0 0x7ffe0 0x1\n' > $P/100/task/100/syscall
cp $P/100/task/101/syscall $P/100/syscall
ln -s /dev/dri/card0 $P/100/fd/5; ln -s 'socket:[77]' $P/100/fd/6; ln -s 'pipe:[78]' $P/100/fd/7; ln -s 'anon_inode:[eventpoll]' $P/100/fd/8
mkdir -p $P/100/fdinfo; printf 'pos:\t0\nflags:\t02\nmnt_id:\t5\n' > $P/100/fdinfo/5
w $P/100/maps <<'E'
00000000-00000800 r-xp 00000000 08:01 1 /usr/bin/kwin_wayland
00001000-00003000 rw-p 00000000 00:00 0 [heap]
E
# the "memory" of pid 100 (the ppoll array of thread 102 sits at 0x10): { int fd; short events; short revents } x 2: fd 5 events 1, fd 6 events 4
{ head -c 16 /dev/zero; printf '\005\000\000\000\001\000\000\000\006\000\000\000\004\000\000\000'; } > $P/100/mem
for p in 100 300 400 500; do mkdir -p $P/$p/fd $P/$p/fdinfo; done
for p in 300 400 500; do printf 'wchar: 1000\nwrite_bytes: 4096\ncancelled_write_bytes: 0\nsyscw: 7\n' > $P/$p/io; printf '1 2 3\n' > $P/$p/schedstat; done
printf 'wchar: 99\nwrite_bytes: 8192\ncancelled_write_bytes: 0\nsyscw: 3\n' > $P/100/io; printf '4 5 6\n' > $P/100/schedstat
w $P/net/sockstat <<'E'
sockets: used 55
TCP: inuse 3 orphan 0
E
mkdir -p $P/sys/fs; printf '1024\t0\t9000\n' > $P/sys/fs/file-nr; printf '17\n' > $P/sys/fs/aio-nr
w $P/diskstats <<'E'
 254  0 vda 100 0 800 50 200 0 1600 90 0 120 140
 254  1 vda1 99 0 790 49 199 0 1590 89 0 119 139
   7  0 loop0 1 0 2 0 0 0 0 0 0 0 0
E
w $S/block/vda/inflight <<'E'
       1        2
E
w $S/fs/cgroup/memory.pressure <<'E'
some avg10=0.00 avg60=0.00 avg300=0.00 total=1
full avg10=0.00 avg60=0.00 avg300=0.00 total=1
E
w $S/fs/cgroup/user.slice/memory.pressure <<'E'
some avg10=3.00 avg60=2.00 avg300=1.00 total=9
full avg10=1.00 avg60=1.00 avg300=1.00 total=8
E
w $S/fs/cgroup/user.slice/memory.events <<'E'
low 0
high 4
max 1
oom 0
oom_kill 0
E
w $S/kernel/debug/block/vda/hctx0/busy <<'E'
000000001: tag=1
E
w $S/kernel/debug/block/vda/hctx0/tags <<'E'
nr_tags=256
nr_reserved_tags=0
active_queues=0
E
w $S/kernel/debug/block/vda/rqos/wbt/enabled <<'E'
1
E
w $S/kernel/debug/bdi/254:0/stats <<'E'
BdiWriteback:            0 kB
BdiReclaimable:          8 kB
E
w $S/kernel/debug/dri/0/virtio-gpu-irq-fence <<'E'
current=5 last=3
E
w $S/kernel/debug/dma_buf/bufinfo <<'E'
size flags mode count exp_name ino name
00004096 00000002 00080007 00000001 vgem 00000001 -
E
# fake ps (procps' LWP listing) and ss: the guest's real ones are not what is under test
cat > $B/ps <<'E'
#!/bin/sh
# tid pid stat rss comm   /   or the plain "tid= stat=" form of the GPU stall script
case "$*" in
*pid=*) cat <<'R'
100 100 Ssl 90000 kwin_wayland
101 100 D 90000 kwin_wayland
102 100 S 90000 kwin-worker
300 300 S 400000 steam
400 400 S 50000 Xwayland
500 500 Sl 800000 GameWin64-Shipping
200 200 S 3000 bash
R
;;
*) printf '100 Ssl\n101 S\n102 S\n300 D\n400 S\n500 Sl\n200 S\n';;
esac
E
cat > $B/ss <<'E'
#!/bin/sh
printf 'Netid State Recv-Q Send-Q Local Peer\nu_str ESTAB 0 0 /run/wayland-0 12\nu_str ESTAB 4096 0 * 13\n'
E
chmod +x $B/ps $B/ss

run_for_awk() {
	impl=$1
	rm -f "$B/awk" "$B/mawk-wrap"
	case $impl in
	mawk) command -v mawk > /dev/null 2>&1 || { echo "skip $impl (not installed)"; return 1; }; ln -s "$(command -v mawk)" "$B/awk" ;;
	busybox) command -v busybox > /dev/null 2>&1 && busybox awk 'BEGIN { exit 0 }' > /dev/null 2>&1 || { echo "skip $impl (not installed)"; return 1; }
		ln -s "$(command -v busybox)" "$B/awk" ;;
	esac
	echo "== awk: $impl"
	O=$T/out-$impl; mkdir -p "$O"

	# ---- the periodic sampler ----
	"$T/dump" sample-files > "$O/files"
	"$T/dump" sample-awk > "$O/sample.awk"
	files=$(cat "$O/files")
	# shellcheck disable=SC2086
	"$B/awk" -f "$O/sample.awk" $files > "$O/sample.out" 2> "$O/sample.err"
	rc=$?
	[ $rc = 0 ] && ok "sample: awk exit 0" || bad "sample: awk exit $rc ($(head -c 200 "$O/sample.err"))"
	has "sample: cpu total ticks" "$O/sample.out" "cpu=1000,20,300,40000,50,0,7,0,0"
	has "sample: per-cpu ticks" "$O/sample.out" "cpu3=250,75,10000"
	has "sample: procs_blocked" "$O/sample.out" "procs_blocked=9"
	has "sample: procs_running" "$O/sample.out" "procs_running=3"
	has "sample: ctxt" "$O/sample.out" "ctxt=1234567"
	has "sample: intr total only" "$O/sample.out" "intr=987654321"
	hasnt "sample: no per-irq intr list" "$O/sample.out" "intr=987654321=1"
	has "sample: pswpin" "$O/sample.out" "pswpin=11"
	has "sample: pswpout" "$O/sample.out" "pswpout=22"
	has "sample: oom_kill" "$O/sample.out" "oom_kill=2"
	has "sample: pages migrated" "$O/sample.out" "pgmigrate_success=700"
	has "sample: pages that would not migrate" "$O/sample.out" "pgmigrate_fail=13"
	has "sample: unevictable pages" "$O/sample.out" "nr_unevictable=90000"
	has "sample: dirty threshold" "$O/sample.out" "nr_dirty_threshold=40000"
	has "sample: dirty background threshold" "$O/sample.out" "nr_dirty_background_threshold=20000"
	has "sample: nr_written" "$O/sample.out" "nr_written=123456"
	has "sample: nr_dirtied" "$O/sample.out" "nr_dirtied=123999"
	has "sample: allocstall" "$O/sample.out" "allocstall_normal=40"
	has "sample: Dirty from meminfo" "$O/sample.out" "Dirty=2048k"
	has "sample: Zswap from meminfo" "$O/sample.out" "Zswap=4096k"
	has "sample: Zswapped from meminfo" "$O/sample.out" "Zswapped=12288k"
	has "sample: Mlocked from meminfo" "$O/sample.out" "Mlocked=281000k"
	has "sample: Active(anon) from meminfo" "$O/sample.out" "Active(anon)=500k"
	has "sample: slab ranking" "$O/sample.out" "dentry="
	has "sample: jbd2" "$O/sample.out" "guest-sample $P/fs/jbd2/vda-8/info"
	hasnt "sample: stat not truncated" "$O/sample.out" "[truncated]"
	# the label and file name are not part of the sampler's 180-byte budget: the text after them is at most 181 bytes, the whole line stays under the relay's 268
	long=$(awk '{ if (length($0) - length($2) - 14 > 200) print }' "$O/sample.out" | wc -l)
	[ "$long" = 0 ] && ok "sample: every line's payload at most 200 bytes" || bad "sample: $long lines over 200 bytes"

	# ---- the GPU stall snapshot ----
	"$T/dump" gpu-stall > "$O/gpu.sh"
	"$SH" "$O/gpu.sh" > "$O/gpu.out" 2> "$O/gpu.err"
	has "gpu-stall: kwin_wayland matched" "$O/gpu.out" "guest-gpu-stall pid=100 comm=kwin_wayland state=S"
	has "gpu-stall: Xwayland matched" "$O/gpu.out" "guest-gpu-stall pid=400 comm=Xwayland"
	has "gpu-stall: steam matched" "$O/gpu.out" "guest-gpu-stall pid=300 comm=steam"
	has "gpu-stall: game matched" "$O/gpu.out" "guest-gpu-stall pid=500 comm=GameWin64-Shipping"
	hasnt "gpu-stall: bash not matched" "$O/gpu.out" "pid=200 "
	has "gpu-stall: every thread of kwin_wayland" "$O/gpu.out" "guest-gpu-stall thread pid=100 tid=102 comm=kwin-worker state=S"
	has "gpu-stall: D thread of kwin_wayland" "$O/gpu.out" "guest-gpu-stall thread pid=100 tid=101 comm=kwin_wayland state=D"
	has "gpu-stall: summary" "$O/gpu.out" "guest-gpu-stall summary matched=4 threads=2"
	has "gpu-stall: system D thread listed" "$O/gpu.out" "guest-gpu-stall blocked tid=300 comm=steam"
	has "gpu-stall: stack of the D thread" "$O/gpu.out" "guest-gpu-stall blocked-stack [<0>] steam_wait+0x1/0x2"
	has "gpu-stall: empty wchan reads unavailable" "$O/gpu.out" "wchan=unavailable"

	# ---- the soft-renderer scan ----
	mkdir -p $P/600; printf 'x\n' > $P/600/comm
	for pid in 610 620 630; do mkdir -p $P/$pid/task/$pid $P/$pid/fd; printf 'app%s\n' $pid > $P/$pid/comm; done
	printf '7f00-7f01 r-xp 0 0:0 0 /usr/lib/dri/swrast_dri.so\n' > $P/610/maps; printf 'llvmpipe-0\n' > $P/610/task/610/comm
	printf '7f00-7f01 r-xp 0 0:0 0 /usr/lib/dri/swrast_dri.so\n' > $P/620/maps; printf 'app620\n' > $P/620/task/620/comm
	ln -sf /dev/dri/renderD128 $P/620/fd/3
	printf '7f00-7f01 r-xp 0 0:0 0 /usr/lib/libc.so.6\n' > $P/630/maps; printf 'app630\n' > $P/630/task/630/comm
	ln -sf /nonexistent/maps $P/600/maps     # a maps file that is gone by the time it would be read
	"$T/dump" soft-render > "$O/soft.sh"
	# 40 open files in a program without the GPU: they must not cost a process each
	for n in $(seq 10 49); do ln -sf /dev/null $P/610/fd/$n; done
	: > "$O/starts"
	for tool in readlink ls; do
		rm "$B/$tool"; printf '#!/bin/sh\necho >> "%s"\nexec "%s" "$@"\n' "$O/starts" "$(command -v $tool)" > "$B/$tool"; chmod +x "$B/$tool"
	done
	"$SH" "$O/soft.sh" > "$O/soft.out" 2> "$O/soft.err"
	for tool in readlink ls; do ln -sf "$(command -v $tool)" "$B/$tool"; done
	echo "starts $(wc -l < "$O/starts" | awk '{ print ($1 <= 4 ? "few" : $1) }')" >> "$O/soft.out"
	has "soft-render: one process for a program's open files, not one each" "$O/soft.out" "starts few"
	has "soft-render: llvmpipe thread selected" "$O/soft.out" "guest-soft-render pid=610 comm=app610 llvmpipe=1 lavapipe=0 swrast=1 kms_swrast=0 lvp=0 hardware_fd=0 selected=1"
	has "soft-render: swrast with a hardware fd is not selected" "$O/soft.out" "pid=620 comm=app620 llvmpipe=0 lavapipe=0 swrast=1 kms_swrast=0 lvp=0 hardware_fd=1 selected=0"
	hasnt "soft-render: clean process not listed" "$O/soft.out" "pid=630"
	has "soft-render: scanned processes (kwin, 610, 620, 630; the dangling maps of 600 is skipped), exit status 0" "$O/soft.out" "guest-soft-render summary scanned=4 mapped_only=1 offenders=1 awk_rc=0"
	# the race itself: without the readable guard the vanished path reaches awk, which must skip it (mawk aborts on a missing operand)
	sed 's/\[ -r \\"\$f\\" \] && //; s/\[ -r "\$f" \] && //' "$O/soft.sh" > "$O/soft-noguard.sh"
	"$SH" "$O/soft-noguard.sh" > "$O/soft2.out" 2> "$O/soft2.err"
	has "soft-render: a vanished file is skipped by the awk itself" "$O/soft2.out" "awk_rc=0"
	has "soft-render: scan still finds the offender" "$O/soft2.out" "guest-soft-render pid=610"

	# ---- the per-process memory scan ----
	pm() { mkdir -p "$P/$1"; printf 'Name:\t%s\nVmRSS:\t%s kB\nRssAnon:\t%s kB\nRssFile:\t%s kB\nRssShmem:\t%s kB\nVmSwap:\t%s kB\n' "$2" "$3" "$4" "$5" "$6" "$7" > "$P/$1/status"; }
	pm 700 bl4 2000000 1500000 100000 400000 3000000
	pm 701 bl4 600000 500000 100000 0 100000
	pm 702 steamwebhelper 900000 800000 50000 50000 50000
	mkdir -p $P/703; printf 'Name:\tkworker/0:1\nState:\tI (idle)\n' > $P/703/status      # a kernel thread has no Vm lines: not counted
	pm 704 "Proton wine" 100 80 10 10 0
	pm 705 idle 0 0 0 0 7000                                                          # everything swapped out: still counted
	mkdir -p $P/706; ln -sf /nonexistent/status $P/706/status                         # gone by the time it would be read
	printf 'rchar: 6442450944\nwchar: 1073741824\nread_bytes: 3221225472\nwrite_bytes: 536870912\n' > $P/702/io   # 3 GiB read through the block layer, 6 GiB passed through read(); 512 MiB written to the block layer, 1 GiB passed through write()
	printf 'rchar: 1126400\nwchar: 1126400\nread_bytes: 1073741824\nwrite_bytes: 2147483648\n' > $P/700/io
	printf 'rchar: 10240000\nwchar: 10240000\nread_bytes: 10240000\nwrite_bytes: 10240000\n' > $P/701/io     # under the 20 MiB listing threshold, still in the totals
	"$T/dump" procmem > "$O/procmem.sh"
	"$SH" "$O/procmem.sh" > "$O/procmem.out" 2> "$O/procmem.err"
	has "procmem: guest-wide totals" "$O/procmem.out" "guest-procmem total procs=5 rss=3500100k anon=2800080k file=250010k shmem=450010k swap=3157000k"
	has "procmem: the process with the most anon+swap first" "$O/procmem.out" "guest-procmem proc pid=700 comm=bl4 anon=1500000k shmem=400000k file=100000k swap=3000000k"
	has "procmem: ranked by anon+swap, not by rss" "$O/procmem.out" "guest-procmem proc pid=702 comm=steamwebhelper anon=800000k shmem=50000k file=50000k swap=50000k"
	has "procmem: a fully swapped process is listed" "$O/procmem.out" "guest-procmem proc pid=705 comm=idle anon=0k shmem=0k file=0k swap=7000k"
	has "procmem: a name with a space is one word" "$O/procmem.out" "comm=Proton_wine"
	hasnt "procmem: kernel thread not listed" "$O/procmem.out" "pid=703"
	has "procmem: same-name processes summed" "$O/procmem.out" "guest-procmem group comm=bl4 n=2 anon=2000000k shmem=400000k swap=3100000k"
	has "procmem io: guest-wide read_bytes of the processes alive" "$O/procmem.out" "guest-procmem io total_read=4204304k"
	has "procmem io: the biggest reader first, with its rchar" "$O/procmem.out" "guest-procmem io pid=702 comm=steamwebhelper read=3145728k rchar=6291456k"
	has "procmem io: the second reader" "$O/procmem.out" "guest-procmem io pid=700 comm=bl4 read=1048576k rchar=1100k"
	hasnt "procmem io: a reader under 20 MiB is not listed" "$O/procmem.out" "io pid=701"
	has "procmem io: guest-wide write_bytes of the processes alive" "$O/procmem.out" "guest-procmem io total_write=2631440k"
	has "procmem io: the biggest writer first, with its wchar" "$O/procmem.out" "guest-procmem iow pid=700 comm=bl4 write=2097152k wchar=1100k"
	has "procmem io: the second writer" "$O/procmem.out" "guest-procmem iow pid=702 comm=steamwebhelper write=524288k wchar=1048576k"
	hasnt "procmem io: a writer under 20 MiB is not listed" "$O/procmem.out" "iow pid=701"
	longest=$(awk '{ if (length($0) > m) m = length($0) } END { print m + 0 }' "$O/procmem.out")
	[ "$longest" -le 200 ] && ok "procmem: longest line $longest bytes" || bad "procmem: line of $longest bytes"
	sed 's/\[ -r \\"\$f\\" \] && //; s/\[ -r "\$f" \] && //' "$O/procmem.sh" > "$O/procmem-noguard.sh"
	"$SH" "$O/procmem-noguard.sh" > "$O/procmem2.out" 2> "$O/procmem2.err"
	has "procmem: a vanished status file is skipped by the awk itself" "$O/procmem2.out" "guest-procmem total procs=5"

	# ---- the memory-class scan ----
	for pid in 700 701 702; do printf 'bl4\n' > $P/$pid/comm; done
	printf 'helper702\n' > $P/702/comm   # not a name the GPU-stall script selects (the fixture tree is shared between the awk implementations)
	w $P/700/smaps_rollup <<'E'
00400000-7ffff000 ---p 00000000 00:00 0                                  [rollup]
Rss:             2000000 kB
Pss:             1900000 kB
Pss_Anon:        1500000 kB
Pss_File:         300000 kB
Pss_Shmem:        100000 kB
Swap:            3000000 kB
E
	w $P/701/smaps_rollup <<'E'
Rss:              600000 kB
Pss:              590000 kB
Pss_Anon:         500000 kB
Pss_File:          90000 kB
Pss_Shmem:             0 kB
Swap:             100000 kB
E
	# pid 702 has no smaps_rollup (a kernel without it, or the process just exited): skipped
	w $P/700/smaps <<'E'
00400000-00401000 r-xp 00000000 08:01 1                                  /games/bl4/Borderlands4.exe
Size:               1000 kB
Rss:                 800 kB
Anonymous:             0 kB
Swap:                  0 kB
VmFlags: rd ex mr mw me
10000000-20000000 rw-p 00000000 00:00 0
Size:             262144 kB
Rss:              100000 kB
Anonymous:        100000 kB
Swap:             150000 kB
30000000-38000000 rw-p 00000000 00:00 0
Size:             131072 kB
Rss:               50000 kB
Anonymous:         50000 kB
Swap:              20000 kB
50000000-50001000 rw-p 00000000 00:00 0                                  [heap]
Size:               1000 kB
Rss:                 900 kB
Anonymous:           900 kB
Swap:                100 kB
7ffe0000-7ffe2000 rw-p 00000000 00:00 0                                  [stack]
Size:               8192 kB
Rss:                 100 kB
Anonymous:           100 kB
Swap:                  0 kB
60000000-64000000 rw-s 00000000 00:05 9                                  /dev/dri/renderD128
Size:              65536 kB
Rss:               65536 kB
Anonymous:             0 kB
Swap:                  0 kB
65000000-66000000 rw-s 00000000 00:01 7                                  /memfd:vk-staging (deleted)
Size:              32768 kB
Rss:               20000 kB
Anonymous:             0 kB
Swap:               5000 kB
70000000-78000000 r--s 00000000 08:01 3                                  /games/My Game/Content/Paks/pakchunk0.pak
Size:             500000 kB
Rss:              300000 kB
Anonymous:             0 kB
Swap:                  0 kB
7f000000-7f001000 r-xp 00000000 08:01 4                                  /usr/lib/x86_64-linux-gnu/libc.so.6
Size:               2000 kB
Rss:                1500 kB
Anonymous:             0 kB
Swap:                  0 kB
7f100000-7f101000 r--p 00000000 08:01 5                                  /home/u/.cache/mesa_shader_cache_db/mesa_cache.idx
Size:               4096 kB
Rss:                4000 kB
Anonymous:             0 kB
Swap:                  0 kB
7f200000-7f201000 r--p 00000000 08:01 6                                  /etc/passwd
Size:                  4 kB
Rss:                   4 kB
Anonymous:             0 kB
Swap:                  0 kB
7f300000-7f301000 r-xp 00000000 08:01 8                                  /games/bl4/wine/ntdll.dll
Size:                 40 kB
Rss:                  30 kB
Anonymous:             0 kB
Swap:                  0 kB
7fff0000-7fff2000 r-xp 00000000 00:00 0                                  [vdso]
Size:                  8 kB
Rss:                   2 kB
Anonymous:             0 kB
Swap:                  0 kB
E
	w $S/kernel/debug/zswap/pool_total_size <<'E'
268435456
E
	printf '1048576\n' > $S/kernel/debug/zswap/stored_pages; printf '0\n' > $S/kernel/debug/zswap/written_back_pages; printf '3\n' > $S/kernel/debug/zswap/pool_limit_hit
	mkdir -p $S/module/zswap/parameters; printf 'Y\n' > $S/module/zswap/parameters/enabled; printf '20\n' > $S/module/zswap/parameters/max_pool_percent
	printf 'zstd\n' > $S/module/zswap/parameters/compressor; printf 'zsmalloc\n' > $S/module/zswap/parameters/zpool
	cat >> $S/kernel/debug/dma_buf/bufinfo <<'E'
33177600        00000002        00080007        00000006        virtio_gpu        00000316        <none>
	Attached Devices:
Total 0 devices attached

33177600        00000002        00080007        00000006        virtio_gpu        00000315        <none>
4096            00000002        00080007        00000001        udmabuf        00000317        <none>
E
	mkdir -p "$T/shm"; head -c 2097152 /dev/zero > "$T/shm/big pool"; head -c 4096 /dev/zero > "$T/shm/small"
	w "$T/none/steamapps/compatdata/1/pfx/OakGame.log" <<'E'
[2026.12.19-09.30.45:123][  0]LogAudio: Display: audio thread started
[2026.12.19-09.30.46:001][  0]LogRHI: Dedicated video memory: 6144 MB
[2026.12.19-09.30.46:002][  0]LogConfig: Set CVar [[r.Streaming.PoolSize:3072]]
E
	"$T/dump" memclass > "$O/memclass.sh"
	"$SH" "$O/memclass.sh" > "$O/memclass.out" 2> "$O/memclass.err"
	has "memclass: the rollup of the biggest process" "$O/memclass.out" "guest-memclass rollup pid=700 comm=bl4 rss=2000000k pss=1900000k anon=1500000k file=300000k shmem=100000k swap=3000000k"
	has "memclass: the third-ranked process's rollup" "$O/memclass.out" "guest-memclass rollup pid=701 comm=bl4 rss=600000k pss=590000k anon=500000k file=90000k shmem=0k swap=100000k"
	hasnt "memclass: a process without smaps_rollup is skipped" "$O/memclass.out" "pid=702"
	has "memclass: anonymous mappings are one class" "$O/memclass.out" "pid=700 comm=bl4 class=anon vmas=2 size=393216k rss=150000k anon=150000k swap=170000k"
	has "memclass: a path with a space is one path (assets)" "$O/memclass.out" "class=assets vmas=1 size=500000k rss=300000k anon=0k swap=0k"
	has "memclass: the virtio-gpu / DRM device" "$O/memclass.out" "class=dri vmas=1 size=65536k rss=65536k anon=0k swap=0k"
	has "memclass: memfd (deleted) is shared memory" "$O/memclass.out" "class=shm vmas=1 size=32768k rss=20000k anon=0k swap=5000k"
	has "memclass: a cache file" "$O/memclass.out" "class=cache vmas=1 size=4096k rss=4000k anon=0k swap=0k"
	has "memclass: a library" "$O/memclass.out" "class=lib vmas=1 size=2000k rss=1500k anon=0k swap=0k"
	has "memclass: the heap" "$O/memclass.out" "class=heap vmas=1 size=1000k rss=900k anon=900k swap=100k"
	has "memclass: a Windows image" "$O/memclass.out" "class=pe vmas=2 size=1040k rss=830k anon=0k swap=0k"
	has "memclass: the stack" "$O/memclass.out" "class=stack vmas=1 size=8192k rss=100k anon=100k swap=0k"
	hasnt "memclass: only the ten biggest classes (the smallest, special, is cut)" "$O/memclass.out" "class=special"
	first=$(grep 'class=' "$O/memclass.out" | head -1)
	case "$first" in *class=anon*) ok "memclass: ranked by rss+swap (anon 320000 before assets 300000)";; *) bad "memclass: ranking: '$first'";; esac
	has "memclass: zswap counters (one that is not there reads na)" "$O/memclass.out" "guest-memclass zswap-counters pool_total_size=268435456 stored_pages=1048576 written_back_pages=0 pool_limit_hit=3 reject_compress_poor=na reject_alloc_fail=na"
	has "memclass: zswap parameters" "$O/memclass.out" "guest-memclass zswap-params enabled=Y max_pool_percent=20 compressor=zstd zpool=zsmalloc"
	has "memclass: dma-bufs summed by exporter" "$O/memclass.out" "guest-memclass dmabuf exporter=virtio_gpu n=2 total=64800k"
	has "memclass: another exporter is its own line" "$O/memclass.out" "guest-memclass dmabuf exporter=udmabuf n=1 total=4k"
	has "memclass: the biggest tmpfs file" "$O/memclass.out" "guest-memclass tmpfs-top 2048k $T/shm/big pool"
	# 2052k, and on a disk file system the directory's own block
	has "memclass: its directory total" "$O/memclass.out" "guest-memclass tmpfs-top $((2052 + $(du -Sk --exclude='*pool' --exclude=small "$T/shm" | cut -f1)))k $T/shm"
	hasnt "memclass: a host without fincore prints no assets line" "$O/memclass.out" "assets-cache"
	has "memclass: the RHI memory line of the game's log" "$O/memclass.out" "guest-memclass uelog LogRHI: Dedicated video memory: 6144 MB"
	has "memclass: the streaming pool setting" "$O/memclass.out" "guest-memclass uelog LogConfig: Set CVar [[r.Streaming.PoolSize:3072]]"
	hasnt "memclass: an unrelated line is not copied" "$O/memclass.out" "LogAudio"
	longest=$(awk '{ if (length($0) > m) m = length($0) } END { print m + 0 }' "$O/memclass.out")
	[ "$longest" -le 200 ] && ok "memclass: longest line $longest bytes" || bad "memclass: line of $longest bytes"
	sed 's/\[ -r \\"\$f\\" \] && //; s/\[ -r "\$f" \] && //' "$O/memclass.sh" > "$O/memclass-noguard.sh"
	"$SH" "$O/memclass-noguard.sh" > "$O/memclass2.out" 2> "$O/memclass2.err"
	has "memclass: a vanished status file is skipped by the awk itself" "$O/memclass2.out" "guest-memclass rollup pid=700"
	rm -f $P/700/smaps $P/700/smaps_rollup $S/kernel/debug/zswap/pool_total_size
	"$SH" "$O/memclass.sh" > "$O/memclass3.out" 2> "$O/memclass3.err"
	has "memclass: no smaps and no zswap debugfs counter: the zswap line says na for it" "$O/memclass3.out" "guest-memclass zswap-counters pool_total_size=na stored_pages=1048576"

	# ---- stage G of the deep snapshot ----
	: > "$K"
	"$T/dump" deep > "$O/deep.sh"
	"$SH" "$O/deep.sh" > "$O/deep.out" 2> "$O/deep.err"
	lines=$(wc -l < "$K")
	[ "$lines" -gt 20 ] && [ "$lines" -le 300 ] && ok "deep: $lines lines (at most 300)" || bad "deep: $lines lines"
	long=$(awk 'length($0) > 240' "$K" | wc -l)
	[ "$long" = 0 ] && ok "deep: every line at most 240 bytes" || bad "deep: $long lines over 240 bytes"
	bare=$(grep -vc '^<6>ps5: deep id=7 ' "$K")
	[ "$bare" = 0 ] && ok "deep: every line framed <6>ps5: deep id=7" || bad "deep: $bare unframed lines"
	[ ! -s "$O/deep.out" ] && ok "deep: nothing on stdout when /dev/kmsg is writable" || bad "deep: stdout not empty"
	has "deep: begin" "$K" "ps5: deep id=7 begin why=test"
	has "deep: meminfo" "$K" "meminfo MemFree=31000"
	has "deep: vmstat swap/oom/dirty" "$K" "pswpout=22"
	has "deep: psi memory" "$K" "psi memory some avg10=2.00"
	has "deep: cgroup psi and events" "$K" "cg /user.slice some avg10=3.00"
	has "deep: blk inflight" "$K" "blk vda inflight=1/2"
	has "deep: diskstats whole disk only" "$K" "disk vda 100 0 800"
	hasnt "deep: no partition or loop in diskstats" "$K" "disk vda1"
	has "deep: hctx busy" "$K" "hctx vda/hctx0/busy"
	has "deep: wbt" "$K" "wbt vda/rqos/wbt/enabled"
	has "deep: bdi stats" "$K" "bdi 254:0/stats"
	has "deep: dri irq fence" "$K" "dri 0/virtio-gpu-irq-fence"
	has "deep: dma-buf" "$K" "dmabuf size flags mode"
	has "deep: top process" "$K" "top pid=500"
	has "deep: D thread" "$K" "thr tid=101 pid=100 k=d comm=kwin_wayland st=D"
	has "deep: stack of the D thread" "$K" "stk tid=101 [<0>] wait_for_completion"
	hasnt "deep: stack cut at four frames" "$K" "too_deep"
	has "deep: write(1) arg0 resolved to a path" "$K" "fd pid=100 fd=5 -> /dev/dri/card0"
	has "deep: fdinfo flags" "$K" "flags=02"
	has "deep: ppoll array read through /proc/pid/mem" "$K" "ppoll tid=102 pid=100 n=2 fds= 00000005/00000001 00000006/00000004"
	has "deep: ss" "$K" "ss u_str ESTAB 4096"
	has "deep: futex group resolved by maps" "$K" "futex n=1 pid=100 addr=0x1000 map=rw-p [heap]"
	has "deep: fd types" "$K" "fdtypes pid=100 total=4"
	has "deep: io of the top processes" "$K" "io pid=300 wchar=1000 write_bytes=4096"
	has "deep: sockstat" "$K" "sockstat |sockets: used 55"
	has "deep: file tables" "$K" "files file-nr=1024"
	has "deep: end" "$K" " end"
	# unwritable /dev/kmsg: the same lines on stdout
	"$SH" -c "$(sed 's|if \[ -w [^ ]* \]; then exec 3>[^ ]*; else|if false; then :; else|' "$O/deep.sh")" > "$O/deep-stdout.out" 2>/dev/null
	has "deep: falls back to stdout" "$O/deep-stdout.out" "ps5: deep id=7 begin why=test"
	return 0
}

ran=0
for impl in mawk busybox; do
	run_for_awk $impl && ran=$((ran + 1))
done
[ "$ran" -ge 1 ] || { echo "FAIL: no awk implementation available"; exit 1; }
[ "$fail" = 0 ] && { echo "guest-sampler: all checks passed ($ran awk implementation(s))"; exit 0; }
echo "guest-sampler: $fail failure(s)"
exit 1
