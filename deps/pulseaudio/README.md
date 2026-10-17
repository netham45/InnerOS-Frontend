# PulseAudio on PS5

Sources are checksum-verified against `../versions.lock.json`: PulseAudio 17.0,
libsndfile 1.2.2 (no external codecs), libltdl 2.4.7 and speexdsp 1.2.1. Every
build and test runs in the pinned container:

```sh
make pulse-host
make pulse-test
make pulse-ps5
```

Outputs: `build/ps5/pulseaudio/ps5wl-pulse.elf` and
`build/ps5/pulseaudio/ps5wl-pacat.elf`. The launcher bundles the daemon into
`/data/ps5wl/ps5wl-pulse.elf`. The compositor probes the native socket before
requesting an elfldr loopback launch; it does not fork, own or kill the daemon.
A deployed Payload Manager copy is also found at its normal managed path.

## Build and defaults

The generated `build/ps5/cross.ini` must use `system = 'freebsd'` (inherited
from the SDK by `cross/setup.sh`); the build asserts this. All PS5 compilation
uses `cross/bin/prospero-clang`. The PS5 PA libraries and four modules are
static, producing one payload ELF with no separately deployed PA DSOs.
`audio/builtins.c` uses libltdl's existing **preopen** loader, preserving PA's
normal module metadata, version checks and unload paths. The preload archive
keys must be sanitized names ending in `.a` (libtool 2.4.7 `libltdl/ltdl.c`,
`try_dlopen`, lines 1284–1316), not the user-facing hyphenated module names.
P8 found that a standalone DSO loads and absolute-path `DT_NEEDED` works.
Relative `DT_NEEDED` requires an explicit `LD_LIBRARY_PATH=/data/ps5wl`
set inside the payload; RUNPATH and explicit preload alone failed. The
approved single-ELF table avoids deployment/linkage edges without changing
the loader environment. P5/P6 passed native credentials and
named SHM across independent payloads after the temporary forced-anonymous
shim was removed. Keep upstream named-SHM negotiation; no memfd replacement
is required by those probe results.

`build.py` disables optional integrations, tests and documentation, selects
the simple database, and retains speex resampling. The host build uses the same
pins and upstream null output. `make pulse-test` exercises real `pactl info`
and `paplay` over both unix and TCP against upstream PA **and** the production
builtin table with a real upstream null sink. Its separate ASan/UBSan ring test
covers SCM_RIGHTS mapping, wrap, EOF/reconnect, silence on underrun and bounded
shutdown. Host evidence is in `build/host/pulseaudio/acceptance-*.log`.

Both targets link the checksum-pinned static libltdl, not the host distro's
loader. PS5-only patches disable gettext (no libintl), use SDK libc's math
exports, and avoid the unusable SDK `sys/capability.h`/missing Capsicum header.
PA's system-account transition is excluded on PS5; the configured non-system
daemon never needs `initgroups`. The payload creates a persistent random
`/data/ps5wl/pulse/machine-id` once using PA's entropy source; the server and
native clients share that identity. Console hostname lookup is unavailable
in the tested build, and there is no `gethostid` last resort. Optional
`pa_uname_string()` returns NULL when uname is absent, rather than falling
off a non-void function and freeing an undefined pointer at daemon startup.
Credential ancillary messages are sent only on AF_UNIX. The unmodified BSD
credential writer caused TCP authentication to disconnect before its reply;
checking transport capability preserves unix SCM_CREDS while TCP uses plain
IO. The hardware run below verifies both paths.

The payload has no command-line/environment configuration. Its compiled
`audio/default.pa` opens TCP `0.0.0.0:4713` and unix
`/system_tmp/pulse/native`. Runtime state belongs in `/system_tmp/pulse`; the
cookie/state directory is `/data/ps5wl/pulse`. It never enters PA system mode,
drops privileges to a nonexistent `pulse` user, daemonizes or autospawns.
**Both listeners allow anonymous access**; the TCP configuration additionally
lists localhost and private LAN ranges. Anonymous mode is intentionally not a
security boundary: deploy only on a trusted network, never expose port 4713
to the Internet.

## Output ownership

The user's initial background 1 kHz probe was **inaudible** despite successful
sceAudioOut calls. Therefore `transport=ring` is the compiled default. PA's IO
thread renders S16 stereo, 48 kHz, grain 256, with PA software volume. It sends
an SHM_ANON fd over `/system_tmp/ps5wl-audio` to a **dedicated compositor audio
thread**, independent of GPU/event-loop fences. `audio/ps5-audio-ring.h` is the
SPSC acquire/release protocol. The consumer paces with blocking
`sceAudioOutOutput` and outputs silence on underrun. Suspend disconnects the
ring and closes the audio port; playback reconnects after a compositor restart.
Shutdown closes the port and waits at most 500 ms before allowing LoadExec.
P3 observed three immediately accepted grains before hardware pacing starts.
The consumer prequeues four grains (three hardware slots plus the first
blocking output); reported latency includes the three hardware grains.

`transport=direct` remains an explicit module option for the background-context
experiments, not the shipping default. ABI evidence: `probes/audio/main.c`
(P1–P3); grain 256/S16 stereo at 48 kHz is accepted; positive Output return 256
is success; other sample rates tested were rejected. Do not mistake successful
API calls or a CPU-side ring log for sound from the speakers. App-focus/rest
behaviour and final listening acceptance require separate user confirmation.

## Bounded hardware acceptance

Obtain the console baton before any deployment. Build a bounded daemon:

```sh
env/run python3 deps/pulseaudio/build.py ps5 --test-seconds 120
tools/ps5ctl ps
tools/ps5ctl run build/ps5/pulseaudio-test-120/ps5wl-pulse.elf
tools/ps5ctl logs --port 9639 --retry 30
```

The normal compositor must be foreground for the ring output. From the PC,
use pinned `paplay` with `PULSE_SERVER=tcp:192.168.3.211:4713` and the host PA
library directories on `LD_LIBRARY_PATH`. Then run the native unix tone:

```sh
tools/ps5ctl run build/ps5/pulseaudio-test-120/ps5wl-pacat.elf
tools/ps5ctl logs --port 9640 --retry 30
```

The client logs PA's actual `Negotiated SHM` / `Negotiated SHM type` verdict
rather than assuming that a unix connection uses SHM. The native client is
bounded to 30 seconds, and the daemon's acceptance watchdog requests graceful
SIGTERM then has a last-resort payload `_exit`. Every payload logs `EXIT`.
Recheck `ps5ctl ps` after the run; keep keepalive running and stop console
operations if process listing fails. A clean normal daemon stop is native
`pactl exit`. Bounded profiles have separate build/output directories and
never replace the persistent `build/ps5/pulseaudio` launcher asset.
LKL clients later use `PULSE_SERVER=tcp:10.0.2.2:4713`.

## Automated console verdict

`build/ps5/evidence/audio/20261017T220755Z-pulse/` contains the bounded pixman
run, with an unchanged resident installation:

- `tcp-info-9.log`: PC native protocol35, PA17.0, default sink `ps5`.
- `daemon-9.log:85,122`: accepted the PC60-second stereo WAV and native
  ten-second660Hz input. Both drains acknowledged; `:189` records `EXIT 0`
  after `pactl exit`.
- `native.log:8-13`: SHM negotiated **yes**, type **shared posix-shm**, playback
  completed successfully and `EXIT 0`. Optional SRB-channel setup failed, but
  named-SHM playback remained operational; it was not forced to copy mode.
- `foreground.log:4848,5040`: successful sceAudioOutOutput counters11250 and
  final11834 grains, both with **zero ring underruns** (about63.1seconds).
  `:5680-5686` records VideoOut close0, direct-memory release0 and compositor
  clean shutdown. This older diagnostic binary predates the common native
  `EXIT` marker; the driver confirms child disappearance and result0.
- `after-acceptance.log`: only expected resident keepalive105, installer88,
  Payload Manager84 and elfldr82 remain; the owned demo was stopped first.

This proves automated TCP/unix playback through the foreground AudioOut
consumer, not sound at the speakers. Listening, focus/rest, compositor-restart
reconnection and installed-app autostart acceptance remain separate checks.

