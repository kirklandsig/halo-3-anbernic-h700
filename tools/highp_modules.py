#!/usr/bin/env python3
"""The pack's fragment modules made only of the given template family (default the water's): the GLES backend's
HALO3_GLES_HIGHP_LIST keeps them at highp when HALO3_GLES_MEDIUMP is on (half precision overflowed in the water
shaders on the Mali-G31: white water in The Covenant). By source name, so a rebuilt pack (renumbered modules) only needs
the list made again. One module number per line.
  highp_modules.py PACK.sources.tsv OUT.txt [FAMILY]      e.g. FAMILY water_templates
"""
import sys

BACKSLASH = chr(92)
family = sys.argv[3] if len(sys.argv) > 3 else 'water_templates'
modules = {}
for line in open(sys.argv[1]):
    if line.startswith('#'):
        continue
    stage, module, sources = line.rstrip('\n').split('\t')[1:4]
    if stage != 'ps':
        continue
    ours = all(len(s.split(BACKSLASH)) > 2 and s.split(BACKSLASH)[1] == family for s in sources.split('|'))
    modules[int(module)] = modules.get(int(module), True) and ours
listed = sorted(m for m, ours in modules.items() if ours)
with open(sys.argv[2], 'w') as out:
    for module in listed:
        out.write('%d\n' % module)
print('%d fragment modules of %s only: %s' % (len(listed), family, ' '.join(map(str, listed))))
