# Audio console probes — firmware10.60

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

**No T1–T3 payload has run yet.** The first T1 attempt at15:39:13-06:00
failed during the mandatory diagnostic driver's build, before launch:

```text
launcher/vendor/elfldr.c:621: return __syscall(0x23b, budget);
error: PS5 syscall numbers532 and above are firmware-private
deps/ps5/shim/include/sys/syscall.h:12: diagnose_if(number >=532,...)
```

Evidence: `listen-01-t1.log`, `loop.log`. This was the other session's in-flight
overlay, not an audio failure. No shared files were edited to suppress it.
After the coordinator cleaned it up and authorized builds, all T1–T3 payloads
were rebuilt and the diagnostic driver rebuilt successfully (two existing
signedness warnings only). Listening tests await the coordinator's next
human-listening authorization.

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
