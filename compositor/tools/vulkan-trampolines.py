#!/usr/bin/env python3
"""Generate core Vulkan entry points forwarding into the process-owned RADV.

Use the pinned Mesa registry, not host headers. Extension functions are obtained
by wlroots through GetInstance/DeviceProcAddr and need no trampoline.
"""
import sys
import xml.etree.ElementTree as ET

registry = ET.parse(sys.argv[1]).getroot()
commands = {c.get('name') or c.findtext('proto/name'): c for c in registry.findall('commands/command')}
names = set()
for feature in registry.findall('feature'):
    if 'vulkan' not in feature.get('api', '').split(','):
        continue
    for requirement in feature.findall('require'):
        if requirement.get('api') not in (None, 'vulkan'):
            continue
        names.update(c.get('name') for c in requirement.findall('command'))
print('/* Generated from pinned vk.xml. Do not edit. */')
print('#include <vulkan/vulkan.h>\n#include <ps5wl_vulkan.h>\n#include <stdatomic.h>\n#include <stdio.h>\n#include <stdlib.h>')
for name in sorted(names):
    command = commands[name]
    while command.get('alias'):
        command = commands[command.get('alias')]
    proto = command.find('proto')
    return_type = proto.findtext('type')
    params = [p for p in command.findall('param') if p.get('api') in (None, 'vulkan')]
    declarations = ', '.join(''.join(p.itertext()) for p in params) or 'void'
    arguments = ', '.join(p.findtext('name') for p in params)
    print(f'VKAPI_ATTR {return_type} VKAPI_CALL {name}({declarations}) {{')
    print(f' static _Atomic(PFN_{name}) cached;')
    print(f' PFN_{name} function = atomic_load_explicit(&cached, memory_order_acquire);')
    print(' if (!function) {')
    print(f'  function = (PFN_{name})ps5wl_vulkan_symbol("{name}");')
    print(f'  if (!function) {{ fprintf(stderr, "RADV missing {name}\\n"); abort(); }}')
    print('  atomic_store_explicit(&cached, function, memory_order_release);\n }')
    print(f' {"return " if return_type != "void" else ""}function({arguments});\n}}')
