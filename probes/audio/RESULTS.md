# Audio console probes — firmware10.60

**Current implementation (2026-10-19):** PulseAudio now runs as threads inside
the foreground compositor with a direct sceAudioOut sink. The standalone daemon,
SHM audio ring, consumer and autostart described in the historical results below
have been removed. Those measurements and crash observations are preserved as
history, not evidence for the new implementation. Current build/host evidence
and the separately authorized console checklist are in
[`../../deps/pulseaudio/README.md`](../../deps/pulseaudio/README.md).

Date:2026-10-17. Context: separate elfldr payloads unless explicitly stated.
Raw logs/process snapshots/runner status JSON are under
`build/ps5/evidence/audio/`. Each ordinary probe has a50/55s alarm,
logs `EXIT <code>` and has `ps5ctl ps` snapshots before and after.
Keepalive pid105 (`payload.elf`) was started before testing and is not killed.

## Run

Build only in the pinned container:

```sh
env/run make -C probes/audio
python3 probes/audio/run.py p1
# Continue p2,p3,p4,p5,p6,p7,p8 in order, with the console baton.
```

`run.py` records deployment/log return codes and the payload's final `EXIT`.
P5/P6 run independent helper payloads, never fork/spawn inside a foreground
app. P7 runs host `nc -z -v -w5 192.168.3.211 4713` after starting the listener.
P8 stages embedded ELF DSOs under `/data/ps5wl`, not the tiny `/system_tmp`.
The helper and socket/SHM/module names are exclusive to these probes.

The optional foreground P1 diagnostic is `python3 probes/audio/run.py p1-app`.
It uses `launcher/test.sh --diagnostic-elf`; its body exits through
`sceSystemServiceLoadExec("exit", NULL)`, never `_exit` or fork.
Do not overlap any AudioOut probes. Coordinate foreground-app launch ownership.

## A.1 placement decision

**Do not select the background sink yet: the user heard nothing from the
background payload despite API success.** The working placement is therefore
the plan's compositor-thread/SHM-ring fallback, pending a positive foreground
audibility test. A background payload with the compositor foreground and the
foreground user still needs its distinct listening test; if that genuinely
reaches the speakers, the decision can be revised on that evidence.

Never equate a positive Output return with sound at the speakers. Initial
human listening request: `local://need-user.md`; the coordinator relayed the
negative listening result before requesting T1–T3 below.

## P1 — background AudioOut

Verdict: **API PASS; background speaker output FAIL (user heard nothing).**
`20261017T153148-p1.log`; deployment0, log pull0, payload `EXIT 0`.

```text
P1 foreground=0 pid=106 uid=1 euid=0
sceAudioOutInit rc=0
user initialize=0 initial_rc=0x80940004 initial=0xffffffff
open user=0xff grain=256 rate=48000 format=1 rc=536870912 hex=0x20000000
volume rc=0
#1kHz:1s beep,2s gap,1s beep,2s gap,1s beep,3s gap
tone END calls=1878 errors=0 elapsed=10.003543
close rc=0
EXIT 0
```

InitialUser failed, so no fabricated user-id result is recorded. User0xff
works at the API level. The system still has its normal shell/audio daemons;
"no foreground" here means no homebrew BigApp, not no system UI.

The coordinator then requested continuous listening: at
**2026-10-17T15:35:21-06:00**, started receipt-owned
`ps5wl-audio-tone-repeat.elf`, pid111 (`payload.elf`), log9620. It repeated the
same10s pattern with an1800s watchdog. After the user reported no sound, the
coordinator requested its immediate kill: normal `ps5ctl kill111` refused the
generic process name, then `ps5ctl kill111 --force` returned
`{"ok":true,"message":"Killed"}` and the log stream closed. The immediate
after-kill snapshot still listed111; the later P5/P6 snapshots show it absent.
Keepalive105 remained running. Evidence: `repeat.deploy.log`, `repeat.log`,
`repeat.kill.log`, `repeat.stop-after.log`, `20261017T153804-p6.after.log`.
SIGKILL is the explicit requested exception to natural `EXIT` reporting:
SIGKILL cannot emit an exit line.

### T1–T3 differentiated listening window

All three payloads built successfully using `env/run make -C probes/audio
listening`. T1: foreground diagnostic,20s,440Hz,two0.5s beeps per5s cycle,
LoadExec exit. T2: background with a bounded compositor foreground,20s,1kHz,
four0.25s beeps per5s cycle,user0xff. T3: same compositor context,20s,steady
660Hz,using ForegroundUser (InitialUser only if that call fails).
Initialize and both getter return codes/ids are logged.

The requested repeated T1→T2→T3 window is implemented in `listen.py`, with a
20min hard cap, health snapshots, bounded diagnostics, client teardown before
the60s compositor timer, and `loop.log` start/end timestamps. Creating
`build/ps5/evidence/audio/stop-loop` stops it between bounded tests.

**No completed T1–T3 body run has been observed.** The first T1 attempt on
2026-10-17 at15:39:13-06:00 failed during the diagnostic driver's build:

```text
launcher/vendor/elfldr.c:621: return __syscall(0x23b, budget);
error: PS5 syscall numbers532 and above are firmware-private
deps/ps5/shim/include/sys/syscall.h:12: diagnose_if(number >=532,...)
```

Evidence: `listen-01-t1.log`, `loop.log`. This was the other session's in-flight
overlay, not an audio failure. No shared files were edited to suppress it.
After the coordinator cleaned it up and authorized builds, all T1–T3 payloads
were rebuilt and the diagnostic driver rebuilt successfully (two existing
signedness warnings only).

### Authorized listening attempt —2026-10-19

The coordinator confirmed the user was listening and explicitly assigned the
console baton. Preflight `ps5ctl ps` succeeded with production PulseAudio168,
installer183 and keepalive105 resident, and no foreground homebrew app.
Those three resident processes were left untouched.

The loop recorded `START T1 foreground20s 440Hz2beeps` at
**2026-10-19T06:33:46.714254-06:00**. The diagnostic driver rebuilt and
uploaded successfully. No T1 body logger became reachable; the launcher
failed with body log status1 and driver log status124. Last console log lines:

```text
[157699700 ms] ps5wl-launch-diag: isolated driver pid=196 auth_rc=0 bytes=169032
[157699701 ms] ps5wl-launch-diag: sceUserServiceInitialize rc=0x0
Diagnostic failed: body log status=1 driver log status=124; review results and obtain coordinator cleanup.
```

The loop stopped on this first unexpected result; **T2 and T3 were not
started**. The required subsequent `tools/ps5ctl ps` failed with exit1:

```text
ps5ctl: [Errno 111] Connection refused
```

**All console actions stopped immediately**, Main was notified, and the baton
was returned to Main. No child pid, successful body output, natural `EXIT`,
or foreground-app disappearance was observed; do not infer that the tone
played or that the diagnostic exited safely. Console unreachability is
observed; its cause is not established.

Evidence: `listen-20261019T063346-01.before.log`,
`listen-20261019T063346-01-t1.log`,
`listen-20261019T063346-01.after-error.log`, and `loop.log`. Further console
work requires coordinator/user recovery and a new explicit authorization.

### Offline background-only B1/B2/B3 variants —2026-10-19

**At preparation: BUILT, NOT RUN.** Main prohibited console actions during
preparation. The later authorized runs and failures are recorded below.

`env/run make -C probes/audio background` succeeded with no compiler warnings.
`background.c` builds two plain payloads, with no foreground application,
hbldr, VideoOut, focus, attachment, budget, or child-process API calls:

| Test | Payload | Port type / user | Distinct 5-second pattern | Log / graceful stop TCP |
|---|---|---|---|---|
|B1|`ps5wl-audio-b1.elf`|BGM1 /`0xff`|440Hz; two500ms beeps, starting at0s and1s|9643 /9644|
|B2|**SKIP**, no payload|MAIN after verified focus/attachment ABI|Not run or guessed|None|
|B3|`ps5wl-audio-b3.elf`|AUX127 /`0xff`|880Hz; three250ms beeps, starting at0s,0.5s,1s|9645 /9646|

Both variants use48kHz S16 stereo, grain256,20-second playback, then close
AudioOut and emit `EXIT 0`; failures emit `EXIT 1`. A35-second process alarm
emits `EXIT 124` if an API blocks. Every AudioOut return is logged; consecutive
Output returns are packed16 per record to avoid the earlier logger overflow.

BGM1 and AUX127 come from
[shadPS4@d615b3887ba29025a59242e1a26f5b68bb176158 `audioout.h`](https://github.com/shadps4-emu/shadPS4/blob/d615b3887ba29025a59242e1a26f5b68bb176158/src/core/libraries/audio/audioout.h#L47-L55).
These are PS4 public enum evidence, **not proof of PS5 routing or audibility**.
The normal Open/Output/SetVolume signatures remain the previously cited
SDL/prospero implementations. B2 is intentionally skipped because no verified
argument/return prototypes were found:

- [OpenOrbis@0a1aaf9dd4a92695538bdeb09fb056d06dd11725 `AudioOut.h`](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain/blob/0a1aaf9dd4a92695538bdeb09fb056d06dd11725/include/orbis/AudioOut.h#L40-L54)
  places both APIs under “needs reversing,” declares unspecified arguments,
  and gives neither a useful return type nor call contract.
- [shadPS4@d615b3887ba29025a59242e1a26f5b68bb176158 `audioout.cpp`](https://github.com/shadps4-emu/shadPS4/blob/d615b3887ba29025a59242e1a26f5b68bb176158/src/core/libraries/audio/audioout.cpp#L862-L865)
  implements AttachToApplicationByPid as a zero-argument, success-returning
  **STUB**; [GetFocusEnablePid is likewise a stub](https://github.com/shadps4-emu/shadPS4/blob/d615b3887ba29025a59242e1a26f5b68bb176158/src/core/libraries/audio/audioout.cpp#L907-L910).
  These cannot establish the real console ABI. SDK exports alone do not either.

`background.py` loops B1→B2(SKIP)→B3 only after a newly authorized listening
window and console baton:

```sh
python3 probes/audio/background.py --ack-listening
```

It exclusively deploys with `ps5ctl run` and pulls logs with `ps5ctl logs`,
checks `ps` before and after each run, and stops all console actions on a failed
`ps`. It never signals resident payloads or launches/closes a foreground app.
The loop has a20-minute ceiling and reserves150seconds for each last run,
including bounded process snapshots/deployment, the payload alarm, and teardown.
SIGINT/SIGTERM to the **host runner**, or creating
`build/ps5/evidence/audio/stop-background-loop`, requests a graceful active-tone
stop via the dedicated TCP listener, followed by AudioOutClose and final EXIT.
Remove that stop file before any later authorized loop.

Offline `env/run python3 probes/audio/background.py --help` succeeded.
`env/run llvm-nm -u` on both payloads showed the five expected AudioOut imports
and no foreground/focus/attachment/budget/fork/exec imports. Those offline
checks did not establish hardware return codes, graceful stop, or audibility.

### Authorized background listening and logged-user tests —2026-10-19

**No audible background configuration was found. PulseAudio TCP listening
acceptance is NOT met.** Main relayed that B1 and B3 were both inaudible;
the user heard only dashboard ambience during B1. No foreground app,
installer, diagnostic launcher, keepalive or PA daemon was launched in this
window. All launches used plain `ps5ctl run`.

Evidence names below are relative to `build/ps5/evidence/audio/`.

| Case | Measured result | Evidence |
|---|---|---|
|B1: BGM1, user `0xff`,440Hz/two500ms beeps per5s|Five bounded runs; every Close0/EXIT0; user **not audible**|`background-20261019T072041-01-b1.log` through `-05-b1.log`|
|B3: AUX127, user `0xff`,880Hz/three250ms beeps per5s|Two bounded runs; every Close0/EXIT0; user **not audible**|`background-20261019T072234-01-b3.log`, `-02-b3.log`|
|B4 run1: MAIN0, logged-in user|Init0; Open rejected `0x80260011`; EXIT1|`background-20261019T072346-01-b4.log:1-11`|
|B4 run2|Init rejected `0x80260002`; no Open; EXIT1|`background-20261019T072346-02-b4.log:9-10`|
|B4 run3|No Init return before35s watchdog; EXIT124; no observed Open|`background-20261019T072346-03-b4.log:1-9`|
|B5: logged-in user, BGM1, **one launch**|No Init return before35s watchdog; EXIT124; no observed BGM Open|`background-20261019T072517-01-b5.log:1-9`|
|B6: logged-in user, AUX127|Built, **not run**: Main stopped further launches after B5 watchdog|No console evidence|

The final B1/B3 iterations were stopped through the control TCP listener,
between Output calls, not by killing a console process. Their logs record
`stopped=1`, Close0 and EXIT0 (`-05-b1.log:237-240`,
`-02-b3.log:211-214`). All seven B1/B3 before/after snapshots succeeded;
the final snapshots contain only pldmgr84 and elfldr82 as payload
infrastructure, no owned tone/daemon; ShellUI remains58.

B4/B5 initialize UserService before resolving a user and log all three routes:
ForegroundUser succeeds with `0x1a106df6`; InitialUser fails `0x80940004`;
GetLoginUserIdList succeeds with
`{0x1a106df6,-1,-1,-1}`. The code prefers a valid foreground user, then
initial user, then a valid login-list entry, never silently substituting
system user `0xff`. ABI sources:
[OpenOrbis UserService.h](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain/blob/master/include/orbis/UserService.h)
and [four-int32 login-list structure](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain/blob/master/include/orbis/_types/user.h).
`env/run make -C probes/audio background` built B1/B3/B4/B5/B6 without warnings.

The original selected-test loop retried B4 after EXIT1. This exposed the
Init failure/hang sequence above; it is not a successful listening test.
The runner now stops on **any** nonzero payload exit and supports
`--test N --once` (used for B5). A finished log collection now gets an
after-process snapshot even on watchdog/error before the runner raises.
The latter snapshot-order change has not been exercised on the console.
B4's watchdog stopped the original runner before an after snapshot;
Main subsequently reported a healthy process list and authorized B5.
After B5's watchdog, Main requested one final `tools/ps5ctl ps`: it succeeded,
with no ps5wl/payload.elf/probe/PA process, only pldmgr84 and elfldr82;
ShellUI remained58. All later work was offline.

#### Offline teardown audit after the Init hangs

The probes do **not** guarantee Close on every exit path:

- `background.c:55-58` exits directly from SIGALRM, without Close or waiting
  for an AudioOut operation to finish. It can interrupt Output/Open/Close
  in principle. The **observed** B4/B5 watchdogs occurred before Init returned,
  before any observed successful Open; they did not log an Output call.
- Background normal duration, TCP stop, control-poll error and negative Output
  all converge on Close (`background.c:100-115`). Volume rejection also closes
  the successfully opened port (`:97`). Init/Open rejection has no acquired
  port to close. All seven successful B1/B3 opens have observed Close0.
- `main.c:34-40`, `audibility.c:28-31` and `capabilities.c:36` also terminate
  at the watchdog without port cleanup; foreground variants request LoadExec
  instead of `_exit`. Their ordinary output paths close ports. Additionally,
  P3's formatting-error early return (`capabilities.c:75`) bypasses Close.
- The legacy, **not used in this window**, `listen.py:87-92` has a force-kill
  fallback after it sees EXIT0 and a still-present PID. Its normal ordering
  places Close before EXIT0, but forced termination is not graceful ownership.
  `background.py` has no console kill call; its `.terminate()` only stops the
  PC log-reader process. Host SIGINT requests a control connection.

No Init/termination-resource API teardown is performed by these probes.
The observed Close0 results do not establish complete firmware cleanup.
An AudioOut subsystem/resource problem is a hypothesis, **not a proven leak
or crash cause**. No audible port/user pair exists to justify changing the
production sink to direct mode, so `audio/default.pa` and module defaults
are intentionally unchanged. No PA rebuild, plain-PA launch or TCP paplay
acceptance was attempted after these failures.


## P2 — formats, grain, sample rate, multiple ports

Verdict: **PASS for tested calls**, not multichannel speaker routing.
`20261017T154800-p2.log` (extended matrix after cleanup); deployment0,
log pull0, payload `EXIT 0`. Earlier four-format matrix:
`20261017T153352-p2.log`, also deployment0/log0/EXIT0.

All48 combinations below opened with handle`0x20000000`, output returned the
requested grain (not zero), and Close returned0:

| Format code |256|512|768|1024|1280|1536|1792|2048|
|---|---|---|---|---|---|---|---|---|
|1 (S16 stereo)|256|512|768|1024|1280|1536|1792|2048|
|4 (float stereo)|256|512|768|1024|1280|1536|1792|2048|
|2 (S16 legacy8-channel code)|256|512|768|1024|1280|1536|1792|2048|
|5 (float legacy8-channel code)|256|512|768|1024|1280|1536|1792|2048|
|6 (S16 standard8-channel code)|256|512|768|1024|1280|1536|1792|2048|
|7 (float standard8-channel code)|256|512|768|1024|1280|1536|1792|2048|

The8-channel names come from the cited PS4 ABI source; PS5 routing/layout is
**[UNVERIFIED]**. These calls establish acceptance of the numeric codes and
zero-filled buffers, not channel layout or speaker count.
All runs used48kHz. At grain256/format1,44100,96000 and32000Hz all rejected
with`0x80260008` (-2144993272).

```text
simultaneous a=0x20000000 b=0x20000001
multi output a=0x100
multi close a=0
multi output b=0x100
multi close b=0
EXIT 0
```

## P3 — pacing, queueing, underrun recovery, timestamps

Verdict: **PASS**,2000 calls recorded. Final evidence
`20261017T153434-p3.log`; deployment0, log pull0, payload `EXIT 0`.
The earlier`20261017T153401-p3.log` is **incomplete evidence**, not a failed
AudioOut result: bursting2000 individual logger lines overtook its256-line
ring and disconnected the pull. Corrected by packing10 timing records per
line; the successful capture contains every index0–1999 and the final exit.

48kHz/S16 stereo/grain256; every Output returned256; every
GetLastOutputTime returned0. Injected a100ms sleep after call999.

| Measurement | Result |
|---|---|
|Total timed interval, including deliberate100ms gap|10.736751483s|
|Output call mean|5.316281ms|
|Output median|5.3316495ms|
|Minimum/maximum|3.128µs /6.436966ms|
|99th percentile|5.629098ms|
|Steady calls, excluding first3 before/after gap, standard deviation|159.375µs|
|Output errors|0|
|Close|0|

```text
0:27503/100/0/239918 1:3128/100/0/239946 2:3288/100/0/239951
3:6207395/100/0/239955
# records are index:duration_ns/output_rc_hex/time_rc_hex/last_time
1000:26301/100/0/5658391 1001:4411/100/0/5658409
1002:4651/100/0/5658414 1003:6436966/100/0/5658422
summary calls=2000 min_ns=3128 max_ns=6436966 mean_ns=5316281
elapsed_ns=10736751483 errors=0 close=0
EXIT 0
```

**[INFERENCE]** Three fast submissions initially and after underrun suggest a
three-grain queue; this is not a documented capacity guarantee. Underrun
returns to normal pacing without API error. Timestamp deltas are positive,
minimum4,max105751,gcd1; increments approximately5333 per grain suggest
microsecond units, **[INFERENCE]**, not proven clock origin or hardware
resolution. Audible underrun behaviour remains unconfirmed.

## P4 — mixing and lifecycle

Verdict: **reopen/play/close baseline PASS; mixing/focus/suspend/rest
UNVERIFIED**, not a full lifecycle pass. `20261017T153452-p4.log`;
deployment0, log pull0, payload `EXIT 0`.

```text
init rc=0
P4 human observation pending: system-audio mixing/focus/suspend/rest cannot be inferred from successful writes; no power-state changes requested
cycle=0 outputs=565 close=0
cycle=1 outputs=565 close=0
cycle=2 outputs=565 close=0
EXIT 0
```

Each cycle reopened grain256/48kHz/S16 stereo, played3s and closed, separated
by250ms. The probe intentionally does not force rest mode or manipulate an
app the user may own. Whether audio mixes with system sound, remains audible
when the app loses focus, or recovers across suspend/rest needs a coordinated
human action/listening window. No power-state API has been guessed or called.

## P5 — SCM_CREDS on AF_UNIX

Verdict: **PASS** between independent payloads on `/system_tmp`.
`20261017T153750-p5.log` and `.helper.log`; deployment0, server log pull0,
server `EXIT 0`. The helper also logged `EXIT 0`.

```text
bind rc=0 errno=0
accept fd=10 errno=0
recvmsg rc=1 errno=0 flags=0 control=104
SCM_CREDS pid=113 uid=1 euid=0 gid=1 ngroups=1
EXIT 0
```

The received pid matches the helper. The real uid1 and effective uid0 are
distinct; do not silently substitute one for the other in authentication.

## P6 — named SHM and memfd

Verdict: **PASS after cleanup**. Earlier attempts were **invalidated by the
in-flight shim; rerun after cleanup** as explicitly requested by the coordinator.
`20261017T153804-p6.log` and `20261017T154005-p6.log` both server `EXIT 1`,
deployment0, server log pull0. The helpers vanished without an `EXIT` line;
the first helper pull reset (status1). The second helper pull captured:

```text
P6 helper=1 pid=118 uid=1 euid=0
memfd_create symbol=0 (no guessed syscall)
connect rc=0 errno=0
named shm_open fd=10 errno=0
named fstat rc=0 size=0 errno=0
map=2009b0000 errno=0
```

The server created/truncated/mapped16KiB, but the helper independently opened
a zero-length object. Source inspection identified why:
`deps/ps5/shim/fd_compat.c:123-126` discarded path/mode and always created
`SHM_ANON`; `cross/compiler.sh:22` wrapped every shm_open/shm_unlink. Therefore
this is not evidence about the native kernel's named SHM namespace. No native
bypass ran. The coordinator removed those concurrent changes, authorized the
rebuild and rerun, and the restored path-preserving wrapper passed:

The probe now checks object size before touching a mapping, so an incompatible
named-open wrapper is reported as a size mismatch rather than faulting.
`memfd_create` absence here is only a null dynamic-symbol lookup, not a syscall
census; no modern FreeBSD syscall numbers were guessed.

`20261017T154227-p6.log` and `.helper.log`: deployment0, both log pulls0,
both payloads `EXIT 0`.

```text
#server pid120
named shm_open fd=9 errno=0
map=20087c000 errno=0
named coherence direction=helper-to-server words=0x12345678,0x87654321 verdict=PASS
EXIT 0
#independently opened helper pid121
named shm_open fd=10 errno=0
named fstat rc=0 size=16384 errno=0
map=2008ac000 errno=0
named coherence direction=server-to-helper words=0x12345678,0x87654321 verdict=PASS
EXIT 0
```

**Decision:** native named SHM works; plan A.2 patch3 is not required for the
named namespace. The restored compat wrapper preserves the name
(`deps/ps5/shim/fd_compat.c:110-115`). SHM_ANON/fd-passing remains appropriate
for the compositor audio ring, independently of PA's named SHM protocol.

## P7 — LAN TCP4713

Verdict: **PASS**. `20261017T154240-p7.log`, `.nc.log`, `.json`:
deployment0, log pull0, host nc0, payload `EXIT 0`.

```text
bind0.0.0.0:4713 rc=0 errno=0
listen rc=0 errno=0
LAN accept fd=10 addr=192.168.3.206 errno=0
EXIT 0
#host: nc -z -v -w5 192.168.3.211 4713
Connection to 192.168.3.211 4713 port [tcp/*] succeeded!
```

The incoming source is the LAN PC address, not127.0.0.1. This proves routing
and listening only, not PulseAudio protocol/authentication.

## P8 — dlopen modules and dependencies

Verdict: **PASS with absolute DT_NEEDED or LD_LIBRARY_PATH; RUNPATH alone FAIL**.
Every DSO was compiled through `cross/bin/prospero-clang`, linked with
`cross/public-loader.dyn`, embedded into the payload, staged as a real `.so`
under `/data/ps5wl`, and unlinked afterward.

| Case | Evidence |Deploy/log|Payload EXIT|Result|
|---|---|---|---|---|
|Initial relative dependent module|`20261017T154250-p8.log`|0/0|1|dlopen NULL,error_code0xffffffff|
|Standalone baseline|`20261017T154358-p8.log`|0/0|0|dlopen,dlsym,call35→42|
|Relative DT_NEEDED+RUNPATH|same|0/0|0 (baseline criterion)|dependent module fails|
|Relative DT_NEEDED after explicit GLOBAL dependency preload|same|0/0|0 (baseline criterion)|preload succeeds,module still fails|
|Absolute DT_NEEDED|`20261017T154521-p8-absolute.log`|0/0|0|automatic dependency load andcall35→42|
|Relative DT_NEEDED with LD_LIBRARY_PATH|`20261017T155113-p8.log`|0/0|0|dlopen,dlsym,call35→42|

```text
DT_NEEDED variant=absolute /data/ps5wl/libaudio-probe-dependency.so
standalone dlopen handle=880bcb960 error=none
standalone symbol=20024c000 result=42 expected42
automatic DT_NEEDED dlopen handle=880c09000 error=none
automatic DT_NEEDED symbol=200258000 result=42 expected42
unlink module=0 dependency=0 standalone=0
EXIT 0
```

The relative module's ELF was inspected with `env/run llvm-readelf -d`:
DT_NEEDED=`libaudio-probe-dependency.so`,RUNPATH=`/data/ps5wl`. Changing the
dependency SONAME to`/data/ps5wl/libaudio-probe-dependency.so` makes the consuming
module record that absolute DT_NEEDED and load successfully, with no preload.
Reproduce the absolute variant with`env/run make -C probes/audio absolute`
then`python3 probes/audio/run.py p8-absolute`.

SDKv0.44 source explains the result:
[`crt/rtld.c::__rtld_find_file`](https://github.com/ps5-payload-dev/sdk/blob/v0.44/crt/rtld.c#L144-L292)
searches absolute paths directly, system library directories, LD_LIBRARY_PATH,
`/user/homebrew/lib`, then cwd; it does not consult ELF RUNPATH.
`__rtld_lib_new` resolves the filename before matching already loaded objects,
explaining why an absolute preload did not fix the unresolved relative name.
The alternative search-path case was executed, not just inferred:

```text
SDK search-path setenv rc=0 errno=0
LD_LIBRARY_PATH DT_NEEDED dlopen handle=880d4f440 error=none
LD_LIBRARY_PATH DT_NEEDED symbol=200ffc000 result=42 expected42
unlink module=0 dependency=0 standalone=0
EXIT 0
```

**A.2 patch4 decision:** standalone modules and shared dependency chains are
viable. Modules loaded after PA startup can retain normal relative SONAMEs if
startup first sets `LD_LIBRARY_PATH=/data/ps5wl`. A setenv in main is too late
for the executable's own pre-main DT_NEEDED edges; those need the separately
proven absolute DT_NEEDED or a pre-main environment mechanism. Elfldr supplies
no environment, so the search path cannot be assumed from the PC.
Merely setting RUNPATH or preloading a relative dependency was insufficient.
No built-in module table is required by this probe. The positive search-path
case follows the failed preload case in the same process; the absolute-path
case independently proves automatic dependency loading without a preload.


## 2026-10-19 crashes

**Verdict: the available evidence does not establish the console-level root
cause of either crash. One real AudioOut shutdown race was reproduced and
fixed offline. The suspected accumulating ring-retry fd/mapping leak was not
reproduced, including two days' worth of accelerated attempts. This is not a
claim that either console crash is fixed or that another launch is safe.**

No console connection, deployment, process query, signal or launch was made
during this investigation. No kernel panic dump, crash backtrace or retained
second-crash compositor/daemon log is available in the supplied evidence.

### Observed crash windows and the Oct17 control

- **Crash1:** `listen-20261019T063346-01-t1.log:13-18` records successful
  diagnostic upload, refused body logger, driver196 and successful
  `sceUserServiceInitialize`, followed by the driver timeout. There is no
  observed child PID, body entry, AudioOut call or normal exit.
  `listen-20261019T063346-01.after-error.log:1-4` records the subsequent failed
  process query and immediate stop. `loop.log:3-4` brackets the attempt from
  06:33:46 to06:35:35; T2/T3 did not run.
- `listen-20261019T063346-01.before.log:4-9` shows ShellUI190, installer183,
  production PA168 at6.7MiB and keepalive105. The user reports that PA had
  been resident since Oct17, retrying the ring connection about once a second.
  ShellUI had already restarted before T1; this is pre-existing instability,
  not proof that PA caused it. There is no historical PA fd count or memory
  time series with which to measure console growth.
- **Crash2:** the user reports reboot, reinstall, then a crash shortly after
  launching the installed GPU compositor, which starts its audio consumer
  and PA autostart. This observation is accepted; there is no retained
  second-crash log identifying which startup operation was reached.
- **Control:** `20261017T220755Z-pulse/daemon-9.log:74-75,142-158,189` shows a
  bounded ring daemon, successful playback, idle suspension and `EXIT0`.
  `native.log:8-13` confirms actual shared-posix-SHM client negotiation.
  `foreground.log:4848,5040,5680-5686` records11250/final11834 output grains,
  zero underruns and clean pixman compositor teardown. Crucially, the audio
  session had already disconnected at5040, before compositor teardown. That
  control did not exercise stopping during active AudioOutOutput, two-day
  kernel residency, or the installed GPU/autostart startup combination.
  Successful calls still do not prove speaker audibility.

### Executed-path audit

1. **Idle PA producer and retry allocation ownership.**
   `audio/default.pa:2,5` selects ring output and idle suspension after3s.
   `audio/module-ps5-sink.c:91-120` creates one nonblocking unix socket per
   attempt; failed connect closes it **before any SHM allocation**. After a
   successful connect it creates one anonymous fd, truncates/maps32KiB,
   initializes the header and atomic sequences, and transfers the fd with
   SCM_RIGHTS. Successful send closes the producer's fd; only its mapping
   and session socket remain. Every subsequent failure unmaps/closes all
   locally acquired resources. `:55-61` releases the retained session.
   The received/queued descriptor independently keeps SHM alive when the
   producer closes its fd or unmaps.
2. **Long idle versus an open PA sink.**
   `module-ps5-sink.c:146-156,191-193` retries at1Hz only in an opened sink;
   the timer is disabled once suspended. `:124-128` disconnects on suspension.
   Upstream `module-suspend-on-idle.c:61-71,308-355` schedules/checks the
   no-input timeout. The Oct17 daemon actually suspended after3s
   (`daemon-9.log:40,52-58`) and after playback (`:145-158`).
   The host production-module test also observed `SUSPENDED` after3.3s.
   Thus continuous retries for two days are **not** the expected no-client
   state; an open stream or other failure to suspend could keep retries
   active. That historical distinction cannot be resolved without the
   resident daemon's missing logs/state. The accelerated test deliberately
   covers continuous retries anyway.
3. **Logging.** Failed ring attempts emit no per-attempt log
   (`module-ps5-sink.c:117-121`); successful sessions and every11250grains
   do (`:115,185-186`). `common/ps5log/ps5log.c:20-32,70-99,105-139,202-237`
   has a fixed256×1024-byte line ring and at most16clients, not an unbounded
   queue. Slow readers are disconnected when overwritten. The prior probe
   log overflow was lost capture, not evidence of accumulating daemon memory.
4. **Listener appearance/disappearance.** A successful producer connects,
   initializes SHM and sends exactly one fd. The consumer
   (`compositor/src/audio/audio.c:77-108`) waits at most20×100ms for that fd,
   checks its size, maps it, closes the received fd and validates the header.
   The normal valid-single-fd path has one owner per mapping. The producer
   notices socket EOF/readiness before accessing the ring
   (`module-ps5-sink.c:151-154`), disconnects and retries; the consumer
   similarly detects EOF (`audio.c:116-118,127-128`), closes output,
   unmaps and closes the client (`:145-160`). Indices are unsigned32-bit
   grain sequences with acquire/release publication; the consumer copies
   samples to its own buffer before releasing a slot (`:129-140`).
   A listener can appear while the sink is initially IDLE (the3s grace
   period), so silent AudioOut startup during app startup is possible even
   before playback. A fully suspended sink does not reconnect merely
   because a listener appears.
5. **Foreground AudioOut.** `audio.c:47-75,109-147` initializes once on the
   worker, opens user0xff/main0 at48kHz/S16stereo/grain256, sets unity
   hardware volume, prequeues up to four grains, then calls blocking Output.
   Volume failure closes the just-opened port; negative Output ends the
   session; a positive grain result is success. Empty rings produce paced
   silence. Init/Open/SetVolume/Output are not called by the ring-mode PA
   daemon (`module-ps5-sink.c:65-81,218-223`); direct background output is
   an explicit nondefault mode. Neither driver/API success nor the host
   consumer's clock substitution establishes console focus/routing safety.
6. **Shutdown defect and fix.** Before this change, `ps5wl_audio_stop` called
   Close on the main thread while the worker could still be in Open or
   blocking Output. Atomic exchange of the handle prevented duplicate
   ownership claims but did **not** serialize the API calls. The regression
   enters a scripted40ms Output, then requests stop: before the fix it
   observed `opens=1 outputs=1 closes=1 concurrent_closes=1` and failed its
   assertion. Now only the worker accesses the port or calls Close
   (`audio.c:33,38-45,64,69,145,163-166,189-205`). Listener close/reset also
   belongs to the worker, avoiding concurrent descriptor teardown/reuse
   after a shutdown deadline. Main requests stop and waits at most500ms;
   a stuck worker retains static state/ring/listener until it exits or
   LoadExec. The deadline is still not a firmware-safety guarantee.
7. **Autostart.** `compositor/src/ps5wl.c:1395-1408` starts the backend,
   audio listener/thread, then probes/requests PA. `audio/launch.c:19-61`
   makes one native-socket probe; ENOENT/ECONNREFUSED select the installed
   or Payload Manager ELF. It sends one `file:<path>` request over loopback
  9021, checks connect completion with a500ms poll/SO_ERROR, shuts down
   writing and closes. It neither forks nor injects/executes the daemon
   in the foreground process, has no retry launch loop, and does not wait
   for proof that elfldr launched it. All socket success/error paths close
   their fd. The initial native probe is blocking; it could stall on a
   pathological full backlog, but no evidence links that to a console reset.
8. **Other PA lifetime paths.** `audio/payload.c:15-43,91-118` creates
   persistent identity/directories once and enters a non-daemonizing PA
   main; only bounded builds create the watchdog. `audio/builtins.c:17-28,
   87-102` registers static libltdl preopen metadata once, with upstream
   load/unload semantics rather than allocation on each reconnect.
   `module-ps5-sink.c:259-272` unlinks the sink, sends shutdown, joins its
   PA worker and then frees queues/poll/userdata. No retry-owned resource
   is carried into a new attempt after failure.

### Ranked candidates, not a fabricated crash attribution

| Priority | Candidate | Evidence and limit |
|---|---|---|
|1|Foreground startup/system/loader failure, especially for crash1|The last observed operation is the diagnostic driver's user-service initialization, not a T1 or PA AudioOut call. ShellUI had already restarted. The next failing kernel/system operation is unknown. **Hypothesis; no precise root cause established.**|
|2|PS5-specific foreground AudioOut initialization/routing or overlap with GPU/elfldr startup, especially for crash2|Those paths can overlap in installed-app startup; the passing control used bounded PA plus pixman. Host tests cannot model PS5 AudioOut, GPU, process budgets or focus. No second-crash trace proves which path ran. **Hypothesis.**|
|3|Cross-thread AudioOut Close racing Open/Output|**Proven source defect and deterministic host reproduction; fixed.** It would matter during teardown/error exit. Neither crash log demonstrates that shutdown ran, so it cannot honestly be named the cause of either reported startup crash.|
|4|Accumulating retry sockets/SHM/mappings or unbounded TCP logging|Disfavored by cleanup audit, bounded logging,172800absent-listener attempts,4096successful transfers and fault injection with unchanged fd/map counts. Normal idle suspension further reduces exposure. This does not exclude a PS5 kernel-only leak or corruption during long residency.|

### Minimal fix diff and host proof

The production behavioral change is confined to
`compositor/src/audio/audio.c` and its ownership contract in `audio.h`:

Condensed behavioral diff (shutdown comments are also updated):

```diff
@@ worker-owned port
-    _Atomic int port;
+    int port;
-    int port = atomic_exchange_explicit(&audio.port, -1, memory_order_acq_rel);
+    int port = audio.port;
+    audio.port = -1;
-    atomic_store_explicit(&audio.port, port, memory_order_release);
+    audio.port = port;
-    int port = atomic_load_explicit(&audio.port, memory_order_acquire);
+    int port = audio.port;
@@ audio_thread exit
     close_port();
+    close(audio.listener);
+    audio.listener = -1;
@@ ps5wl_audio_stop
     atomic_store_explicit(&audio.stop, true, memory_order_release);
-    close_port();
@@ after bounded wait/join
-    close(audio.listener);
     unlink(PS5WL_AUDIO_SOCKET);
-    audio.listener = -1;
```

The port publication/load are correspondingly ordinary worker-local accesses;
only stop/done remain atomic. No daemon transport/default, routing, fork,
autostart-disable workaround, API-error suppression or GPU change was added.

**Passing checks, all through `env/run`:**

```sh
env/run python3 audio/test-host.py
env/run python3 audio/test-lifecycle.py
```

The full suite passed real upstream and builtin `pactl info`/`paplay` over
unix/TCP, the49-grain wrap/reconnect/silence test (10.171ms stop), and the
new regressions. The final focused run additionally compares an
uninstrumented production-transport executable to the sanitizer run.
Evidence: `build/host/pulseaudio/acceptance-lifecycle.log`,
`acceptance-ring-daemon.log`, `acceptance-ring-consumer.log`,
`acceptance-upstream.log` and `acceptance-builtins.log`.

| Final focused-run measurement | Result |
|---|---|
|172800absent-listener attempts, ASan/UBSan|fd4→4; mappings114→114; RSS9568→10732KiB|
|4096stale-socket attempts and4096successful fd/map/EOF cycles, ASan/UBSan|fd5→5; mappings146→146; successful-cycle RSS12436→13040KiB|
|4096injected failures **each** at shm creation/ftruncate/mmap/sendmsg|fd5→5 and mappings146→146 after every failure stage; no retained producer ring/socket|
|Same accelerated tests without sanitizer instrumentation|absent: fd4→4, maps50→50, RSS3060→3060KiB; successful cycles: fd5→5, maps50→50, RSS3620→3620KiB; every failure stage fd5/maps50 unchanged|
|Scripted PS5 AudioOut shutdown regression, ASan/UBSan|opens1, outputs1, closes1, concurrent_closes**0**; previously**1** and assertion failure|
|Real production PA ring module plus idle-suspend module|SUSPENDED after3.3s; two idle snapshots identical:13fds,191maps,0ring mappings,13492KiBRSS|
|Real PA playback plus12independent foreground-listener up/down lifetimes|Every consumer exited0; after each disconnect0ring mappings; post-warmup14fds/199maps throughout; RSS14668→15244KiB across the last9samples|

Sanitizer runs reported no ASan/UBSan error or exit-time leak. They instrument
the production sink/consumer and host drivers, **not all upstream PA
libraries**. FreeBSD SHM_ANON is represented by a real unlinked Linux file
with MAP_SHARED and real SCM_RIGHTS; the PA ring thread never calls the
scripted AudioOut functions. Only the separate shutdown test models the
PS5 API. RSS was **not flat under ASan**; the table records that growth
rather than calling it zero. Uninstrumented accelerated transport RSS was
flat. The limited real-daemon RSS samples do not prove arbitrary-duration
memory boundedness or exclude firmware-only behavior.

### Historical console specification — superseded, not run

The old specification used a bounded standalone daemon, elfldr autostart and
the foreground ring. Those paths no longer exist. Use the **embedded PA console
acceptance checklist** in `deps/pulseaudio/README.md` instead. It requires one
foreground compositor PID, both native listeners, audible unix/TCP playback,
direct Output counters, active-stream graceful teardown and healthy before/after
process/ShellUI baselines. No console action was performed for the cutover.

### Embedded foreground cutover — host evidence

The actual headless compositor passed unix and TCP `pactl info`/`paplay`, with
the embedded readiness PID equal to the compositor PID and no child processes.
A continuous stream was active when normal-host shutdown completed in 0.031 s
(0.064 s under ASan/UBSan).
Its PA worker exited cleanly and removed the native socket. Three immediate
startup/stop cycles also passed.

An isolated ASan/UBSan build instruments PA core/common/native modules and the
compositor, not just an ABI test driver. It reproduced a signed `1 << 31` in
upstream PA's CPUID feature probe; the shared patch now uses an unsigned mask.
After that source fix, protocol playback and clean active-stream shutdown
passed without ASan/UBSan/leak diagnostics.

The production direct sink also runs in a real host PA core with a scripted
blocking AudioOut ABI. Normal sanitizer stop took 0.131 s; holding Output through
the deadline returned compositor stop at 0.502 s. After release, the sink IO thread
performed exactly one Close and PA cleanup completed. Every hardware API in the
fixture is checked for same-thread ownership. This is not console API proof.

Commands and logs are listed in `deps/pulseaudio/README.md`. These results do
not identify the historical startup crash cause, prove actual speaker output,
or establish focus/rest or arbitrary-uptime safety for the embedded cutover.

## Platform API sources

- [SDL PS5 audio implementation](https://github.com/ps5-payload-dev/SDL/blob/ee4c47dc0d617b3bc8f35108f9956baf228a1322/src/audio/ps5/SDL_ps5audio.c)
  and[header](https://github.com/ps5-payload-dev/SDL/blob/ee4c47dc0d617b3bc8f35108f9956baf228a1322/src/audio/ps5/SDL_ps5audio.h):
  Init/Open/Output/Close prototypes; user0xff,main port0,format1/4;
  grain256–2048; Output supplies blocking pacing.
- [prospero-win native/pw_audio_ps5.c @f7dd924b47344ecd042cd615fcd4901c4f505cca](https://github.com/mpereiraesaa/prospero-win/blob/f7dd924b47344ecd042cd615fcd4901c4f505cca/native/pw_audio_ps5.c):
  explicit six-argument Open ABI,SetVolume(handle,flags,int32_t*),flags3,
  eight-channel volume array and0x8000 unity gain. Source revision obtained
  from GitHub's commits API for that file.
- [OpenOrbis AudioOut.h](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain/blob/master/include/orbis/AudioOut.h),
  reviewed2026-10-17: GetLastOutputTime(int32_t,uint64_t*) prototype; this is
  a PS4 source, whose call returned0 consistently on this PS5 in P3.
- SDKv0.44 exports checked with
  `env/run llvm-nm -D .sdk/target/lib/libSceAudioOut.so`: Init/Open/Output/Close,
  SetVolume,GetLastOutputTime and AttachToApplicationByPid are present.
  An export is not permission evidence. AttachToApplicationByPid is not called:
  background Open did not refuse, and no reviewed public usage establishes a
  safe ABI/context attachment contract.
- [shadPS4 AudioOut header](https://github.com/shadps4-emu/shadPS4/blob/main/src/core/libraries/audio/audioout.h),
  reviewed2026-10-17: numeric formats2/5 are named S16_8CH/Float_8CH,
  6/7 their standard-layout variants. This is a PS4 emulator's ABI source, not
  proof of PS5 speaker routing. P2's full six-format matrix was run after
  the shim cleanup; all48 combinations passed.
- [PS5_Vulkan AudioOut recipe @f410e67](https://github.com/mihawk-99/PS5_Vulkan/blob/f410e67a0241b3e8edcdbcd2a9b285dfc4a412ed/docs/RECIPES.md#audioout):
 active-user,main-output48kHz,complete interleaved grains and blocking pacing.
- AF_UNIX/cmsgcred ABI: SDKv0.44`sys/socket.h`; previous payload IPC patterns:
  `probes/ipc/main.c:71-97,115-143`. Console safety/LoadExec rules:
  `docs/PS5-DEV-GUIDE.md:130-162,164-181`.

## Embedded foreground listening attempt —2026-10-19

**Blocked before playback; audibility not tested.** The user was listening and
authorized installation and launch of the foreground Wayland app. Baseline
`tools/ps5ctl ps` succeeded with only pldmgr84 and elfldr82 as payload
infrastructure; ShellUI58 was present, with no other owned audio/foreground
payload. No keepalive or diagnostic launcher was used.

The assigned installer upload succeeded. Its log9580 recorded installer97,
`register ... rc=0x0`, `install result=0`, and `ready` at2986684ms. It installed
the15460624-byte compositor,1179336-byte demo and21202376-byte Vulkan driver.
The assigned `ps5wl-launch-test.elf` upload then succeeded. Installer9580
recorded the normal icon-handler request at2998175ms:

```text
ps5wl-launcher: launch HTTP request; foreground launch target=/data/ps5wl/bin/ps5wl-compositor.elf
```

No further installer line, child PID/result, or compositor startup was observed.
`tools/ps5ctl logs --port 9530 --retry 30` failed with connection refused.
An immediate `ps` still succeeded: installer97 remained, and a new
`SceSysCore.elf`99 used14.3MiB; ShellUI58 remained listed. No compositor or demo
was listed. The identity and execution/ptrace state of99 are **not established**;
`ps5ctl ps` exposes only PID, name, memory and daemon status.
The trigger log9583 also failed with connection refused after a5s retry.

Main explicitly prohibited the close helper pending inspection, requested the
full installer log and one additional process snapshot, and prohibited other
console actions. Re-reading the full installer observer showed only the
installation/readiness lines and the request above; its host log stream then
closed with exit0. The requested subsequent `tools/ps5ctl ps` produced no output
and timed out after30seconds. **All console actions stopped immediately**, and
Main was notified with the last observed logs. No cleanup payload was launched.

Neither embedded PA readiness nor either listener was observed. `pactl info`
and the60-second440Hz `paplay` were **not started**; there are no direct-sink
Open/grain/error results and no human audibility verdict. The shipping close
step was not performed because Main withheld it and the later process health
check failed. The last successful process snapshot is not proof of current
console health or safe foreground-app cleanup. No crash cause is established.

Command results and exact observed installer lines are recorded in
`build/ps5/evidence/audio/embedded-foreground-20261019-attempt.log`.

## Embedded foreground listening retry —2026-10-19: audible PASS

**The user heard both tones:440Hz/60s over TCP and660Hz/10s through the native
unix client.** Main relayed each human listening verdict while the foreground
Wayland app remained running. This is positive speaker-output evidence for
PulseAudio embedded in the foreground compositor, not merely AudioOut API
success. It does not retroactively validate the historical background daemon.

After the preceding blocked attempt, Main reported console reboot/recovery and
launcher rebuild at64b90a1 (pre-exec ptrace deadlock fix, unique SceSysCore match,
and stage logging). Main explicitly renewed launch authorization with the user
listening. The baseline `ps` succeeded with only pldmgr84 and elfldr82 as payload
infrastructure; ShellUI59 was present. The rebuilt shipping installer and
`ps5wl-launch-test.elf` were the only initial deployments; no keepalive,
diagnostic launcher or standalone PA server was launched.

Installer86 reached register0/install0/ready. Full9580 stage logs show parent54,
child88 attached before exec, exec stop, signed-entry initialization, inherited
budget syscall, ELF injection, launch return0x19, and foreground result pid88.
Compositor9530 showed successful VideoOut/Vulkan/Wayland startup, demo89
autostart, and:

```text
[136270 ms] ps5wl-compositor: embedded PulseAudio 17.0 ready pid=88 unix=/system_tmp/pulse/native TCP=0.0.0.0:4713
```

Both native protocol modules loaded in that same compositor PID. Host clients
ran through `env/run` with `LD_LIBRARY_PATH=build/host/sysroot/lib`:

```sh
env/run env LD_LIBRARY_PATH=build/host/sysroot/lib \
  build/host/sysroot/bin/pactl --server=tcp:192.168.3.211:4713 info
env/run env LD_LIBRARY_PATH=build/host/sysroot/lib \
  build/host/sysroot/bin/paplay --server=tcp:192.168.3.211:4713 \
  build/ps5/evidence/audio/pulse-440hz-60s.wav
```

`pactl` exited0: PA17.0, protocol35, default sink`ps5`,
S16LE/stereo/48kHz. `paplay` completed successfully without output. Its server
input existed from146391ms to206470ms (60.079s); the host job tool reported
55.61s wall time. Main received the playing cue immediately after launch and
relayed that the user **heard the440Hz tone**.

The direct sink opened port`0x20000000` at48kHz with256-frame grains, suspended
after initial idle, and reopened for playback. Its successful Output counters
increased from`grains=1 output=256` to`grains=11250 output=256`. No AudioOut API
error was observed in the captured compositor log. The Open result is the
positive returned handle, not a separately logged numeric zero return.

Main then authorized one native client run. A fresh `ps` succeeded before
`tools/ps5ctl run build/ps5/pulseaudio/ps5wl-pacat.elf`. Its9640 log explicitly
recorded remote/local protocol35, `Negotiated SHM: no`, and
`Negotiated SHM type: private`: **copy-path success, not SHM success**.
Home-directory/cookie lookup warnings preceded the successful anonymous
connection. Native660Hz playback started at233133ms and ended at245517ms with
`result=0 error=none` and `EXIT 0`. Main received its playing cue and relayed
that the user **heard the660Hz unix-socket tone too**.

Main then explicitly superseded the planned shipping close: **leave the app
running for the user**. No close helper was run. Final `ps` succeeded with
compositor88 (300.3MiB), demo89 (12.8MiB), installer86 (61.2MiB),
pldmgr84/elfldr82 and unchanged ShellUI59. Native client and trigger were absent;
no standalone PA or keepalive remained. Host log observers were stopped after
capture without stopping the console app. Graceful active-stream teardown,
listener removal, focus/rest behavior and arbitrary-uptime safety were **not
tested** by this listening run.

Evidence under `build/ps5/evidence/audio/`:

- `embedded-foreground-20261019-retry-installer.log`: full9580 launch stages.
- `embedded-foreground-20261019-retry-compositor.log`:9530 startup, TCP/unix
  streams, direct sink Open/reopen and increasing Output counters.
- `embedded-foreground-20261019-retry-pactl.log`: exact protocol/server info.
- `embedded-foreground-20261019-retry-native.log`:9640 negotiation and EXIT0.
- `embedded-foreground-20261019-retry-summary.log`: commands, human verdicts,
  successful before/after process snapshots and leave-running instruction.
