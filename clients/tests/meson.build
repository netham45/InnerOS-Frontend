fs = import('fs')
protocol_dir = meson.project_source_root() / '../build/host/sources/wlroots-0.20.2/protocol'
if not ps5
test_protocols = []
foreach protocol : ['wlr-screencopy-unstable-v1', 'wlr-virtual-pointer-unstable-v1', 'virtual-keyboard-unstable-v1']
  xml = protocol_dir / (protocol + '.xml')
  test_protocols += custom_target(protocol + '-header', input: xml,
    output: protocol + '-client-protocol.h', command: [scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
  test_protocols += custom_target(protocol + '-code', input: xml,
    output: protocol + '-protocol.c', command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
endforeach
executable('client-exercise', ['exercise.c', test_protocols,
  '../../common/ps5wl-client/ps5wl-client.c', '../../common/ps5log/ps5log.c'],
  dependencies: [wayland, xkb, threads])
endif
dmabuf_xml = protocols.get_variable(pkgconfig: 'pkgdatadir') / 'stable/linux-dmabuf/linux-dmabuf-v1.xml'
dmabuf_header = custom_target('linux-dmabuf-header', input: dmabuf_xml,
  output: 'linux-dmabuf-v1-client-protocol.h', command: [scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
dmabuf_code = custom_target('linux-dmabuf-code', input: dmabuf_xml,
  output: 'linux-dmabuf-v1-protocol.c', command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
dmabuf_sources = ['dmabuf.c', dmabuf_header, dmabuf_code, xdg_header, xdg_code]
if ps5
  dmabuf_sources += ['../../common/ps5wl-client/ps5wl-client.c', '../../common/ps5log/ps5log.c']
endif
executable(ps5 ? 'ps5wl-dmabuf-console' : 'client-dmabuf', dmabuf_sources,
  override_options: ['b_ndebug=false'], dependencies: [wayland, threads], kwargs: output_options)
if ps5
  executable('ps5wl-dmabuf-feedback', dmabuf_sources,
    c_args: ['-DPS5WL_DMABUF_FEEDBACK_ONLY=1'],
    override_options: ['b_ndebug=false'], dependencies: [wayland, threads], kwargs: output_options)
endif

if ps5
  gs_xmls = [protocols.get_variable(pkgconfig: 'pkgdatadir') / 'stable/xdg-shell/xdg-shell.xml',
    protocols.get_variable(pkgconfig: 'pkgdatadir') / 'stable/presentation-time/presentation-time.xml',
    protocols.get_variable(pkgconfig: 'pkgdatadir') / 'unstable/relative-pointer/relative-pointer-unstable-v1.xml',
    protocols.get_variable(pkgconfig: 'pkgdatadir') / 'unstable/pointer-constraints/pointer-constraints-unstable-v1.xml']
  gs_sources = ['../../compositor/tests/gamescope-protocols.c',
    '../../common/ps5wl-client/ps5wl-client.c', '../../common/ps5log/ps5log.c']
  foreach xml : gs_xmls
    base = fs.stem(xml)
    gs_sources += custom_target('console-' + base + '-header', input: xml,
      output: base + '-client-protocol.h', command: [scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
    gs_sources += custom_target('console-' + base + '-code', input: xml,
      output: base + '-protocol.c', command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
  endforeach
  executable('ps5wl-gamescope-protocols', gs_sources,
    dependencies: [wayland, threads], kwargs: output_options)
endif
