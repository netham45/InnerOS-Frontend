project('ps5wl', 'c', version: '0.1.0', license: 'MIT',
  meson_version: '>=1.3', default_options: ['c_std=c11', 'warning_level=2', 'wrap_mode=nodownload'])

fs = import('fs')
cc = meson.get_compiler('c')
add_project_arguments('-D_POSIX_C_SOURCE=200809L', '-DWLR_USE_UNSTABLE', language: 'c')
# The identity line (src/build_identity.h): which frontend and kernel this executable is.
add_project_arguments('-DPS5WL_BUILD_VERSION="' + get_option('build_version') + '"', '-DPS5WL_BUILD_COMMIT="' + get_option('build_commit') + '"',
  '-DPS5WL_CORE_TAG="' + get_option('core_tag') + '"', '-DPS5WL_CORE_BLOB_SHA="' + get_option('core_blob_sha') + '"', language: 'c')
static_deps = meson.is_cross_build()
wlroots = dependency('wlroots-0.20', version: '=0.20.2', static: static_deps)
wayland_server = dependency('wayland-server', version: '>=1.24.0', static: static_deps)
xkbcommon = dependency('xkbcommon', static: static_deps)

sources = ['src/ps5wl.c', 'src/guest_pointer.c', 'src/guest_mouse.c', 'src/audio/audio.c', 'src/keyroute.c', 'src/session.c', 'src/session_thread.c', 'src/thread_hb.c', 'src/runtime.c', 'src/quitprompt.c', 'src/manager_page.c']
deps = [wlroots, wayland_server, xkbcommon, dependency('pixman-1', static: static_deps), dependency('threads')]
pulse = dependency('ps5wl-pulse', static: true)
kernel_copy_link_args = []
ps5wl_only_link_args = []   # args for the ps5wl executable alone
ps5_install_rpath = ''
includes = []
if get_option('mesa_cache_stats') and not meson.is_cross_build()
  error('-Dmesa_cache_stats=true is PS5-only')
endif
pf_sources = []
if get_option('pf_capture')
  if not meson.is_cross_build()
    error('pf_capture is PS5-only')
  endif
  add_project_arguments('-DPS5WL_PF=1', language: 'c')
  pf_sources += ['../common/ps5log/pf.c', '../common/ps5log/gasp.c']
  ps5wl_only_link_args += '-Wl,--export-dynamic-symbol=ps5pf_now_ns'
  ps5wl_only_link_args += '-Wl,--export-dynamic-symbol=ps5pf_ns_from_tsc'
  ps5wl_only_link_args += '-Wl,--export-dynamic-symbol=ps5pf_sample_contains'
  ps5wl_only_link_args += '-Wl,--export-dynamic-symbol=ps5pf_thread_cpu_tick'
endif
if meson.is_cross_build()
  # RADV resolves the compositor's logger from its shared object at runtime.
  ps5wl_only_link_args += '-Wl,--export-dynamic-symbol=ps5log'
  data_root = get_option('data_root')
  lib_dir = data_root == '/data/ps5wl' ? data_root : data_root / 'lib'
  if pulse.get_variable(pkgconfig: 'ps5wl_data_root', default_value: '/data/ps5wl') != data_root
    error('The PulseAudio archive uses a different PS5WL_DATA_ROOT; rebuild it first')
  endif
  ps5_runpath = '-Wl,-rpath,' + lib_dir
  ps5_install_rpath = lib_dir
  add_project_arguments('-DPS5WL_DATA_ROOT="' + data_root + '"', language: 'c')
  if get_option('videoout_only') and get_option('console_test_seconds') == 0
    error('videoout_only requires a nonzero console_test_seconds safety deadline')
  endif
  add_project_arguments('-DPS5WL_PS5', '-D__BSD_VISIBLE=1', language: 'c')
  # The statically linked gpud also needs Mesa's GL SONAME at process load;
  # the launcher installs this pinned driver next to the compositor. Do not
  # rely on a shell environment or on the cross-build sysroot on the console.
  kernel_copy_link_args += ps5_runpath
  add_project_arguments('-DPS5WL_TEST_SECONDS=' + get_option('console_test_seconds').to_string(), language: 'c')
  add_project_arguments('-DPS5WL_LOG_PORT=' + get_option('console_log_port').to_string(), language: 'c')
  add_project_arguments('-DPS5WL_VIDEOOUT_ONLY=' + (get_option('videoout_only') ? '1' : '0'), language: 'c')
  add_project_arguments('-DPS5WL_POWER_TRACE=' + (get_option('power_trace') ? '1' : '0'), language: 'c')
  add_project_arguments('-DPS5WL_POWER=' + (get_option('power') ? '1' : '0'), language: 'c')
  add_project_arguments('-DPS5WL_PROFILE=' + (get_option('profile') ? '1' : '0'), language: 'c')
  add_project_arguments('-DPS5WL_PROFILING=' + (get_option('profiling') ? '1' : '0'), language: 'c')
  add_project_arguments('-DPS5WL_MESA_CACHE_STATS=' + (get_option('mesa_cache_stats') ? '1' : '0'), language: 'c')
  add_project_arguments('-DPS5WL_INPUT_CORRELATION=' + (get_option('input_correlation') ? '1' : '0'), language: 'c')
  add_project_arguments('-DPS5WL_ALLOC_CENSUS=' + (get_option('alloc_census') ? '1' : '0'), '-DPS5WL_PROCESS_ALLOC=0', language: 'c')
  add_project_arguments('-DPS5WL_LOG_VERBOSE=' + (get_option('log_verbose') ? '1' : '0'), language: 'c')
  add_project_arguments('-DPS5WL_FLIP_TIMING=' + (get_option('flip_timing') ? '1' : '0'), language: 'c')
  add_project_arguments('-DPS5WL_ZC_TRACE=' + (get_option('zc_trace') ? '1' : '0'), language: 'c')
  add_project_arguments('-DPS5WL_DISPLAY_PIPE=' + (get_option('display_pipe') ? '1' : '0'), language: 'c')
  # display_pipe.c exists only in -Ddisplay_pipe=true builds; every executable that links safety.c or zc_scanout.c needs it then
  pdisp_sources = get_option('display_pipe') ? ['src/backend/ps5/display_pipe.c'] : []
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
    'src/backend/ps5/zc_scanout.c', 'src/backend/ps5/direct_scanout.c', 'src/backend/ps5/shown_pointer.c', 'src/backend/ps5/render_wait.c', 'src/backend/ps5/pad_events.c', 'src/backend/ps5/guest_lane.c',
    'src/backend/ps5/sysevent.c', 'src/backend/ps5/video_recover.c',
    'src/backend/ps5/autostart.c', 'src/backend/ps5/capture.c', 'src/backend/ps5/display_thread.c', 'src/backend/ps5/import_service.c', 'src/backend/ps5/dmabuf_ready.c',
    'src/backend/ps5/safety.c', 'src/backend/ps5/native_cpu.c', 'src/backend/ps5/hcpu.c',
    '../common/ps5log/ps5log.c', 'src/fe_beacon.c'] + pdisp_sources + pf_sources
  sources += ['src/backend/ps5/profile_stats.c']
  if get_option('console_test_seconds') > 0
    sources += ['src/backend/ps5/fault.c']
    add_project_arguments('-fno-omit-frame-pointer', language: 'c')
  endif
  if get_option('power')
    sources += ['src/backend/ps5/power.c']
  endif
  includes += include_directories('../common/ps5log')
  cc_session = meson.get_compiler('c')
  if get_option('pf_capture') and not get_option('session')
    sources += ['src/loop_errlog.c']
    ps5wl_only_link_args += ['-Wl,--wrap=epoll_wait', '-Wl,--wrap=timerfd_settime']
  endif
  if get_option('session')
    foreach name : ['loader_src_dir', 'core_abi_dir', 'session_boot_c']
      if get_option(name) == ''
        error('-Dsession=true needs -D' + name)
      endif
    endforeach
    add_project_arguments('-DPS5WL_SESSION=1', language: 'c')
    sources += ['src/session_ps5.c', 'src/guest_run.c', 'src/session_ps5_sys.c', 'src/kernel_copy_sync.c', 'src/fd_census.c',
      get_option('session_boot_c')]
    if get_option('rammap_c') == ''
      error('-Dsession=true needs -Drammap_c from the sealed core stage')
    endif
    sources += ['src/session_ps5_rammap.c', 'src/session_ps5_dumb.c', get_option('rammap_c')]
    # every thread this executable creates registers with gpud's stall registry (fatal-signal wait report, stall sampler): thread_register.c
    sources += ['src/backend/ps5/thread_register.c']
    ps5wl_only_link_args += ['-Wl,--wrap=pthread_create']
    # The process heap (flexible memory, then guest pages): without it every block would be the SDK allocator's, whose pages are wired from domain 0.
    # --wrap rewrites only references linked into this executable (compositor, wlroots, libwayland, pixman, gpud, vrend), never
    # relocations already bound inside the Mesa shared objects or libc.
    # ps5wl_census.c also holds the module table that the fatal handler names code addresses with; its ledger is compiled in only with alloc_census.
    sources += ['src/backend/ps5/alloc_site.c', '../common/census/ps5wl_census.c', 'src/mmap_census.c',
      '../common/bigheap/ps5wl_bigheap.c', '../common/bigheap/ps5wl_bigheap_ps5.c', '../common/bigheap/ps5wl_heap_route.c', '../common/bigheap/ps5wl_slab.c']
    includes += include_directories('../common/census', '../common/bigheap')
    add_project_arguments('-fno-omit-frame-pointer', language: 'c')   # the fatal handler walks frames
    ps5wl_only_link_args += ['-Wl,--wrap=malloc', '-Wl,--wrap=calloc', '-Wl,--wrap=realloc', '-Wl,--wrap=free', '-Wl,--wrap=malloc_usable_size',
      '-Wl,--wrap=mmap', '-Wl,--wrap=munmap', '-Wl,--wrap=posix_memalign', '-Wl,--wrap=aligned_alloc', '-Wl,--wrap=memalign',
      '-Wl,--export-dynamic-symbol=ps5wl_malloc', '-Wl,--export-dynamic-symbol=ps5wl_calloc', '-Wl,--export-dynamic-symbol=ps5wl_realloc',
      '-Wl,--export-dynamic-symbol=ps5wl_free', '-Wl,--export-dynamic-symbol=ps5wl_posix_memalign', '-Wl,--export-dynamic-symbol=ps5wl_aligned_alloc',
      '-Wl,--export-dynamic-symbol=ps5wl_memalign', '-Wl,--export-dynamic-symbol=ps5wl_malloc_usable_size',
      '-Wl,--export-dynamic-symbol=ps5wl_guest_block_alloc', '-Wl,--export-dynamic-symbol=ps5wl_guest_block_free',
      '-Wl,--export-dynamic-symbol=ps5wl_cxx_new', '-Wl,--export-dynamic-symbol=ps5wl_free_owned']
    if get_option('alloc_census')
      sources += ['../common/census/ps5wl_heap_account.c']
      ps5wl_only_link_args += ['-Wl,--export-dynamic-symbol=ps5wl_alloc_site_dso_event', '-Wl,--export-dynamic-symbol=ps5wl_alloc_site_dso_module']
    endif
    includes += include_directories(fs.parent(get_option('rammap_c')))
    ps5wl_only_link_args += ['-Wl,--wrap=wl_display_terminate']   # every terminate call names its caller (ps5wl.c)
    # libwayland ends wl_display_run silently when epoll_wait or its timerfd re-arm fails: loop_errlog.c reports those two failures with errno
    ps5wl_only_link_args += ['-Wl,--wrap=epoll_wait', '-Wl,--wrap=timerfd_settime']
    sources += ['src/loop_errlog.c']
    # the compositor's own event loop (ps5_loop.c): ends only on a logged quit/failure, never silently inside wl_display_run, and never spins
    add_project_arguments('-DPS5WL_OWN_LOOP=1', language: 'c')
    sources += ['src/ps5_loop.c']
    kernel_copy_link_args += '-Wl,--wrap=kernel_copyin,--wrap=kernel_copyout,--wrap=__crt_syscall'
    kernel_copy_link_args += [
      # Mesa's Zink (libgallium) resolves the scanout-resource hint by dlsym;
      # without it every SET_SCANOUT is refused (no copy fallback).
      '-Wl,--export-dynamic-symbol=ps5wl_scanout_wanted',
      # Mesa's/the core tree's thread starters report thread begin/end here and take pooled direct-memory stacks (weak references; gpud_threads.c).
      '-Wl,--export-dynamic-symbol=ps5wl_thread_event',
      '-Wl,--export-dynamic-symbol=ps5wl_thread_create',
      '-Wl,--export-dynamic-symbol=ps5wl_thread_join',
      '-Wl,--export-dynamic-symbol=ps5wl_thread_adopt',
      # RADV's sync wait lets go of gpud's renderer lock for its length (Mesa 0144; weak references; vtest.c, gpud_renderer_wait.h).
      '-Wl,--export-dynamic-symbol=ps5wl_gpud_renderer_wait_begin',
      '-Wl,--export-dynamic-symbol=ps5wl_gpud_renderer_wait_end',
      # Mesa's PS5 RADV winsys and Zink bind gpud's guest-page arena, storage hand-off, host-pointer import/retire notes and the page-table room check weakly
      # (gpu-server/include/ps5wl_gpu_guest.h).
      '-Wl,--export-dynamic-symbol=ps5wl_arena_alloc',
      '-Wl,--export-dynamic-symbol=ps5wl_arena_free',
      '-Wl,--export-dynamic-symbol=ps5wl_arena_device',
      '-Wl,--export-dynamic-symbol=ps5wl_storage_take',
      '-Wl,--export-dynamic-symbol=ps5wl_storage_probe',
      '-Wl,--export-dynamic-symbol=ps5wl_host_pointer_imported',
      '-Wl,--export-dynamic-symbol=ps5wl_host_pointer_retired',
      '-Wl,--export-dynamic-symbol=ps5wl_gpu_map_room',
      '-Wl,--export-dynamic-symbol=ps5wl_gl_trim_register']
    sources += ['src/session_start_async.c']
    loader = get_option('loader_src_dir')
    foreach f : ['ml_lib1060.c', 'phase2_router1060.c', 'phase3_module1060.c', 'firmware_profile1060.c', 'kdlsym.c', 'paging.c', 'util.c', 'loader_fw_table.c']
      sources += [loader / f]
    endforeach
    includes += include_directories(loader / 'include', loader, get_option('core_abi_dir'))
    deps += cc_session.find_library('kernel_sys')
    if get_option('donate')
      if get_option('donate_c') == ''
        error('-Ddonate needs -Ddonate_c (ps5wl_donate.c)')
      endif
      # Not sizes: the donation is sized at start from the free pool (session_ps5.c ps5_donate_dmap).  These are the compile-time contract of the
      # session code and the core's boot recipe (ps5wl_boot_core.c): a donated BOOT in whole 1 GiB extents (the DMAP view), with the core's
      # page-table reserve kept inside the donation (the recipe sizes the reserve; a nonzero value only says there is one).
      add_project_arguments('-DPS5WL_DONATE_MIB=1024', '-DPS5WL_DONATE_EXTENT_MIB=1024', '-DPS5WL_BOOT_RESERVE_MIB=192', language: 'c')
      sources += [get_option('donate_c')]
      includes += include_directories(fs.parent(get_option('donate_c')))
    endif
  else
    sources += ['src/session_none.c']
  endif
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
  mbus_import = shared_library('SceMbus', 'src/backend/ps5/mbus-stub.c',
    c_args: ['-ffreestanding', '-fno-builtin'],
    link_args: ['-nostdlib', '-nodefaultlibs', '-nostartfiles',
      '-Wl,-soname,libSceMbus.sprx'], install: false)
  deps += declare_dependency(link_with: mbus_import)
  foreach lib : ['SceVideoOut', 'SceSystemService', 'SceUserService', 'SceKeyboard', 'ScePad', 'SceAudioOut']
    deps += cc.find_library(lib)
  endforeach
endif
if not meson.is_cross_build()
  sources += ['src/session_cmd.c']
endif
executable('ps5wl', sources, include_directories: includes,
  dependencies: deps + [pulse],
  link_args: kernel_copy_link_args + ps5wl_only_link_args,
  install_rpath: ps5_install_rpath,
  install: true)
if not meson.is_cross_build()
  # Host test of the renderer-loss recovery (tests/renderer-lost.py): the whole compositor in one translation unit with the test's renderer constructors,
  # and the LD_PRELOAD shim that makes the first VkDevice lost. Neither is built by default.
  renderer_lost_sources = []
  foreach source : sources
    if source != 'src/ps5wl.c'
      renderer_lost_sources += source
    endif
  endforeach
  executable('renderer-lost-test', ['tests/renderer-lost.c'] + renderer_lost_sources, include_directories: includes,
    dependencies: deps + [pulse, dependency('vulkan')], build_by_default: false)
  shared_library('renderer-lost-vk', 'tests/renderer-lost-vk.c',
    dependencies: [dependency('vulkan').partial_dependency(compile_args: true), cc.find_library('dl')], build_by_default: false)
endif
if meson.is_cross_build()
  foreach stage : [1, 2]
    executable('ps5wl-scanout-e' + stage.to_string(),
      ['tests/scanout-gpu.c', 'src/backend/ps5/renderer.c',
       'src/backend/ps5/capture.c', '../common/ps5log/ps5log.c', vulkan_trampolines] + pf_sources,
      c_args: ['-DSCANOUT_STAGE=' + stage.to_string()],
      include_directories: includes + [include_directories('src/backend/ps5')],
      dependencies: deps)
  endforeach
  # Link RADV as the native compositor's own DT_NEEDED DSO: the foreground
  # alias diagnostic's SDK dlopen() of this library returned NULL on PS5.
  # This target has no libGL/Gallium or guest-core dependency.
  ps5_radv_dso = meson.project_source_root() / '../build/ps5/sysroot/lib/libvulkan.so.1'
  occlusion_glslang = find_program('glslangValidator', 'glslang', native: true)
  occlusion_shaders = []
  foreach stage : ['vert', 'frag']
    occlusion_shaders += custom_target('radv-occlusion-' + stage,
      input: 'tests/radv-occlusion.' + stage,
      output: 'radv-occlusion-' + stage + '.h',
      command: [occlusion_glslang, '-V', '--vn', 'radv_occlusion_' + stage, '-o', '@OUTPUT@', '@INPUT@'])
  endforeach
  executable('ps5wl-radv-occlusion',
    ['tests/radv-occlusion.c', '../common/ps5log/ps5log.c'] + occlusion_shaders,
    include_directories: includes + [include_directories('src/backend/ps5', '../common/ps5log')],
    dependencies: [dependency('threads'), wlroots, wayland_server, cc.find_library('kernel_sys'),
      cc.find_library('SceSystemService')],
    link_args: [ps5_radv_dso, ps5_runpath],
    build_by_default: false)
  executable('ps5wl-scanout-alias',
    ['tests/scanout-oracle.c', 'src/backend/ps5/safety.c', pdisp_sources,
      '../common/ps5log/ps5log.c'] + pf_sources,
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
    link_args: [ps5_radv_dso, ps5_runpath],
    # safety.c's watchdog references the session's boot halt: the standalone
    # oracles exist only in the non-session configuration.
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
  flip_pacing_test = executable('flip-pacing-test', 'tests/flip-pacing.c',
    include_directories: include_directories('src/backend/ps5'))
  test('ps5-flip-pacing', flip_pacing_test)
  video_mode_test = executable('video-mode-test', 'tests/video-mode.c',
    include_directories: include_directories('src/backend/ps5'))
  test('ps5-video-mode', video_mode_test)
  fd_census_test = executable('fd-census-test', ['tests/fd-census.c', 'src/fd_census.c'])
  test('fd-census', fd_census_test)
  # S8/S11: the frontend beacon and its ledgers, the deep snapshot's triggers, and the guest scripts against a synthetic /proc (mawk and busybox awk)
  fe_beacon_test = executable('fe-beacon-test', ['tests/fe-beacon.c', 'src/fe_beacon.c', '../common/ps5log/ps5log.c'],
    include_directories: include_directories('src', '../common/ps5log'),
    dependencies: [dependency('threads'), cc.find_library('dl', required: false)], export_dynamic: true)
  test('fe-beacon', fe_beacon_test)
  deep_trigger_test = executable('deep-trigger-test', 'tests/deep-trigger.c', dependencies: [dependency('threads')])
  test('deep-trigger', deep_trigger_test)
  test('guest-sampler', find_program('sh'), args: [files('tests/guest-sampler.sh')], timeout: 120)
  guest_run_test = executable('guest-run-test', ['tests/guest-run.c', 'src/guest_run.c'], dependencies: [dependency('threads')])
  test('guest-run', guest_run_test, timeout: 30)
  keyroute_test = executable('keyroute-test', ['tests/keyroute.c', 'src/keyroute.c'], dependencies: [xkbcommon])
  test('keyroute', keyroute_test)
  # the wave PCs of a GPU hang capture and the code windows the compositor logs for them
  gpuhang_pc_test = executable('gpuhang-pc-test', 'tests/gpuhang-pc.c', include_directories: include_directories('src'))
  test('gpuhang-pc', gpuhang_pc_test)
  test('gpuhang-pc-sink', find_program('python3'), args: [files('tests/gpuhang-pc-sink.py')], timeout: 120)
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
  guest_lane_test = executable('guest-lane-test',
    ['tests/guest-lane.c', 'src/backend/ps5/guest_lane.c', 'src/backend/ps5/pad_events.c', 'src/guest_mouse.c', 'src/keyroute.c'],
    include_directories: include_directories('src/backend/ps5'), dependencies: [xkbcommon, cc.find_library('m', required: false)])
  test('ps5-guest-lane', guest_lane_test)
  display_id_test = executable('display-id-test', 'tests/display-id.c')
  test('ps5-display-id', display_id_test)
  input_latency_test = executable('input-latency-test', 'tests/input-latency.c', dependencies: [dependency('threads')])
  test('ps5-input-latency', input_latency_test)
  display_thread_test = executable('display-thread-test', ['tests/display-thread-host.c', 'src/backend/ps5/display_thread.c', 'src/thread_hb.c'],
    include_directories: include_directories('src/backend/ps5'), dependencies: [dependency('threads')])
  test('ps5-display-thread', display_thread_test, timeout: 60, is_parallel: false)   # timing test
  direct_scanout_test = executable('direct-scanout-test', ['tests/direct-scanout-host.c', 'src/backend/ps5/direct_scanout.c'],
    include_directories: include_directories('src/backend/ps5'))
  test('ps5-direct-scanout', direct_scanout_test, timeout: 30)
  shown_pointer_test = executable('shown-pointer-test', ['tests/shown-pointer.c', 'src/backend/ps5/shown_pointer.c'],
    include_directories: include_directories('src/backend/ps5'), dependencies: [dependency('threads')])
  test('ps5-shown-pointer', shown_pointer_test, timeout: 30)
  import_service_test = executable('import-service-test', ['tests/import-service-host.c', 'src/backend/ps5/import_service.c', 'src/thread_hb.c'],
    include_directories: include_directories('src/backend/ps5'), dependencies: [dependency('threads')])
  test('ps5-import-service', import_service_test, timeout: 30)
  dmabuf_ready_test = executable('dmabuf-ready-test', ['tests/dmabuf-ready-host.c', 'src/backend/ps5/dmabuf_ready.c', 'src/thread_hb.c'],
    include_directories: include_directories('src/backend/ps5'), dependencies: [dependency('threads')])
  test('ps5-dmabuf-ready', dmabuf_ready_test, timeout: 30)
  thread_hb_test = executable('thread-hb-test', ['tests/thread-hb-host.c', 'src/thread_hb.c'],
    include_directories: include_directories('src'), dependencies: [dependency('threads')])
  test('thread-hb', thread_hb_test, timeout: 30)
  render_wait_test = executable('render-wait-test', ['tests/render-wait-host.c', 'src/backend/ps5/render_wait.c', 'src/thread_hb.c'],
    include_directories: include_directories('src/backend/ps5'), dependencies: [wayland_server, dependency('threads')])
  test('ps5-render-wait', render_wait_test, timeout: 60, is_parallel: false) # timing test: needs an otherwise idle core
  profile_stats_test = executable('profile-stats-test',
    ['tests/profile_stats.c', 'src/backend/ps5/profile_stats.c'])
  test('ps5-profile-stats', profile_stats_test)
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
  # The session thread over the real session state machine, with a "wlroots thread" stalled for seconds (tests/session-thread-host.sh runs it under ThreadSanitizer).
  session_thread_test = executable('session-thread-test', ['tests/session-thread-host.c', 'src/session_thread.c', 'src/session.c', 'src/thread_hb.c'],
    include_directories: include_directories('src'), dependencies: [wlroots, wayland_server, dependency('threads')])
  test('session-thread', session_thread_test, timeout: 60)
  runtime_test = executable('session-runtime-test', ['tests/session-runtime.c', 'src/runtime.c'])
  test('session-runtime', runtime_test)
  session_halt_refusal = executable('session-halt-refusal-test',
    ['tests/session-halt-refusal.c', 'src/session.c'],
    c_args: ['-DPS5WL_PS5'], dependencies: [wlroots, wayland_server])
  test('session-halt-refusal', session_halt_refusal)
  kernel_copy_test = executable('kernel-copy-sync-test',
    ['tests/kernel-copy-sync.c', 'src/kernel_copy_sync.c'],
    dependencies: [dependency('threads')])
  test('kernel-copy-sync', kernel_copy_test)
  # The patched renderer on lavapipe as the console drives it: borrowed instance, host-memory targets, no descriptors. One pass for every target (no blend image of
  # the size of the screen), and the values a client sends are the values on the screen. The executable's vk* come before the loader's for wlroots too.
  lavapipe = '/usr/lib/x86_64-linux-gnu/libvulkan_lvp.so'
  if fs.exists(lavapipe)
    vulkan_host_test = executable('vulkan-host-test', ['tests/vulkan-host.c', 'src/backend/ps5/renderer.c', '../common/ps5log/ps5log.c',
      custom_target('host-vulkan-trampolines', input: '/usr/share/vulkan/registry/vk.xml', output: 'host-vulkan-trampolines.c', capture: true,
        command: [find_program('python3'), files('tools/vulkan-trampolines.py'), '@INPUT@'])],
      include_directories: include_directories('src/backend/ps5', '../common/ps5log', '../gpu-server/include'),
      dependencies: [wlroots, wayland_server, dependency('pixman-1'), dependency('threads'), cc.find_library('dl')],
      export_dynamic: true, override_options: ['b_ndebug=false'])
    test('vulkan-host', vulkan_host_test, env: {'PS5WL_VULKAN_LIBRARY': lavapipe}, timeout: 120)
  endif
  safety_phase_test = executable('safety-phase-test', 'tests/safety-phase.c')
  test('safety-session-phase', safety_phase_test)
  sysevent_test = executable('sysevent-test', ['tests/sysevent.c', 'src/backend/ps5/sysevent.c'],
    include_directories: include_directories('src/backend/ps5'), dependencies: [dependency('threads')])
  test('ps5-sysevent', sysevent_test, timeout: 60)
  video_recover_test = executable('video-recover-test', ['tests/video-recover.c', 'src/backend/ps5/video_recover.c'],
    include_directories: include_directories('src/backend/ps5'))
  test('ps5-video-recover', video_recover_test)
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
  sc_xml = meson.project_source_root() / '../build/host/sources/wlroots-0.20.2/protocol/wlr-screencopy-unstable-v1.xml'
  executable('screen-capture', ['tests/vulkan-host-capture.c',
    custom_target('sc-client-header', input: sc_xml, output: 'wlr-screencopy-unstable-v1-client-protocol.h',
      command: [scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
    custom_target('sc-code', input: sc_xml, output: 'wlr-screencopy-unstable-v1-protocol.c',
      command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])],
    dependencies: dependency('wayland-client', version: '>=1.24.0'))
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
  test('capture-png-snapshot', find_program('python3'),
    args: [files('tests/capture.py'), capture_test, 'snapshot'], timeout: 15)
  test('stage-core-abi', find_program('python3'), args: files('tests/stage-core-abi.py'))
endif
