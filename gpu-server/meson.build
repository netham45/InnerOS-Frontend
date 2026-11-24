project('ps5wl-gpud', 'c', version: '0.1', default_options: ['c_std=gnu11', 'warning_level=2'])
cc = meson.get_compiler('c')
threads = dependency('threads')
src = get_option('vkr_source')
conf = configuration_data()
foreach key : ['_GNU_SOURCE', 'VIRGL_RENDERER_UNSTABLE_APIS', 'ENABLE_VENUS', 'ENABLE_VULKAN_DLOAD', 'ENABLE_RENDER_SERVER_WORKER_THREAD', 'HAVE_PTHREAD', 'HAVE_SYS_UIO_H', 'HAVE_SYS_SELECT_H', 'HAVE_DLFCN_H', 'HAVE_STRTOk_R', 'HAVE_TIMESPEC_GET']
  conf.set(key, 1)
endforeach
conf.set('HAVE_STRTOK_R', 1)
foreach h : ['pthread_np.h', 'sys/eventfd.h']
  if cc.has_header(h)
    conf.set('HAVE_' + h.to_upper().replace('/', '_').replace('.', '_'), 1)
    if h == 'sys/eventfd.h'
      # virgl_util.c checks the upstream Meson name, not HAVE_SYS_EVENTFD_H.
      conf.set('HAVE_EVENTFD_H', 1)
    endif
  endif
endforeach
foreach f : ['memfd_create', 'posix_fallocate']
  if cc.has_function(f, prefix: '#define _GNU_SOURCE\n#include <sys/mman.h>\n#include <fcntl.h>')
    conf.set('HAVE_' + f.to_upper(), 1)
  endif
endforeach
foreach b : ['bswap32', 'bswap64', 'clz', 'clzll', 'expect', 'ffs', 'ffsll', 'popcount', 'popcountll', 'types_compatible_p', 'unreachable']
  conf.set('HAVE___BUILTIN_' + b.to_upper(), 1)
endforeach
foreach a : cc.get_supported_function_attributes(['const', 'format', 'malloc', 'noreturn', 'packed', 'pure', 'unused', 'warn_unused_result', 'aligned'])
  conf.set('HAVE_FUNC_ATTRIBUTE_' + a.to_upper(), 1)
endforeach
conf.set('HAVE_STRUCT_TIMESPEC', 1)
conf.set('PACKAGE_VERSION', '"0.1"')
conf.set('UTIL_ARCH_LITTLE_ENDIAN', host_machine.endian() == 'little' ? 1 : 0)
conf.set('UTIL_ARCH_BIG_ENDIAN', host_machine.endian() == 'big' ? 1 : 0)
if get_option('virgl_gl')
  conf.set('ENABLE_EGL', 1)
  conf.set('HAVE_EPOXY_EGL_H', 1)
  add_project_arguments('-DPS5WL_GPUD=1', language: 'c')
endif
if get_option('wire_replay')
  if not get_option('virgl_gl')
    error('wire_replay needs the real virgl OpenGL renderer')
  endif
  add_project_arguments('-DPS5WL_GPUD_REPLAY_TIMING=1', language: 'c')
endif
configure_file(output: 'config.h', configuration: conf)
add_project_arguments('-imacros', meson.current_build_dir() / 'config.h', '-DHAVE_CONFIG_H=1', language: 'c')
ver = configuration_data()
ver.set('VIRGL_MAJOR_VERSION', 1)
ver.set('VIRGL_MINOR_VERSION', 2)
ver.set('VIRGL_MICRO_VERSION', 0)
configure_file(input: src/'src/virgl-version.h.meson', output: 'virgl-version.h', configuration: ver)
inc = include_directories('.', 'include', 'core', src/'src', src/'src/venus', src/'src/mesa', src/'src/mesa/compat', src/'src/mesa/pipe', src/'src/mesa/util', src/'src/gallium/include', src/'src/gallium/auxiliary', src/'src/gallium/auxiliary/util', src/'src/drm/drm-uapi', src/'vtest', src/'server')
inc = [inc, include_directories('../common/ps5log')]
venus = ['acceleration_structure', 'buffer', 'command_buffer', 'common', 'context', 'cs', 'descriptor_set', 'device', 'device_memory', 'host_copy', 'image', 'instance', 'library', 'physical_device', 'pipeline', 'query_pool', 'queue', 'render_pass', 'renderer', 'ring', 'transport']
sources = []
foreach name : venus
  sources += src/'src/venus/vkr_' + name + '.c'
endforeach
foreach name : ['bitscan', 'hash_table', 'os_file', 'os_misc', 'ralloc', 'u_cpu_detect', 'u_debug', 'u_math', 'anon_file']
  sources += src/'src/mesa/util/' + name + '.c'
endforeach
sources += [src/'src/virgl_resource.c', src/'src/virgl_util.c']
gen = custom_target('venus_objects', input: [src/'src/venus/vkr_device_object.py', src/'src/venus/vkr_device_object.json'], output: ['vkr_buffer_gen.h', 'vkr_command_buffer_gen.h', 'vkr_descriptor_set_gen.h', 'vkr_device_memory_gen.h', 'vkr_image_gen.h', 'vkr_pipeline_gen.h', 'vkr_query_pool_gen.h', 'vkr_queue_gen.h', 'vkr_render_pass_gen.h'], command: [find_program('python3'), '@INPUT0@', '-o', '@OUTDIR@', '@INPUT1@'])
deps = [threads]
if not meson.is_cross_build() or host_machine.system() == 'linux'
  deps += cc.find_library('m')
endif
if host_machine.system() == 'linux'
  deps += cc.find_library('dl')
endif
if meson.is_cross_build()
  add_project_arguments('-DPS5WL_PS5=1', '-D__BSD_VISIBLE=1', language: 'c')
  if get_option('ps5_profile')
    add_project_arguments('-DPS5WL_PROFILE=1', language: 'c')
  endif
  sources += '../common/ps5log/ps5log.c'
endif
if get_option('inplace_test')
  add_project_arguments('-DPS5WL_GPUD_INPLACE_TEST=1', language: 'c')
endif
if get_option('log_fwd')
  add_project_arguments('-DPS5WL_GPUD_LOG_FWD=1', language: 'c')
endif
if get_option('no_unlocked_compile')
  add_project_arguments('-DPS5WL_GPUD_UNLOCKED_COMPILE=0', language: 'c')
endif
if get_option('pmem_stats')
  add_project_arguments('-DPS5WL_GPUD_PMEM_STATS=1', language: 'c')
endif
if get_option('phase_hist')
  add_project_arguments('-DPS5WL_GPUD_PHASE_HIST=1', '-DPS5WL_GPUD_SLOW_REQUEST=1', language: 'c')
endif
if get_option('virgl_gl')
  # Keep virgl and Venus in one archive: both share the virgl resource table
  # and Mesa utility objects, so a second full libvirglrenderer would duplicate
  # mutable global state. This is the pinned 1.2.0 vrend + Gallium source set.
  deps += [dependency('epoxy', version: '>=1.5.4', static: true),
           dependency('egl'), dependency('gl')]
  sources += src/'src/venus/vkr_allocator.c'
  foreach file : [
    'virgl_context.c', 'virgl_fence.c', 'virglrenderer.c',
    'vrend/iov.c', 'vrend/vrend_blitter.c', 'vrend/vrend_debug.c',
    'vrend/vrend_decode.c', 'vrend/vrend_formats.c', 'vrend/vrend_object.c',
    'vrend/vrend_renderer.c', 'vrend/vrend_shader.c', 'vrend/vrend_tweaks.c',
    'vrend/vrend_winsys.c', 'vrend/vrend_winsys_egl.c',
  ]
    sources += src/'src/' + file
  endforeach
  foreach file : [
    'auxiliary/util/u_format.c', 'auxiliary/util/u_texture.c',
    'auxiliary/util/u_hash_table.c', 'auxiliary/util/u_debug_describe.c',
    'auxiliary/cso_cache/cso_cache.c', 'auxiliary/cso_cache/cso_hash.c',
    'auxiliary/tgsi/tgsi_dump.c', 'auxiliary/tgsi/tgsi_build.c',
    'auxiliary/tgsi/tgsi_scan.c', 'auxiliary/tgsi/tgsi_parse.c',
    'auxiliary/tgsi/tgsi_info.c', 'auxiliary/tgsi/tgsi_text.c',
    'auxiliary/tgsi/tgsi_strings.c', 'auxiliary/tgsi/tgsi_sanity.c',
    'auxiliary/tgsi/tgsi_iterate.c', 'auxiliary/tgsi/tgsi_util.c',
  ]
    sources += src/'src/gallium/' + file
  endforeach
  format_script = src/'src/gallium/auxiliary/util/u_format_table.py'
  format_yaml = src/'src/gallium/auxiliary/util/u_format.yaml'
  format_parser = src/'src/gallium/auxiliary/util/u_format_parse.py'
  sources += custom_target('u_format_gen.h',
                           input: [format_script, format_yaml],
                           output: 'u_format_gen.h',
                           command: [find_program('python3'), '@INPUT0@', '@INPUT1@', '--enums'],
                           depend_files: format_parser, capture: true)
  sources += custom_target('u_format_table.c',
                           input: [format_script, format_yaml],
                           output: 'u_format_table.c',
                           command: [find_program('python3'), '@INPUT0@', '@INPUT1@'],
                           depend_files: format_parser, capture: true)
endif
lib = static_library('ps5wl-gpud', sources, gen, 'core/gpud.c', 'core/gpud_pmem.c', 'core/gpud_threads.c', 'core/gpu_budget.c', 'core/gpu_wire_trace.c', 'core/vulkan-loader.c', 'core/unix_listener.c', 'vtest/vtest.c', 'render/render.c', 'render/wire.c', include_directories: inc, dependencies: deps, install: true)
gpud_dep = declare_dependency(link_with: lib, include_directories: include_directories('include'), dependencies: deps)
install_headers('include/ps5wl_gpud.h', 'include/ps5wl_vulkan.h')
install_headers('include/ps5wl_venus_direct.h')
install_headers('include/ps5wl_gpu_budget.h')
pkg = import('pkgconfig')
private_requires = []
if get_option('virgl_gl')
  private_requires += ['epoxy', 'egl', 'gl']
endif
private_libs = ['-pthread']
if not meson.is_cross_build() or host_machine.system() == 'linux'
  private_libs += '-lm'
endif
if host_machine.system() == 'linux'
  private_libs += '-ldl'
endif
pkg.generate(lib, name: 'ps5wl-gpud',
             description: get_option('virgl_gl') ? 'In-process Venus and virgl GPU server' : 'In-process Venus GPU server',
             extra_cflags: ['-pthread'], libraries_private: private_libs,
             requires_private: private_requires, install_dir: get_option('libdir') / 'pkgconfig')
executable('gpud-host', 'tests/host.c', dependencies: gpud_dep, install: true)
if get_option('wire_replay')
  executable('ps5-wire-replay', 'tests/ps5-wire-replay.c',
             dependencies: gpud_dep, install: true)
endif
if not meson.is_cross_build()
  mask = executable('memory-mask', 'tests/memory-mask.c', include_directories: inc)
  executable('pending-client', 'tests/pending-client.c', include_directories: inc, dependencies: deps)
  budget_test = executable('ps5-gpu-budget-test', 'tests/ps5-gpu-budget.c', 'core/gpu_budget.c',
    include_directories: inc, dependencies: threads)
  test('ps5-gpu-budget', budget_test)
  test('memory-mask', mask)
  if host_machine.system() == 'linux'
    test('ps5-venus-pool', executable('ps5-venus-pool-test', 'tests/ps5-venus-pool.c',
      c_args: ['-D_POSIX_C_SOURCE=200809L'], include_directories: inc, dependencies: threads))
    test('ps5wl-dmem', executable('ps5wl-dmem-test', ['tests/ps5wl-dmem.c', 'dmem/ps5wl_dmem.c'],
      c_args: ['-D_POSIX_C_SOURCE=200809L'], include_directories: include_directories('dmem'), dependencies: threads), timeout: 60)
    test('ps5-venus-grow', executable('ps5-venus-grow-test', 'tests/ps5-venus-grow.c',
      c_args: ['-D_POSIX_C_SOURCE=200809L'], include_directories: inc, dependencies: threads))
    test('ps5-venus-balloon', executable('ps5-venus-balloon-test', 'tests/ps5-venus-balloon.c',
      c_args: ['-D_POSIX_C_SOURCE=200809L'], include_directories: inc, dependencies: threads))
    test('fair-lock', executable('fair-lock-test', 'tests/fair-lock.c',
      c_args: ['-D_POSIX_C_SOURCE=200809L'], include_directories: [inc, include_directories('vtest')], dependencies: threads))
    if get_option('mimalloc_source') != ''
      # Same single-source build and flags as deps/ps5/build.py (no mi_* export,
      # default heap in a pthread key, no work at exit), plus the --wrap link the
      # compositor payload uses: the test binary's malloc/free are the layer's,
      # __real_malloc is glibc's.
      mi_src = get_option('mimalloc_source')
      mi_lib = static_library('mimalloc-host', mi_src / 'src/static.c',
        c_args: ['-DNDEBUG', '-DMI_SECURE=0', '-DMI_TLS_PTHREAD', '-DMI_SKIP_COLLECT_ON_EXIT',
                 '-fvisibility=hidden', '-ftls-model=initial-exec', '-fno-builtin-malloc'],
        include_directories: include_directories(mi_src / 'include'),
        override_options: ['warning_level=0'])
      alloc_wrap = ['-Wl,--wrap=malloc', '-Wl,--wrap=calloc', '-Wl,--wrap=realloc', '-Wl,--wrap=free',
                    '-Wl,--wrap=memalign', '-Wl,--wrap=posix_memalign', '-Wl,--wrap=aligned_alloc',
                    '-Wl,--wrap=malloc_usable_size']
      alloc_test = executable('ps5wl-alloc-test',
        ['tests/ps5wl-alloc.c', 'alloc/ps5wl_alloc.c', 'alloc/ps5wl_alloc_wrap.c'],
        c_args: ['-fno-builtin'], include_directories: [include_directories('alloc'), include_directories(mi_src / 'include')],
        link_with: mi_lib, link_args: alloc_wrap, dependencies: threads)
      test('ps5wl-alloc-correct', alloc_test, args: ['correct'], timeout: 120)
      test('ps5wl-alloc-exhaust', alloc_test, args: ['exhaust'], timeout: 120)
      test('ps5wl-alloc-stress', alloc_test, args: ['stress', '8', '3'], timeout: 180, is_parallel: false)
      # Same shim with its libc fallbacks redirected to a gate that a holder thread keeps
      # locked for 1.5 s: hot-path threads must run through the stall.
      stalled_names = ['malloc', 'calloc', 'realloc', 'free', 'memalign', 'posix_memalign',
                       'aligned_alloc', 'malloc_usable_size']
      stalled_args = ['-fno-builtin']
      foreach n : stalled_names
        stalled_args += '-D__real_' + n + '=stalled_' + n
      endforeach
      stalled_shim = static_library('ps5wl-alloc-stalled', 'alloc/ps5wl_alloc.c',
        c_args: stalled_args, include_directories: [include_directories('alloc'), include_directories(mi_src / 'include')])
      stall_test = executable('ps5wl-alloc-stall-test',
        ['tests/ps5wl-alloc-stall.c', 'alloc/ps5wl_alloc_wrap.c'],
        c_args: ['-fno-builtin'], include_directories: include_directories('alloc'),
        link_with: [stalled_shim, mi_lib], link_args: alloc_wrap, dependencies: threads)
      test('ps5wl-alloc-stall', stall_test, timeout: 60, is_parallel: false)
    endif
  endif
  listener_test = executable('unix-listener-test', 'tests/unix-listener.c', 'core/unix_listener.c', include_directories: inc)
  test('unix-listener', listener_test)
  if host_machine.system() == 'linux'
    trace_test = executable('ps5-wire-trace-test', 'tests/ps5-wire-trace.c',
      'core/gpu_wire_trace.c', include_directories: inc, dependencies: threads)
    test('ps5-wire-trace', trace_test)
  endif
  executable('render-client', 'render/client.c', 'render/wire.c', include_directories: inc, dependencies: gpud_dep)
  wire_test = executable('render-wire-test', 'render/wire-test.c', 'render/wire.c', include_directories: inc, dependencies: threads)
  test('render-wire', wire_test)
endif
if get_option('inplace_test')
  app = get_option('inplace_app')
  rammap_inc = include_directories(app / 'app', app / 'abi', '../build/host/sysroot/include/wlroots-0.20', '../compositor/src', '../compositor/tests')
  rammap = static_library('ps5wl-rammap-host',
                          [app / 'app/ps5wl_rammap.c', '../compositor/src/session_ps5_rammap.c'],
                          c_args: ['-DPS5WL_PS5=1', '-DPS5WL_SESSION=1', '-DWLR_USE_UNSTABLE'],
                          include_directories: [rammap_inc, inc], dependencies: [threads])
  executable('gpud-host-inplace', 'tests/host-inplace.c',
             c_args: ['-DWLR_USE_UNSTABLE'], include_directories: [rammap_inc, inc],
             link_with: rammap, dependencies: gpud_dep)
endif
