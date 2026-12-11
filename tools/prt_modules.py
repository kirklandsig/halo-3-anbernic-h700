#!/usr/bin/env python3
"""The probe-lit pixel modules whose SH diffuse Halo 3 multiplies by a per-vertex PRT visibility, xe_l7.x (the static
PRT entry points: the trunk under a pine's canopy is dark from it), for HALO3_GLES_HANDHELD_PRT_LIST
(gles_backend.cpp handheld_main: the probe light x xe_l7.x). A rebuilt pack renumbers the modules: make the list again.
  prt_modules.py MODS_DIR OUT.txt
MODS_DIR: the pack's translated modules as N.frag (~/h700/glsl-work/mods3). A module qualifies when it reads the probe
(c_ps[1..4] and [10], gles_backend.cpp sh_constants) and glsl_ssa.py's trace has (c1.x * 0.886227 + ...) * 0.31831
times L7.x."""
import glob, os, re, subprocess, sys

mods, out_path = sys.argv[1], sys.argv[2]
ssa = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'glsl_ssa.py')
listed = []
for path in sorted(glob.glob(os.path.join(mods, '*.frag')), key=lambda p: int(os.path.basename(p).split('.')[0])):
    text = open(path, errors='replace').read()
    if not all(r in text for r in ('xe_c_ps[1].', 'xe_c_ps[2].', 'xe_c_ps[3].', 'xe_c_ps[4].', 'xe_c_ps[10].')):
        continue
    if '= xe_l7;' not in text:
        continue
    trace = subprocess.run([sys.executable, ssa, path], capture_output=True, text=True, timeout=120).stdout
    if any(re.search(r'\* 0\.31831\) \* L7\.x\)', line) for line in trace.splitlines() if 'c1.x * 0.886227' in line):
        listed.append(int(os.path.basename(path).split('.')[0]))
with open(out_path, 'w') as out:
    for module in listed:
        out.write('%d\n' % module)
print('%d PRT modules: %s' % (len(listed), ' '.join(map(str, listed))))
