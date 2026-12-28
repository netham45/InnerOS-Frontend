project('ps5wl-gpud', 'c', version: '0.1', default_options: ['c_std=gnu11', 'warning_level=2'])
cc = meson.get_compiler('c')
# virglrenderer walks and edits Vulkan's pNext chains through other struct types and is written for this flag (its own meson.build sets it).  Without it the compiler
# may keep a pNext it read before an edit: a guest's modifier list stayed in the create info of every Vulkan window's image, and RADV made the image linear.
add_project_arguments('-fno-strict-aliasing', language: 'c')
threads = dependency('threads')
src = get_option('vkr_source')
data_root = get_option('data_root')
lib_dir = data_root == '/data/ps5wl' ? data_root : data_root / 'lib'
add_project_arguments('-DPS5WL_DATA_ROOT="' + data_root + '"', '-DPS5WL_LIB_DIR="' + lib_dir + '"', language: 'c')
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
if get_option('gpu_timeline')
  if not meson.is_cross_build() or not get_option('virgl_gl')
    error('gpu_timeline needs the PS5 EGL/virgl build')
  endif
  conf.set('ENABLE_TRACING', 'TRACE_WITH_STDERR')
  add_project_arguments('-DPS5WL_GPU_TIMELINE=1', language: 'c')
endif
if get_option('virgl_gl')
  conf.set('ENABLE_EGL', 1)
  conf.set('HAVE_EPOXY_EGL_H', 1)
  add_project_arguments('-DPS5WL_GPUD=1', '-DPS5WL_VREND_BINARY_CACHE=1', language: 'c')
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
venus = ['acceleration_structure', 'buffer', 'command_buffer', 'common', 'context', 'cs', 'descriptor_heap', 'descriptor_set', 'device', 'device_memory', 'host_copy', 'image', 'instance', 'lanes', 'library', 'physical_device', 'pipeline', 'pipeline_jobs', 'query_pool', 'queue', 'render_pass', 'renderer', 'ring', 'streams', 'transport']
sources = []
foreach name : venus
  sources += src/'src/venus/vkr_' + name + '.c'
endforeach
foreach name : ['bitscan', 'hash_table', 'os_file', 'os_misc', 'ralloc', 'u_cpu_detect', 'u_debug', 'u_math', 'anon_file']
  sources += src/'src/mesa/util/' + name + '.c'
endforeach
sources += [src/'src/virgl_resource.c', src/'src/virgl_util.c']
sources += 'core/venus_lanes.c'
sources += 'core/venus_streams.c'
sources += 'core/venus_workers.c'
sources += 'core/venus_place.c'
# The embedded render server serves each Venus context on its own worker.
foreach name : ['render_client', 'render_common', 'render_context', 'render_server', 'render_socket', 'render_state', 'render_worker']
  sources += src/'server/' + name + '.c'
endforeach
gen = custom_target('venus_objects', input: [src/'src/venus/vkr_device_object.py', src/'src/venus/vkr_device_object.json'], output: ['vkr_buffer_gen.h', 'vkr_command_buffer_gen.h', 'vkr_descriptor_set_gen.h', 'vkr_device_memory_gen.h', 'vkr_image_gen.h', 'vkr_pipeline_gen.h', 'vkr_query_pool_gen.h', 'vkr_queue_gen.h', 'vkr_render_pass_gen.h'], command: [find_program('python3'), '@INPUT0@', '-o', '@OUTDIR@', '@INPUT1@'])
deps = [threads]
if not meson.is_cross_build() or host_machine.system() == 'linux'
  deps += cc.find_library('m')
endif
if host_machine.system() == 'linux'
  deps += cc.find_library('dl')
endif
if meson.is_cross_build()
  inc = [inc, include_directories(get_option('prefix') / 'include/libepoll-shim')]
  deps += [dependency('epoll-shim', static: true), dependency('ps5compat', static: true)]
  add_project_arguments('-DPS5WL_PS5=1', '-D__BSD_VISIBLE=1', language: 'c')
  if get_option('ps5_profile')
    add_project_arguments('-DPS5WL_PROFILE=1', language: 'c')
  endif
endif
# gpud_threads.c and the stream tests call ps5log: host builds link it too
sources += '../common/ps5log/ps5log.c'
pf_link_args = []
if meson.is_cross_build()
  # RADV resolves the gpud logger from its shared object at runtime.
  pf_link_args += '-Wl,--export-dynamic-symbol=ps5log'
endif
if get_option('pf_capture')
  if not meson.is_cross_build()
    error('pf_capture is PS5-only')
  endif
  add_project_arguments('-DPS5WL_PF=1', language: 'c')
  sources += '../common/ps5log/pf.c'
  pf_link_args += '-Wl,--export-dynamic-symbol=ps5pf_now_ns'
  pf_link_args += '-Wl,--export-dynamic-symbol=ps5pf_ns_from_tsc'
  pf_link_args += '-Wl,--export-dynamic-symbol=ps5pf_sample_contains'
  pf_link_args += '-Wl,--export-dynamic-symbol=ps5pf_thread_cpu_tick'
endif
if get_option('gpu_timeline')
  sources += 'core/gpu_timeline.c'
endif
if get_option('inplace_test')
  add_project_arguments('-DPS5WL_GPUD_INPLACE_TEST=1', language: 'c')
endif
if get_option('log_fwd')
  add_project_arguments('-DPS5WL_GPUD_LOG_FWD=1', language: 'c')
endif
if get_option('phase_hist')
  add_project_arguments('-DPS5WL_GPUD_PHASE_HIST=1', '-DPS5WL_GPUD_SLOW_REQUEST=1', language: 'c')
endif
if get_option('virgl_gl')
  # Keep virgl and Venus in one archive: both share the virgl resource table
  # and Mesa utility objects, so a second full libvirglrenderer would duplicate
  # mutable global state. This is the pinned 1.2.0 vrend + Gallium source set.
  deps += [dependency('epoxy', version: '>=1.5.4', static: meson.is_cross_build()),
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
lib = static_library('ps5wl-gpud', sources, gen, 'core/gpud.c', 'core/gpud_guest.c', 'core/ps5wl_render_server.c', 'core/gpud_threads.c', 'core/gpu_wire_trace.c', 'core/venus_metrics.c', 'core/vulkan-loader.c', 'core/unix_listener.c', 'vtest/vtest.c', 'render/render.c', 'render/wire.c', include_directories: inc, dependencies: deps, install: true)
gpud_dep = declare_dependency(link_with: lib, include_directories: include_directories('include'), dependencies: deps)
install_headers('include/ps5wl_gpud.h', 'include/ps5wl_vulkan.h', 'include/ps5wl_gpu_guest.h')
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
# Mesa (RADV, Zink) binds the guest-page calls weakly from the executable (include/ps5wl_gpu_guest.h).
guest_link_args = []
foreach symbol : ['ps5wl_arena_alloc', 'ps5wl_arena_free', 'ps5wl_arena_device', 'ps5wl_storage_take', 'ps5wl_storage_probe',
                  'ps5wl_host_pointer_imported', 'ps5wl_host_pointer_retired', 'ps5wl_gpu_map_room', 'ps5wl_gl_trim_register']
  guest_link_args += '-Wl,--export-dynamic-symbol=' + symbol
endforeach
gpud_host = executable('gpud-host', 'tests/host.c', dependencies: gpud_dep, install: true,
                       link_args: pf_link_args + guest_link_args + '-Wl,--export-dynamic-symbol=pthread_cond_timedwait')
if get_option('wire_replay')
  executable('ps5-wire-replay', 'tests/ps5-wire-replay.c',
             dependencies: gpud_dep, link_args: pf_link_args, install: true)
endif
if not meson.is_cross_build()
  test('gpud-guest', executable('gpud-guest-test', 'tests/gpud-guest.c', 'core/gpud_guest.c',
    override_options: ['b_ndebug=false'], include_directories: inc, dependencies: threads))
  # The process heap (common/bigheap): alone, and over the arena's guest pages with malloc and free routed as on the console.
  bigheap = files('../common/bigheap/ps5wl_bigheap.c', '../common/bigheap/ps5wl_slab.c', '../common/bigheap/ps5wl_heap_route.c')
  bigheap_inc = include_directories('../common/bigheap')
  if get_option('b_sanitize') == 'none'   # its own allocator
    foreach name : ['bigheap', 'slab']
      test('heap-' + name, executable('heap-' + name + '-test', '../common/bigheap/test' / name + '.c', bigheap, c_args: name == 'slab' ? ['-DPS5WL_SLAB_TEST'] : [],
        override_options: ['b_ndebug=false'], include_directories: bigheap_inc, dependencies: threads), timeout: 300)
    endforeach
    heap_guest = executable('heap-guest-test', 'tests/heap-guest.c', 'core/gpud_guest.c', bigheap,
      link_args: ['-Wl,--wrap=malloc', '-Wl,--wrap=calloc', '-Wl,--wrap=realloc', '-Wl,--wrap=free', '-Wl,--wrap=malloc_usable_size'],
      override_options: ['b_ndebug=false'], include_directories: [inc, bigheap_inc], dependencies: threads)
    test('heap-guest', heap_guest, timeout: 150)
    test('heap-guest-starved', heap_guest, args: ['starved'])
    test('heap-guest-starved-large', heap_guest, args: ['starved-large'])
    test('heap-guest-starved-slow', heap_guest, args: ['starved-slow'], timeout: 60)
  endif
  # The guest-page wire on a real gpud-host (pool chunks, Venus blobs, GUEST_BLOB proofs, CONTEXT_CLOSING, GUEST_PAGES_RELEASE).
  test('vtest-guest-pages', find_program('python3'), args: [files('tests/vtest-guest-pages.py'), gpud_host], timeout: 300)
  if get_option('virgl_gl')
    # COPY_TRANSFER3D through the transfer buffer's pages in both directions (vrend 0200); a failed command inside a stream is skipped (0202).
    test('vtest-copy-transfer', find_program('python3'), args: [files('tests/vtest-copy-transfer.py'), gpud_host], timeout: 120)
    # An UNREF finds its resource whatever the connection holds (a game: thousands of allocations).
    test('vtest-unref-scale', find_program('python3'), args: [files('tests/vtest-unref-scale.py'), gpud_host, '8000'], timeout: 120)
    # Stored programs over five runs and two drivers (vrend 0228).
    test('vtest-program-binaries', find_program('python3'), args: [files('tests/vtest-program-binaries.py'), gpud_host], timeout: 300)
    # Programs linked by vrend's workers draw, with the host GL threaded (vrend 0205; Zink over lavapipe).
    test('vtest-gl-draw', find_program('python3'), args: [files('tests/vtest-gl-draw.py'), gpud_host], timeout: 120)
    # The fence thread asks the driver for work that is not seen finished yet (vrend 0242).
    test('vtest-fence-await', find_program('python3'), args: [files('tests/vtest-fence-await.py'), gpud_host,
      shared_library('fence-await-driver', 'tests/fence-await-driver.c')], timeout: 120)
  endif
  test('venus-cost-clock', executable('venus-cost-clock-test', 'tests/venus-cost-clock.c',
    dependencies: gpud_dep, include_directories: inc, override_options: ['b_ndebug=false']))
  test('venus-descriptor-pool', executable('venus-descriptor-pool-test',
    'tests/venus-descriptor-pool.c', dependencies: gpud_dep, include_directories: inc,
    override_options: ['b_ndebug=false']))
  # Descriptor updates read in one pass (vkr 0214) against the generated decoder, on whole, cut and changed commands.
  test('venus-descriptor-update', executable('venus-descriptor-update-test',
    'tests/venus-descriptor-update.c', dependencies: gpud_dep, include_directories: inc,
    override_options: ['b_ndebug=false']))
  # Updates that wait for their lines (vkr 0217) on a real ring: order, values, what the head promises, a wrong ID.
  test('venus-descriptor-run', executable('venus-descriptor-run-test',
    'tests/venus-descriptor-run.c', dependencies: gpud_dep, include_directories: inc,
    override_options: ['b_ndebug=false']), timeout: 120)
  test('venus-linear-modifiers', executable('venus-linear-modifiers-test',
    'tests/venus-linear-modifiers.c', dependencies: gpud_dep, include_directories: inc,
    override_options: ['b_ndebug=false']))
  test('venus-linear-alias', executable('venus-linear-alias-test',
    'tests/venus-linear-alias.c', dependencies: gpud_dep, include_directories: inc,
    override_options: ['b_ndebug=false']))
  venus_object_table = executable('venus-object-table-test', 'tests/venus-object-table.c',
    dependencies: gpud_dep, include_directories: inc, override_options: ['b_ndebug=false'])
  test('venus-object-table', venus_object_table)
  test('venus-lanes', executable('venus-lanes-test', 'tests/venus-lanes.c',
    dependencies: gpud_dep, include_directories: inc, override_options: ['b_ndebug=false']))
  test('venus-ring-head', executable('venus-ring-head-test', 'tests/venus-ring-head.c',
    dependencies: gpud_dep, include_directories: inc, override_options: ['b_ndebug=false']))
  test('venus-ring-pc-op', executable('venus-ring-pc-op-test', 'tests/venus-ring-pc-op.c',
    dependencies: gpud_dep, include_directories: inc, override_options: ['b_ndebug=false']))
  venus_streams = executable('venus-streams-test', 'tests/venus-streams.c',
    dependencies: gpud_dep, include_directories: inc, override_options: ['b_ndebug=false'])
  test('venus-streams', venus_streams, timeout: 600) # ~160 s under MALLOC_PERTURB_ (a 40 MiB arena per fixture)
  # The stream scheduler alone with threads delayed around its lock-free head publication (run under -Db_sanitize=thread too).
  test('venus-streams-publish', executable('venus-streams-publish-test', 'tests/venus-streams-publish.c', 'core/venus_streams.c', 'core/venus_workers.c', 'core/venus_place.c',
    c_args: ['-DVENUS_STREAMS_TEST_JITTER'], dependencies: deps, include_directories: inc, override_options: ['b_ndebug=false']),
    args: ['1', '100000'])
  # The threads all contexts share (core/venus_workers.c): how many there are, that no context waits for another, stop, churn (under thread sanitizer too).
  test('venus-workers', executable('venus-workers-test', 'tests/venus-workers.c', 'core/venus_streams.c', 'core/venus_workers.c', 'core/venus_place.c',
    dependencies: deps, include_directories: inc, override_options: ['b_ndebug=false']), timeout: 150)
  if host_machine.system() == 'linux'
    # Heap measured with glibc's counters (mallinfo2): a destroyed ring frees its decoder (a context per few seconds leaked 64 KiB each before)
    # and a live one keeps at most 256 KiB of temp pool; a job slot frees a payload buffer over 64 KiB once its job ran (core/venus_streams.c).
    test('venus-ring-destroy-leak', executable('venus-ring-destroy-leak-test', 'tests/venus-ring-destroy-leak.c',
      dependencies: gpud_dep, include_directories: inc, override_options: ['b_ndebug=false']), timeout: 120)
    test('venus-streams-release', executable('venus-streams-release-test', 'tests/venus-streams-release.c', 'core/venus_streams.c', 'core/venus_workers.c', 'core/venus_place.c',
      dependencies: deps, include_directories: inc, override_options: ['b_ndebug=false']))
    # The PS5 variant of the renderer (the submit gate and the other PS5WL_PS5 code of the vkr sources) built for the Linux host: real contexts torn down in bursts
    # (tests/venus-context-teardown.c; run under ThreadSanitizer for 0159/0162).  Skipped (exit 77) when libvulkan cannot be loaded.
    ps5_host_args = ['-DPS5WL_PS5=1', '-DPS5WL_HOST_PS5_VKR=1']
    ps5_host_inc = [inc, include_directories('tests/host-ps5-stubs')]
    vkr_ps5_host = static_library('vkr-ps5-host', sources, gen, 'core/gpud_threads.c', 'core/venus_metrics.c', 'core/gpud_guest.c', 'tests/host-ps5-stubs/host_ps5_stubs.c',
      c_args: ps5_host_args, include_directories: ps5_host_inc, dependencies: deps)
    context_teardown = executable('venus-context-teardown-test', 'tests/venus-context-teardown.c',
      link_with: vkr_ps5_host, c_args: ps5_host_args, include_directories: ps5_host_inc, dependencies: deps,
      override_options: ['b_ndebug=false'])
    foreach burst : ['8', '12', '15']   # the console closes 8 to 15 contexts within a few hundred milliseconds
      test('venus-context-teardown-' + burst, context_teardown, args: [burst, '30'], timeout: 300)
    endforeach
    if get_option('venus_driver_dir') != ''
      # Guest-side encoders: the Venus driver's generated protocol headers and Mesa's newer Vulkan headers, in their own translation unit (tests/venus-wire.c).
      driver = get_option('venus_driver_dir')
      venus_wire = static_library('venus-wire', 'tests/venus-wire.c', 'tests/venus-heap-wire.c', c_args: ['-w'],
        include_directories: [include_directories('tests/venus-driver-shim'), include_directories(driver / 'src/virtio/venus-protocol', driver / 'include')])
      lifecycle = executable('venus-context-lifecycle-test', 'tests/venus-context-lifecycle.c',
        link_with: [vkr_ps5_host, venus_wire], c_args: ps5_host_args, include_directories: ps5_host_inc, dependencies: deps,
        override_options: ['b_ndebug=false'])
      test('venus-context-lifecycle', lifecycle, args: ['8', '4'], timeout: 600)
      # Venus memory over guest pages: a GPU fill lands in the guest's pages (tests/venus-guest-memory.c).
      test('venus-guest-memory', executable('venus-guest-memory-test', 'tests/venus-guest-memory.c',
        link_with: [vkr_ps5_host, venus_wire], c_args: ps5_host_args, include_directories: ps5_host_inc, dependencies: deps,
        export_dynamic: true, override_options: ['b_ndebug=false']), env: ['PS5WL_NO_EXTERNAL_FD=true'], timeout: 120)
      # Descriptor heaps over guest pages, and the same frame through descriptor sets (vkr 0234).
      test('venus-descriptor-heap', executable('venus-descriptor-heap-test', 'tests/venus-descriptor-heap.c',
        link_with: [vkr_ps5_host, venus_wire], c_args: ps5_host_args, include_directories: ps5_host_inc, dependencies: deps,
        export_dynamic: true, override_options: ['b_ndebug=false']), env: ['PS5WL_NO_EXTERNAL_FD=true'], timeout: 120)
      # A Vulkan window's image is laid out as OpenGL and the display read it (tests/venus-window-tiles.c).
      test('venus-window-tiles', executable('venus-window-tiles-test', 'tests/venus-window-tiles.c',
        link_with: [vkr_ps5_host, venus_wire], c_args: ps5_host_args, include_directories: ps5_host_inc, dependencies: deps,
        export_dynamic: true, override_options: ['b_ndebug=false']), env: ['PS5WL_NO_EXTERNAL_FD=true'], timeout: 120)
      # A Venus producer and a GL consumer over the same guest pages, through gpud-host's vtest socket: a pixel check (tests/vtest-venus-gl-pages.c).
      if get_option('virgl_gl')
        # vrend's PS5 paths in this process: a Vulkan window's image read by OpenGL and by a second Vulkan program, and a guest texture handed to the
        # compositor, each over guest pages (tests/venus-alias-pages.c, tests/zink-export-pages.c).
        foreach pages : ['venus-alias-pages', 'zink-export-pages']
          test(pages, executable(pages + '-test', 'tests' / pages + '.c', link_with: [vkr_ps5_host, venus_wire], c_args: ps5_host_args,
            include_directories: ps5_host_inc, dependencies: deps, export_dynamic: true, override_options: ['b_ndebug=false']),
            env: ['PS5WL_NO_EXTERNAL_FD=true', 'mesa_glthread=false', 'GALLIUM_THREAD=0'], timeout: 120)   # as the compositor runs Mesa
        endforeach
        # Zink alone with the server's part played by the test: storage, probe, export, a guest's linear image (Mesa 0198, 0205, 0215).
        test('zink-guest-storage', executable('zink-guest-storage-test', '../deps/mesa/tests/zink-guest-storage.c',
          dependencies: [dependency('egl'), dependency('glesv2'), cc.find_library('dl', required: false)], export_dynamic: true), timeout: 120)
        test('vtest-venus-gl-pages', executable('vtest-venus-gl-pages', 'tests/vtest-venus-gl-pages.c', link_with: venus_wire,
          include_directories: inc, override_options: ['b_ndebug=false']), args: [gpud_host], timeout: 120)
      endif
      if host_machine.cpu_family() == 'x86_64'
        # The main ring as the guest feeds it (tests/venus-ring-bench.c, A/B runner tests/ring-bench/ab.py): the smoke run only checks that it runs.
        ring_bench_enc = static_library('venus-ring-bench-enc', 'tests/ring-bench/enc.c', c_args: ['-w'],
          include_directories: [include_directories('tests/venus-driver-shim', 'tests/ring-bench'), include_directories(driver / 'src/virtio/venus-protocol', driver / 'include')])
        ring_bench = executable('venus-ring-bench', 'tests/venus-ring-bench.c', link_with: ring_bench_enc, dependencies: gpud_dep,
          include_directories: [inc, include_directories('tests/ring-bench')], override_options: ['b_ndebug=false'])
        test('venus-ring-bench-smoke', ring_bench, args: ['0.3', '300', '-1', '-1', '1000'], timeout: 120)
        # Pipeline creation beside the main ring (vkr 0170): the real ring, pipeline handlers and decoder against a fake driver that compiles for a while.
        test('venus-pipeline-jobs', executable('venus-pipeline-jobs', 'tests/venus-pipeline-jobs.c', link_with: ring_bench_enc, dependencies: gpud_dep,
          include_directories: [inc, include_directories('tests/ring-bench')], override_options: ['b_ndebug=false']), timeout: 120)
      endif
    endif
  endif
  test('venus-place', executable('venus-place-test', 'tests/venus-place.c', 'core/venus_place.c',
    include_directories: inc, dependencies: threads, override_options: ['b_ndebug=false']))
  test('venus-render-workers', executable('venus-render-workers-test',
    'tests/venus-render-workers.c', dependencies: gpud_dep, include_directories: inc,
    override_options: ['b_ndebug=false']), timeout: 4)
  test('render-worker-progress', executable('render-worker-progress-test',
    'tests/render-worker-progress.c', dependencies: gpud_dep, include_directories: inc,
    override_options: ['b_ndebug=false']), timeout: 3)
  if host_machine.system() == 'linux' and host_machine.cpu_family() == 'x86_64'
    test('venus-pc-profile', executable('venus-pc-profile-test', 'tests/venus-pc-profile.c',
      dependencies: [threads, meson.get_compiler('c').find_library('dl')],
      include_directories: inc, override_options: ['b_ndebug=false']))
    test('venus-pc-wait', executable('venus-pc-wait-test', 'tests/venus-pc-wait.c',
      dependencies: [threads, meson.get_compiler('c').find_library('dl')],
      include_directories: inc, override_options: ['b_ndebug=false']))
    test('venus-pc-eintr', executable('venus-pc-eintr-test', 'tests/venus-pc-eintr.c',
      dependencies: [threads, meson.get_compiler('c').find_library('dl')],
      include_directories: inc, override_options: ['b_ndebug=false']), timeout: 30)
  endif
  executable('pending-client', 'tests/pending-client.c', include_directories: inc, dependencies: deps)
  if host_machine.system() == 'linux'
    test('fair-lock', executable('fair-lock-test', 'tests/fair-lock.c',
      c_args: ['-D_POSIX_C_SOURCE=200809L'], override_options: ['b_ndebug=false'],
      include_directories: [inc, include_directories('vtest')], dependencies: threads))
    # A thread's first use of thread-local storage allocates on the console, and malloc asks whose the renderer's lock is.
    test('fair-lock-alloc', executable('fair-lock-alloc-test', 'tests/fair-lock-alloc.c', override_options: ['b_ndebug=false'],
      include_directories: [inc, include_directories('vtest')], dependencies: threads))
    test('query-retry', executable('query-retry-test', 'tests/query-retry.c',
      override_options: ['b_ndebug=false'], include_directories: [inc, include_directories('vtest')]))
  endif
  if host_machine.system() == 'linux'
    test('timeline-send', executable('timeline-send-test', 'tests/timeline-send.c',
      c_args: ['-D_GNU_SOURCE'], override_options: ['b_ndebug=false'], include_directories: inc, dependencies: threads), timeout: 30)
  endif
  listener_test = executable('unix-listener-test', 'tests/unix-listener.c', 'core/unix_listener.c',
    override_options: ['b_ndebug=false'], include_directories: inc)
  test('render-stop-wait', executable('render-stop-wait-test',
    'tests/render-stop-wait.c', dependencies: threads,
    override_options: ['b_ndebug=false']), timeout: 3)
  test('unix-listener', listener_test)
  test('vtest-submit-diag', executable('vtest-submit-diag-test', 'tests/vtest-submit-diag.c',
    override_options: ['b_ndebug=false'], include_directories: include_directories('vtest')))
  test('vtest-res-trace', executable('vtest-res-trace-test', 'tests/vtest-res-trace.c',
    override_options: ['b_ndebug=false'], include_directories: include_directories('vtest')))
  test('vtest-res-watch', executable('vtest-res-watch-test', 'tests/vtest-res-watch.c',
    override_options: ['b_ndebug=false'], include_directories: include_directories('vtest')))
  if host_machine.system() == 'linux'
    trace_test = executable('ps5-wire-trace-test', 'tests/ps5-wire-trace.c',
      'core/gpu_wire_trace.c', include_directories: inc, dependencies: threads)
    test('ps5-wire-trace', trace_test)
  endif
  executable('render-client', 'render/client.c', 'render/wire.c', include_directories: inc, dependencies: gpud_dep)
  wire_test = executable('render-wire-test', 'render/wire-test.c', 'render/wire.c',
    override_options: ['b_ndebug=false'], include_directories: inc, dependencies: threads)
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
