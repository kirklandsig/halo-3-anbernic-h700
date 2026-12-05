#!/usr/bin/env python3
"""Converts the frame dumps of a run (HALO3_DUMP_FRAMES: frame_NNNN.ppm) to PNGs to view.

  ppm2png.py DUMP_DIR OUT_DIR PREFIX
"""
import os
import sys

from PIL import Image

src, out, prefix = sys.argv[1], sys.argv[2], sys.argv[3]
os.makedirs(out, exist_ok=True)
for name in sorted(os.listdir(src)):
    if name.endswith('.ppm'):
        target = os.path.join(out, '%s_%s.png' % (prefix, name[:-4]))
        Image.open(os.path.join(src, name)).save(target)
        print(target)
