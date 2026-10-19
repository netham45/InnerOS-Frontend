# Built inside the pinned PA tree; consumed by compositor via ps5wl-pulse.pc.
embedded_sources = ['embedded.c', 'builtins.c']
ps5wl_pulse = static_library('ps5wl-pulse', embedded_sources,
  include_directories: [configinc, topinc],
  c_args: pa_c_args,
  dependencies: [ltdl_dep, libpulse_dep, libpulsecommon_dep],
  install: true)
if cc.get_define('__PS5__') != ''
  executable('ps5wl-pacat.elf', 'tone-client.c',
    include_directories: [configinc, topinc],
    link_with: ps5wl_pulse,
    dependencies: [libpulse_simple_dep, libpulse_dep, libpulsecommon_dep, libm_dep],
    install: false)
endif
