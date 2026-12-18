#!/usr/bin/env python3
"""Patch 0102 host test: with -Dxmlconfig=disabled the console build still applies Mesa's drirc rules, from the table util/driconf_static.py
generates out of the conf files of the enabled drivers. Checks, on the prepared Mesa source:

  * xmlconfig.c parses that static table when xmlconfig is off (parseStaticConfig, driconf_static.h);
  * the table generated from 00-mesa-defaults.conf, 00-radv-defaults.conf and 00-zink-defaults.conf holds the engine and application-name rules of
    the titles run here: engine vkd3d with vk_zero_vram, DXVK, "mesa zink", UnrealEngine*, Shadow of the Tomb Raider by application_name_match;
  * the rules the table cannot match are the ones keyed by `executable` (the host process, not the title), and none names a title run here.

    python3 deps/mesa/tests/radv-ps5-driconf-static.py build/mesa/sources/mesa-26.2.0
"""
import re
import subprocess
import sys
import tempfile
from pathlib import Path


def fail(message):
    print('FAIL', message, file=sys.stderr)
    sys.exit(1)


def check(condition, message):
    if not condition:
        fail(message)


def generate(src, confs):
    with tempfile.TemporaryDirectory(prefix='hl-driconf-') as tmp:
        out = Path(tmp) / 'driconf_static.h'
        subprocess.run([sys.executable, str(src / 'src/util/driconf_static.py'), *map(str, confs), str(out)], check=True)
        return out.read_text()


def main():
    src = Path(sys.argv[1])
    xmlconfig = (src / 'src/util/xmlconfig.c').read_text()
    check('parseStaticConfig(&userData);' in xmlconfig and re.search(r'#\s*include "driconf_static.h"', xmlconfig), 'xmlconfig.c has no static driconf path')
    # The static path is the one taken when xmlconfig is off.
    check(re.search(r'#if WITH_XMLCONFIG.*#else\s*parseStaticConfig\(&userData\);\s*#endif', xmlconfig, re.S), 'static path is not the xmlconfig-off branch')

    confs = [src / 'src/util/00-mesa-defaults.conf', src / 'src/amd/vulkan/00-radv-defaults.conf',
             src / 'src/gallium/drivers/zink/00-zink-defaults.conf']
    table = generate(src, confs)
    options = {}
    for block in re.finditer(r'static const struct driconf_option (engine_\d+_options|application_\d+_options)\[\] = \{(.*?)\n\};', table, re.S):
        options[block.group(1)] = re.findall(r'\.name = "([^"]+)"', block.group(2))

    def engine(name):
        m = re.search(r'\{ \.engine_name_match = "%s"[^}]*?\.options = (engine_\d+_options)' % re.escape(name), table, re.S)
        check(m, 'engine rule %r missing from the static table' % name)
        return options[m.group(1)]

    check('vk_zero_vram' in engine('vkd3d'), 'vkd3d engine lost vk_zero_vram')
    check('radv_disable_trunc_coord' in engine('vkd3d'), 'vkd3d engine lost radv_disable_trunc_coord')
    check('radv_disable_trunc_coord' in engine('DXVK'), 'DXVK engine rule missing its option')
    check('radv_disable_aniso_single_level' in engine('mesa zink'), 'mesa zink engine rule missing its option')
    check('vk_zero_vram' in engine('Quantic Dream Engine'), 'Quantic Dream Engine lost vk_zero_vram')
    check(re.search(r'engine_name_match = "\^UnrealEngine"', table), 'UnrealEngine rule missing')
    check(re.search(r'application_name_match = "ShadowOfTheTomb"', table), 'SotTR native application_name_match rule missing')
    check(re.search(r'application_name_match = "SOTTR\.exe"', table), 'SotTR DX application_name_match rule missing')

    # `executable`-keyed rules see the host process; none of them is for a title run here.
    titles = re.compile(r'psychonauts|superposition|warframe|borderlands ?4|shadow of the tomb|sottr|\bsteam\b|steamwebhelper|fossilize', re.I)
    for conf in confs:
        text = conf.read_text()
        for app in re.finditer(r'<application\b([^>]*)>', text):
            attrs = app.group(1)
            if 'executable' in attrs and 'application_name_match' not in attrs and titles.search(attrs):
                fail('executable-keyed rule for a title run here: %s' % attrs.strip())
    print('ok')


if __name__ == '__main__':
    main()
