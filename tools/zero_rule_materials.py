#!/usr/bin/env python3
"""The pack modules whose every source is a material template (shaders\\*_templates\\...): the GLES backend's
HALO3_GLES_ZERO_RULE=materials compiles programs made only of them without the Xenos zero rule (IEEE multiplies) and
keeps the min form for the rest (the rasterizer's explicit shaders: post-processing, where a NaN spreads over the
screen). One module number per line.
  zero_rule_materials.py PACK.sources.tsv OUT.txt
"""
import sys

BACKSLASH = chr(92)
modules = {}
for line in open(sys.argv[1]):
    if line.startswith('#'):
        continue
    fields = line.rstrip('\n').split('\t')
    module = int(fields[2])
    material = all(len(s.split(BACKSLASH)) > 2 and s.split(BACKSLASH)[0] == 'shaders' and
                   s.split(BACKSLASH)[1].endswith('_templates') for s in fields[3].split('|'))
    modules[module] = modules.get(module, True) and material
with open(sys.argv[2], 'w') as out:
    for module in sorted(m for m, material in modules.items() if material):
        out.write('%d\n' % module)
print('%d of %d modules are material templates only' % (sum(modules.values()), len(modules)))
