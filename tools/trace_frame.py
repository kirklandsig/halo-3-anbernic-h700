#!/usr/bin/env python3
"""Summarise one HALO3_TRACE_FRAME frame (the Vulkan renderer's per-draw trace): draws, clears, resolves, render-target
runs (passes) and the shaders, to size a renderer's per-frame work.

  trace_frame.py LOG
"""
import collections
import re
import sys

BS = chr(92)


def main():
    draws, ops = [], collections.Counter()
    for line in open(sys.argv[1], errors='replace'):
        m = re.match(r'trace (\w+) (\d+):?(.*)', line)
        if not m or m.group(1) == 'sampler':
            continue
        kind, rest = m.group(1), m.group(3)
        ops[kind] += 1
        if kind != 'draw':
            continue
        vs, ps = re.search(r'vs (\S+)', rest), re.search(r'ps (\S+)', rest)
        count, pt = re.search(r'count (\d+)', rest), re.search(r'pt (\d+)', rest)
        rt = re.search(r'rt0 (\S+) rt1 (\S+) ds (\S+)', rest)
        draws.append(dict(vs=vs.group(1) if vs else '?', ps=ps.group(1) if ps else '?',
                          count=int(count.group(1)) if count else 0, rt=rt.groups() if rt else None,
                          pt=pt.group(1) if pt else '?'))
    print('ops in frame:', dict(ops))
    print('draws:', len(draws), ' vertex/index count sum:', sum(d['count'] for d in draws))
    passes = []
    for d in draws:
        if not passes or passes[-1][0] != d['rt']:
            passes.append([d['rt'], 0])
        passes[-1][1] += 1
    print('render-target runs:', len(passes))
    for rt, n in passes[:80]:
        print(f'  {n:5d} draws  rt0/rt1/ds {rt}')
    short = lambda name: name.split(BS)[-1][:48]
    print('top pixel shaders:', collections.Counter(short(d['ps']) for d in draws).most_common(15))
    print('distinct ps:', len(set(d['ps'] for d in draws)), ' distinct vs:', len(set(d['vs'] for d in draws)))


if __name__ == '__main__':
    main()
