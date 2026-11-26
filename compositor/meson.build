project('ps5wl', 'c', version: '0.1.0', license: 'MIT',
  meson_version: '>=1.3', default_options: ['c_std=c11', 'warning_level=2', 'wrap_mode=nodownload'])

fs = import('fs')
add_project_arguments('-D_POSIX_C_SOURCE=200809L', '-DWLR_USE_UNSTABLE', language: 'c')
static_deps = meson.is_cross_build()
wlroots = dependency('wlroots-0.20', version: '=0.20.2', static: static_deps)
wayland_server = dependency('wayland-server', version: '>=1.24.0', static: static_deps)
xkbcommon = dependency('xkbcommon', static: static_deps)

sources = ['src/ps5wl.c', 'src/guest_pointer.c', 'src/guest_mouse.c', 'src/audio/audio.c', 'src/keyroute.c', 'src/session.c', 'src/quitprompt.c']
deps = [wlroots, wayland_server, xkbcommon, dependency('pixman-1', static: static_deps), dependency('threads')]
kernel_copy_link_args = []
ps5wl_only_link_args = []   # args for the ps5wl executable alone
process_alloc_deps = []
process_alloc_link_args = []
includes = []
census_build = get_option('alloc_site_profile') or get_option('alloc_census')
if census_build and not meson.is_cross_build()
  error('-Dalloc_site_profile / -Dalloc_census are PS5-only')
endif
if get_option('process_alloc') and not meson.is_cross_build()
  error('-Dprocess_alloc=true is PS5-only')
endif
if get_option('mesa_cache_stats') and not meson.is_cross_build()
  error('-Dmesa_cache_stats=true is PS5-only')
endif
if meson.is_cross_build()
  if get_option('videoout_only') and get_option('console_test_seconds') == 0
    error('videoout_only requires a nonzero console_test_seconds safety deadline')
  endif
  add_project_arguments('-DPS5WL_PS5', '-D__BSD_VISIBLE=1', language: 'c')
  # The statically linked gpud also needs Mesa's GL SONAME at process load;
  # the launcher installs this pinned driver next to the compositor. Do not
  # rely on a shell environment or on the cross-build sysroot on the console.
  kernel_copy_link_args += '-Wl,-rpath,/data/ps5wl'
  add_project_arguments('-DPS5WL_TEST_SECONDS=' + get_option('console_test_seconds').to_string(), language: 'c')
  add_project_arguments('-DPS5WL_LOG_PORT=' + get_option('console_log_port').to_string(), language: 'c')
  add_project_arguments('-DPS5WL_VIDEOOUT_ONLY=' + (get_option('videoout_only') ? '1' : '0'), language: 'c')
  add_project_arguments('-DPS5WL_POWER_TRACE=' + (get_option('power_trace') ? '1' : '0'), language: 'c')
  add_project_arguments('-DPS5WL_POWER=' + (get_option('power') ? '1' : '0'), language: 'c')
  add_project_arguments('-DPS5WL_PROFILE=' + (get_option('profile') ? '1' : '0'), language: 'c')
  add_project_arguments('-DPS5WL_MESA_CACHE_STATS=' + (get_option('mesa_cache_stats') ? '1' : '0'), language: 'c')
  add_project_arguments('-DPS5WL_ALLOC_SITE_PROFILE=' + (get_option('alloc_site_profile') ? '1' : '0'), language: 'c')
  add_project_arguments('-DPS5WL_ALLOC_CENSUS=' + (census_build ? '1' : '0'), language: 'c')
  add_project_arguments('-DPS5WL_PROCESS_ALLOC=' + (get_option('process_alloc') ? '1' : '0'), language: 'c')
  add_project_arguments('-DPS5WL_INPUT_CORRELATION=' + (get_option('input_correlation') ? '1' : '0'), language: 'c')
  add_project_arguments('-DPS5WL_LOG_VERBOSE=' + (get_option('log_verbose') ? '1' : '0'), language: 'c')
  add_project_arguments('-DPS5WL_FLIP_TIMING=' + (get_option('flip_timing') ? '1' : '0'),
    '-DPS5WL_IDLE_FLIP_LEAD_US=' + get_option('idle_flip_lead_us').to_string(), language: 'c')
  add_project_arguments('-DPS5WL_ZC_TRACE=' + (get_option('zc_trace') ? '1' : '0'), language: 'c')
  add_project_arguments('-DPS5WL_DISPLAY_PIPE=' + (get_option('display_pipe') ? '1' : '0'), language: 'c')
  # display_pipe.c exists only in -Ddisplay_pipe=true builds; every executable that links safety.c or zc_scanout.c needs it then
  pdisp_sources = get_option('display_pipe') ? ['src/backend/ps5/display_pipe.c'] : []
  add_project_arguments('-DPS5WL_GPU_FLEXIBLE_DELTA_MIB=' + get_option('gpu_flexible_delta_mib').to_string(),
    '-DPS5WL_VENUS_POOL_MIB=' + get_option('venus_pool_mib').to_string(),
    '-DPS5WL_GPU_DIRECT_RESERVE_MIB=' + get_option('gpu_direct_reserve_mib').to_string(), language: 'c')
  add_project_arguments('-DPS5WL_RENDERER_DEFAULT="' + get_option('ps5_renderer') + '"', language: 'c')
  add_project_arguments('-DPS5WL_RADV_DEBUG="' + get_option('radv_debug') + '"', language: 'c')
  wayland_scanner = find_program('wayland-scanner', native: true)
  zc_protocol = files('src/backend/ps5/ps5-zc-scanout.xml')
  zc_server_header = custom_target('ps5-zc-scanout-server-header',
    input: zc_protocol, output: 'ps5-zc-scanout-server-protocol.h',
    command: [wayland_scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
  zc_protocol_code = custom_target('ps5-zc-scanout-protocol-code',
    input: zc_protocol, output: 'ps5-zc-scanout-protocol.c',
    command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
  sources += [zc_server_header, zc_protocol_code]
  sources += ['src/backend/ps5/backend.c', 'src/backend/ps5/guest_clock.c', 'src/backend/ps5/renderer.c', 'src/backend/ps5/input.c',
    'src/backend/ps5/zc_scanout.c', 'src/backend/ps5/render_wait.c', 'src/backend/ps5/pad_events.c',
    'src/backend/ps5/autostart.c', 'src/backend/ps5/capture.c',
    'src/backend/ps5/safety.c', '../common/ps5log/ps5log.c', '../common/ps5log/flight.c'] + pdisp_sources
  if get_option('profile')
    sources += ['src/backend/ps5/profile_stats.c']
  endif
  if get_option('console_test_seconds') > 0
    sources += ['src/backend/ps5/fault.c']
    add_project_arguments('-fno-omit-frame-pointer', language: 'c')
  endif
  if get_option('power')
    sources += ['src/backend/ps5/power.c']
  endif
  includes += include_directories('../common/ps5log')
  cc_session = meson.get_compiler('c')
  if get_option('session')
    foreach name : ['loader_src_dir', 'core_abi_dir', 'session_boot_c']
      if get_option(name) == ''
        error('-Dsession=true needs -D' + name)
      endif
    endforeach
    add_project_arguments('-DPS5WL_SESSION=1', language: 'c')
    sources += ['src/session_ps5.c', 'src/session_ps5_sys.c', 'src/kernel_copy_sync.c',
      get_option('session_boot_c')]
    if get_option('rammap_c') == ''
      error('-Dsession=true needs -Drammap_c from the sealed core stage')
    endif
    sources += ['src/session_ps5_rammap.c', 'src/session_ps5_dumb.c', get_option('rammap_c')]
    includes += include_directories(fs.parent(get_option('rammap_c')))
    if census_build
      # --wrap rewrites only references linked into this executable, never
      # relocations already bound inside Gallium/RADV/libc shared objects.
      sources += ['src/backend/ps5/alloc_site.c', '../common/census/ps5wl_census.c', '../common/census/ps5wl_vmcensus.c']
      add_project_arguments('-fno-omit-frame-pointer', language: 'c')
    endif
    ps5wl_only_link_args += ['-Wl,--wrap=wl_display_terminate']   # every terminate call names its caller (ps5wl.c)
    # libwayland ends wl_display_run silently when epoll_wait or its timerfd re-arm fails: loop_errlog.c reports those two failures with errno
    ps5wl_only_link_args += ['-Wl,--wrap=epoll_wait', '-Wl,--wrap=timerfd_settime']
    sources += ['src/loop_errlog.c']
    # the compositor's own event loop (ps5_loop.c): ends only on a logged quit/failure, never silently inside wl_display_run, and never spins
    add_project_arguments('-DPS5WL_OWN_LOOP=1', language: 'c')
    sources += ['src/ps5_loop.c']
    # live anonymous mmaps of the executable's own code by size and caller, joined with the vmmap sample (mmap_census.c)
    ps5wl_only_link_args += ['-Wl,--wrap=mmap', '-Wl,--wrap=munmap']
    sources += ['src/mmap_census.c']
    kernel_copy_link_args = ['-Wl,--wrap=kernel_copyin,--wrap=kernel_copyout,--wrap=__crt_syscall']
    # The PS5 RADV DSO resolves process-wide admission at first BO creation.
    # Without both root exports, its allocation path fails closed.
    kernel_copy_link_args += ['-Wl,--export-dynamic-symbol=ps5wl_gpu_budget_reserve',
      '-Wl,--export-dynamic-symbol=ps5wl_gpu_budget_release',
      # Mesa's Zink (libgallium) resolves the gpud direct pool and the
      # scanout-resource hint by dlsym; without them no image is aliasable
      # and every SET_SCANOUT is refused (no copy fallback).
      '-Wl,--export-dynamic-symbol=ps5wl_venus_alloc',
      '-Wl,--export-dynamic-symbol=ps5wl_venus_free',
      '-Wl,--export-dynamic-symbol=ps5wl_venus_ready',
      '-Wl,--export-dynamic-symbol=ps5wl_scanout_wanted',
      # RADV's host-pointer import skips its per-allocation GPU grant inside a pool chunk the pool granted when it mapped it (dlsym; absent = grant as before).
      '-Wl,--export-dynamic-symbol=ps5wl_venus_gpu_granted',
      # The PS5 RADV DSO draws its BOs from the GPU balloon through these (dlsym); absent they fall back to the SDK.
      '-Wl,--export-dynamic-symbol=ps5wl_radv_dmem_alloc',
      '-Wl,--export-dynamic-symbol=ps5wl_radv_dmem_free',
      # Mesa's/the core tree's thread starters report thread begin/end here (weak reference; gpud_threads.c).
      '-Wl,--export-dynamic-symbol=ps5wl_thread_event']
    if census_build
      kernel_copy_link_args += ['-Wl,--wrap=malloc', '-Wl,--wrap=calloc',
        '-Wl,--wrap=realloc', '-Wl,--wrap=free', '-Wl,--wrap=mmap',
        '-Wl,--wrap=munmap', '-Wl,--wrap=posix_memalign', '-Wl,--wrap=aligned_alloc', '-Wl,--wrap=memalign']
      # Publish exactly the DSO event ABI in the executable's .dynsym.
      # --wrap alone affects only executable/static relocation sites.
      kernel_copy_link_args += ['-Wl,--export-dynamic-symbol=ps5wl_alloc_site_dso_event', '-Wl,--export-dynamic-symbol=ps5wl_alloc_site_dso_module']
    endif
    sources += ['src/session_start_async.c']
    loader = get_option('loader_src_dir')
    foreach f : ['ml_lib1060.c', 'phase2_router1060.c', 'phase3_module1060.c', 'firmware_profile1060.c', 'kdlsym.c', 'paging.c', 'util.c']
      sources += [loader / f]
    endforeach
    includes += include_directories(loader / 'include', loader, get_option('core_abi_dir'))
    deps += cc_session.find_library('kernel_sys')
    if get_option('boot_reserve_mib') > 0
      if get_option('donate_mib') <= get_option('boot_reserve_mib') or get_option('boot_reserve_mib') < 4
        error('-Dboot_reserve_mib needs a donation larger than the reserve and at least 4 MiB slack')
      endif
      add_project_arguments('-DPS5WL_BOOT_RESERVE_MIB=' + get_option('boot_reserve_mib').to_string(), language: 'c')
    endif
    if get_option('donate_adaptive')
      if get_option('donate_extent_mib') != 1024 or get_option('donate_mib') < 2048 or get_option('boot_reserve_mib') < 192
        error('-Ddonate_adaptive needs whole 1 GiB DMAP extents and at least 192 MiB BOOT reserve')
      endif
      add_project_arguments('-DPS5WL_DONATE_ADAPTIVE=1', language: 'c')
    endif
    if get_option('venus_direct_pool')
      if not get_option('donate_adaptive') or get_option('donate_mib') < 2048
        error('-Dvenus_direct_pool needs adaptive whole-GiB RAM donation')
      endif
      add_project_arguments('-DPS5WL_VENUS_DIRECT_POOL=1', language: 'c')
    endif
    if get_option('balloon')
      if get_option('donate_mib') < 2048 or get_option('donate_extent_mib') != 1024
        error('-Dballoon lends donated guest RAM to the GPU: it needs whole 1 GiB DMAP extents (-Ddonate_mib >= 2048, -Ddonate_extent_mib=1024)')
      endif
      add_project_arguments('-DPS5WL_BALLOON=1', '-DPS5WL_BALLOON_FLOOR_MIB=' + get_option('balloon_floor_mib').to_string(), language: 'c')
      sources += ['src/session_ps5_balloon.c', '../gpu-server/dmem/ps5wl_dmem.c']
      includes += include_directories('../gpu-server/dmem')
    endif
    if get_option('donate_mib') > 0
      if get_option('donate_c') == ''
        error('-Ddonate_mib needs -Ddonate_c (ps5wl_donate.c)')
      endif
      add_project_arguments('-DPS5WL_DONATE_MIB=' + get_option('donate_mib').to_string(),
        '-DPS5WL_DONATE_EXTENT_MIB=' + get_option('donate_extent_mib').to_string(), language: 'c')
      sources += [get_option('donate_c')]
      includes += include_directories(fs.parent(get_option('donate_c')))
    endif
  else
    sources += ['src/session_none.c']
  endif
  if census_build and not get_option('session')
    error('the allocation census needs -Dsession=true for the diagnostics worker')
  endif
  if get_option('process_alloc')
    # Executable: GNU ld --wrap rewrites references linked into this
    # ELF (compositor, wlroots, gpud/virgl/vkr statics, mimalloc excluded).
    # Mesa DSOs join only when built with deps/mesa/build.sh ps5 --process-alloc;
    # libc internals keep the SDK allocator, and the shim routes free/realloc by
    # address so their pointers stay valid. See gpu-server/DESIGN.md "Process allocator layer".
    add_project_arguments('-DPS5WL_ALLOC_ARENA_MIB=' + get_option('process_alloc_arena_mib').to_string(), language: 'c')
    sources += ['../gpu-server/alloc/ps5wl_alloc.c']
    includes += include_directories('../gpu-server/alloc')
    process_alloc_deps += dependency('mimalloc', static: true)
    # Only the payload executable gets the wrap; the standalone oracle
    # executables do not link the shim.
    if census_build
      # The census (alloc_site.c) already wraps the heap functions and serves them from the layer
      # (PS5WL_PROCESS_ALLOC); malloc_usable_size must ask the layer too.
      process_alloc_link_args += ['-Wl,--wrap=malloc_usable_size']
    else
      sources += ['../gpu-server/alloc/ps5wl_alloc_wrap.c']
      process_alloc_link_args += ['-Wl,--wrap=malloc', '-Wl,--wrap=calloc', '-Wl,--wrap=realloc',
        '-Wl,--wrap=free', '-Wl,--wrap=memalign', '-Wl,--wrap=posix_memalign',
        '-Wl,--wrap=aligned_alloc', '-Wl,--wrap=malloc_usable_size']
    endif
    # The same eight entry points, published in .dynsym for the Mesa DSOs of
    # deps/mesa/build.sh ps5 --process-alloc, whose --wrap'd allocator calls
    # (deps/mesa/ps5_alloc_dso_wrap.c) bind to them.
    foreach name : ['malloc', 'calloc', 'realloc', 'free', 'memalign', 'posix_memalign',
                    'aligned_alloc', 'malloc_usable_size']
      process_alloc_link_args += '-Wl,--export-dynamic-symbol=ps5wl_' + name
    endforeach
  endif
  cc = meson.get_compiler('c')
  # Load Gallium as a first-level payload dependency before gpud's libGL:
  # the PS5 SDK loader otherwise reaches it recursively from libGL's
  # DT_NEEDED while libGL is still being loaded. Keep the library even though
  # gpud accesses the DRI entry through libGL rather than a direct symbol.
  kernel_copy_link_args += ['-Wl,--no-as-needed', '-lgallium-26.2.0',
                            '-Wl,--as-needed']
  # The low-rate host-memory sampler reads process-wide BO accounting from
  # RADV itself; make this a direct, first-level DSO dependency and fail the
  # build rather than silently shipping a sampler with no hardware data.
  if get_option('session')
    kernel_copy_link_args += '-lvulkan'
  endif
  deps += dependency('ps5wl-gpud', static: true)
  vulkan_registry = meson.project_source_root() / '../build/mesa/sources/mesa-26.2.0/src/vulkan/registry/vk.xml'
  vulkan_trampolines = custom_target('vulkan-trampolines', input: vulkan_registry,
    output: 'vulkan-trampolines.c', capture: true,
    command: [find_program('python3'), files('tools/vulkan-trampolines.py'), '@INPUT@'])
  sources += vulkan_trampolines
  includes += include_directories('../build/mesa/sources/mesa-26.2.0/include')
  foreach lib : ['SceAgc', 'SceAgcDriver']
    deps += cc.find_library(lib)
  endforeach
  mouse_import = shared_library('SceMouse', 'src/backend/ps5/mouse-stub.c',
    c_args: ['-ffreestanding', '-fno-builtin'],
    link_args: ['-nostdlib', '-nodefaultlibs', '-nostartfiles',
      '-Wl,-soname,libSceMouse.sprx'], install: false)
  deps += declare_dependency(link_with: mouse_import)
  foreach lib : ['SceVideoOut', 'SceSystemService', 'SceUserService', 'SceKeyboard', 'ScePad', 'SceAudioOut']
    deps += cc.find_library(lib)
  endforeach
endif
if not meson.is_cross_build()
  sources += ['src/session_cmd.c']
endif
executable('ps5wl', sources, include_directories: includes,
  dependencies: deps + process_alloc_deps + [dependency('ps5wl-pulse', static: true)],
  link_args: kernel_copy_link_args + process_alloc_link_args + ps5wl_only_link_args, install: true)
if meson.is_cross_build() and get_option('session')
  # E3: 2D zero-copy GPU-access oracle (resident core fixture, no guest).
  zc2d_loader = get_option('loader_src_dir')
  executable('ps5wl-zc2d',
    ['tests/zc2d-oracle.c', 'src/backend/ps5/safety.c', pdisp_sources, '../common/ps5log/ps5log.c',
     'src/session_ps5_sys.c', 'src/kernel_copy_sync.c',
     zc2d_loader / 'ml_lib1060.c', zc2d_loader / 'phase2_router1060.c',
     zc2d_loader / 'phase3_module1060.c', zc2d_loader / 'firmware_profile1060.c',
     zc2d_loader / 'kdlsym.c', zc2d_loader / 'paging.c', zc2d_loader / 'util.c'],
    include_directories: includes + [include_directories('src/backend/ps5'),
      include_directories('../gpu-server/include')],
    dependencies: deps,
    link_args: kernel_copy_link_args + ['-lvulkan'],
    build_by_default: false)
endif
if meson.is_cross_build()
  foreach stage : [1, 2]
    executable('ps5wl-scanout-e' + stage.to_string(),
      ['tests/scanout-gpu.c', 'src/backend/ps5/renderer.c',
       'src/backend/ps5/capture.c', '../common/ps5log/ps5log.c', vulkan_trampolines],
      c_args: ['-DSCANOUT_STAGE=' + stage.to_string()],
      include_directories: includes + [include_directories('src/backend/ps5')],
      dependencies: deps)
  endforeach
  # Link RADV as the native compositor's own DT_NEEDED DSO: the foreground
  # alias diagnostic's SDK dlopen() of this library returned NULL on PS5.
  # This target has no libGL/Gallium or guest-core dependency.
  ps5_radv_dso = meson.project_source_root() / '../build/ps5/sysroot/lib/libvulkan.so.1'
  executable('ps5wl-scanout-alias',
    ['tests/scanout-oracle.c', 'src/backend/ps5/safety.c', pdisp_sources,
      '../common/ps5log/ps5log.c', '../gpu-server/core/gpu_budget.c'],
    include_directories: includes + [
      include_directories('src/backend/ps5'),
      include_directories('../common/ps5log'),
      include_directories('../gpu-server/include'),
      include_directories('../build/mesa/sources/mesa-26.2.0/src/vulkan/util'),
      include_directories('../build/ps5/sysroot/include/wlroots-0.20'),
      include_directories('../build/ps5/sysroot/include/pixman-1')],
    dependencies: [dependency('threads'), wayland_server,
      cc.find_library('kernel_sys'), cc.find_library('SceVideoOut'),
      cc.find_library('SceSystemService'), declare_dependency(link_with: mouse_import)],
    link_args: [ps5_radv_dso, '-Wl,-rpath,/data/ps5wl',
      '-Wl,--export-dynamic-symbol=ps5wl_gpu_budget_reserve',
      '-Wl,--export-dynamic-symbol=ps5wl_gpu_budget_release'],
    # safety.c's watchdog references the session's boot halt: the standalone
    # oracles exist only in the non-session configuration.
    build_by_default: not get_option('session'))
  # E2: the real in-process gpud (vrend/Zink) exporter against a separate
  # importer device; the same Mesa/gpud DSO set and exports as the session ELF.
  executable('ps5wl-zink-export',
    ['tests/zink-export-oracle.c', 'src/backend/ps5/safety.c', pdisp_sources, '../common/ps5log/ps5log.c',
      'src/backend/ps5/renderer.c', 'src/backend/ps5/zc_scanout.c', zc_server_header,
      zc_protocol_code, vulkan_trampolines],
    include_directories: includes + [
      include_directories('src/backend/ps5'),
      include_directories('../common/ps5log'),
      include_directories('../gpu-server/include'),
      include_directories('../build/mesa/sources/mesa-26.2.0/src/vulkan/util'),
      include_directories('../build/ps5/sysroot/include/wlroots-0.20'),
      include_directories('../build/ps5/sysroot/include/pixman-1')],
    dependencies: deps + [dependency('threads'), wayland_server,
      cc.find_library('kernel_sys'), cc.find_library('SceVideoOut'),
      cc.find_library('SceSystemService')],
    link_args: ['-Wl,--no-as-needed', '-lgallium-26.2.0', '-Wl,--as-needed',
      ps5_radv_dso, '-Wl,-rpath,/data/ps5wl',
      '-Wl,--export-dynamic-symbol=ps5wl_gpu_budget_reserve',
      '-Wl,--export-dynamic-symbol=ps5wl_gpu_budget_release',
      '-Wl,--export-dynamic-symbol=ps5wl_venus_alloc',
      '-Wl,--export-dynamic-symbol=ps5wl_venus_free',
      '-Wl,--export-dynamic-symbol=ps5wl_venus_ready',
      '-Wl,--export-dynamic-symbol=ps5wl_scanout_wanted'],
    build_by_default: not get_option('session'))
endif
if not meson.is_cross_build()
  executable('registry-dump', 'tests/registry-dump.c',
    dependencies: dependency('wayland-client', version: '>=1.24.0'))
  capture_test = executable('capture-test',
    ['tests/capture.c', 'src/backend/ps5/capture.c', '../common/ps5log/ps5log.c'],
    include_directories: include_directories('src/backend/ps5', '../common/ps5log'),
    dependencies: [wlroots, wayland_server, dependency('threads')])
  tiling_test = executable('tiling-test', 'tests/tiling.c',
    include_directories: include_directories('src/backend/ps5'))
  test('tiling-bounds', tiling_test)
  keyroute_test = executable('keyroute-test', ['tests/keyroute.c', 'src/keyroute.c'], dependencies: [xkbcommon])
  test('keyroute', keyroute_test)
  guest_clock_test = executable('guest-clock-test',
    ['tests/guest_clock.c', 'src/backend/ps5/guest_clock.c'])
  test('guest-clock', guest_clock_test)
  guest_pointer_test = executable('guest-pointer-test',
    ['tests/guest_pointer.c', 'src/guest_pointer.c'])
  test('guest-pointer', guest_pointer_test)
  guest_mouse_test = executable('guest-mouse-test',
    ['tests/guest_mouse.c', 'src/guest_mouse.c'], dependencies: [cc.find_library('m', required: false)])
  test('guest-mouse', guest_mouse_test)
  safety_marker_test = executable('ps5-safety-marker-test',
    ['tests/safety-marker.c'], include_directories: include_directories('src/backend/ps5'),
    dependencies: [wlroots, wayland_server])
  test('ps5-safety-marker', safety_marker_test)
  pad_events_test = executable('pad-events-test',
    ['tests/pad_events.c', 'src/backend/ps5/pad_events.c'])
  test('ps5-pad-events', pad_events_test)
  render_wait_test = executable('render-wait-test', ['tests/render-wait-host.c', 'src/backend/ps5/render_wait.c'],
    include_directories: include_directories('src/backend/ps5'), dependencies: [wayland_server, dependency('threads')])
  test('ps5-render-wait', render_wait_test, timeout: 60, is_parallel: false) # timing test: needs an otherwise idle core
  profile_stats_test = executable('profile-stats-test',
    ['tests/profile_stats.c', 'src/backend/ps5/profile_stats.c'])
  test('ps5-profile-stats', profile_stats_test)
  alloc_site_dso = shared_module('alloc-site-dso', 'tests/alloc-site-dso.c')
  alloc_site_dso_host = executable('alloc-site-dso-host',
    ['tests/alloc-site-dso-host.c', 'src/backend/ps5/alloc_site.c'],
    c_args: ['-D_GNU_SOURCE'],
    dependencies: [wlroots, dependency('threads')],
    link_args: ['-Wl,--export-dynamic-symbol=ps5wl_alloc_site_dso_event',
      '-Wl,--wrap=malloc', '-Wl,--wrap=calloc', '-Wl,--wrap=realloc',
      '-Wl,--wrap=free', '-Wl,--wrap=mmap', '-Wl,--wrap=munmap'])
  test('ps5-alloc-site-dso-host', alloc_site_dso_host,
    args: [alloc_site_dso], timeout: 30)
  thread_profile_test = executable('thread-profile-test', 'tests/profile_thread.c',
    include_directories: include_directories('../common/ps5log'))
  test('ps5-profile-thread', thread_profile_test)
  keyboard_state_test = executable('keyboard-state-test', 'tests/keyboard-state.c')
  test('keyboard-state', keyboard_state_test)
  prompt_test = executable('quitprompt-test', ['tests/quitprompt.c', 'src/quitprompt.c'],
    dependencies: [wlroots, wayland_server, xkbcommon])
  test('quitprompt', prompt_test)
  session_test = executable('session-test', ['tests/session.c', 'src/session.c'], dependencies: [wlroots, wayland_server])
  test('session', session_test, timeout: 30)
  session_halt_refusal = executable('session-halt-refusal-test',
    ['tests/session-halt-refusal.c', 'src/session.c'],
    c_args: ['-DPS5WL_PS5'], dependencies: [wlroots, wayland_server])
  test('session-halt-refusal', session_halt_refusal)
  kernel_copy_test = executable('kernel-copy-sync-test',
    ['tests/kernel-copy-sync.c', 'src/kernel_copy_sync.c'],
    dependencies: [dependency('threads')])
  test('kernel-copy-sync', kernel_copy_test)
  safety_phase_test = executable('safety-phase-test', 'tests/safety-phase.c')
  test('safety-session-phase', safety_phase_test)
  g17_replay = executable('session-g17-replay',
    ['tests/session-g17-replay.c', 'src/session.c', 'src/session_start_async.c'],
    dependencies: [wlroots, wayland_server, dependency('threads')])
  g17_logs = meson.project_source_root() / 'tests/fixtures'
  test('session-g17-diag-replay', g17_replay,
    args: [g17_logs / 'g17-k64-diag-compositor.log', 'diag'], timeout: 15)
  test('session-g17-audio-replay', g17_replay,
    args: [g17_logs / 'g17-k64-audio-compositor.log', 'audio'], timeout: 15)
  test('session-g17-safe-replay', g17_replay,
    args: [g17_logs / 'g17-k64-safe-compositor.log', 'safe'], timeout: 15)
  vk_xml = meson.project_source_root() / '../build/host/sources/wlroots-0.20.2/protocol/virtual-keyboard-unstable-v1.xml'
  scanner = find_program('wayland-scanner')
  vk_header = custom_target('vk-client-header', input: vk_xml, output: 'virtual-keyboard-unstable-v1-client-protocol.h',
    command: [scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
  vk_code = custom_target('vk-code', input: vk_xml, output: 'virtual-keyboard-unstable-v1-protocol.c',
    command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
  keys_client = executable('keys-client', ['tests/keys-client.c', vk_header, vk_code],
    dependencies: [dependency('wayland-client', version: '>=1.24.0'), xkbcommon])
  wp_dir = meson.project_source_root() / '../build/host/sources/wayland-protocols-1.47'
  wlr_dir = meson.project_source_root() / '../build/host/sources/wlroots-0.20.2/protocol'
  gs_xmls = [wp_dir / 'stable/xdg-shell/xdg-shell.xml', wp_dir / 'stable/presentation-time/presentation-time.xml',
    wp_dir / 'unstable/relative-pointer/relative-pointer-unstable-v1.xml', wp_dir / 'unstable/pointer-constraints/pointer-constraints-unstable-v1.xml',
    wlr_dir / 'wlr-virtual-pointer-unstable-v1.xml']
  gs_sources = ['tests/gamescope-protocols.c']
  gs_protocols = []
  foreach xml : gs_xmls
    base = fs.stem(xml)
    gs_protocols += custom_target(base + '-client-header', input: xml, output: base + '-client-protocol.h',
      command: [scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
    gs_protocols += custom_target(base + '-code', input: xml, output: base + '-protocol.c',
      command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
  endforeach
  gs_sources += gs_protocols
  pointer_client = executable('pointer-client', ['tests/pointer-client.c'] + gs_protocols,
    dependencies: [dependency('wayland-client', version: '>=1.24.0')])
  guest_window_client = executable('guest-window-client', ['tests/guest-window-client.c'] + gs_protocols,
    dependencies: [dependency('wayland-client', version: '>=1.24.0')])
  gs_client = executable('gamescope-protocols', gs_sources,
    dependencies: [dependency('wayland-client', version: '>=1.24.0'), meson.get_compiler('c').find_library('m')])
  test('capture-png', find_program('python3'),
    args: [files('tests/capture.py'), capture_test], timeout: 15)
endif
