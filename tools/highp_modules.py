#!/usr/bin/env python3
"""The pack's modules of one stage made only of the given shader family, by source name (a rebuilt pack renumbers the
modules: only the list needs making again). One module number per line.
  highp_modules.py PACK.sources.tsv OUT.txt [FAMILY [STAGE]]
- default: the fragment modules of water_templates, for HALO3_GLES_HIGHP_LIST (half precision overflowed in the
  water shaders on the Mali-G31: white water in The Covenant);
- FAMILY foliage, STAGE vs: the foliage vertex shaders (source shaders\\foliage), for HALO3_GLES_STATIC_FOLIAGE.
"""
import sys

family = sys.argv[3] if len(sys.argv) > 3 else 'water_templates'
wanted_stage = sys.argv[4] if len(sys.argv) > 4 else 'ps'
modules = {}
for line in open(sys.argv[1]):
    if line.startswith('#'):
        continue
    stage, module, sources = line.rstrip('\n').split('\t')[1:4]
    if stage != wanted_stage:
        continue
    module = int(module)
    # (a source name: shaders\<family>[\<variant>])
    ours = all(s.split('\\')[1:2] == [family] for s in sources.split('|'))
    modules[module] = modules.get(module, True) and ours
listed = sorted(m for m, ours in modules.items() if ours)
with open(sys.argv[2], 'w') as out:
    for module in listed:
        out.write('%d\n' % module)
print('%d %s modules of %s only: %s' % (len(listed), wanted_stage, family, ' '.join(map(str, listed))))
