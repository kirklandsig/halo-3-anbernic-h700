#!/usr/bin/env python3
"""Summarizes a tools/device/cpuprof.c sample file: per thread, the functions with the most samples where the thread was
(self) and anywhere on its stack (inclusive), symbolized with llvm-addr2line against the ARM64 build.
  cpuprof_report.py cpuprof.txt [binary] [top=25]
Addresses outside halo3_probe (libc, the Mali driver) are grouped as "[outside the game]".
"""
import collections
import os
import subprocess
import sys

path = sys.argv[1]
binary = sys.argv[2] if len(sys.argv) > 2 else os.path.expanduser('~/h700/halo3/tmp/probe64-a64/halo3_probe')
top = int(sys.argv[3]) if len(sys.argv) > 3 else 25
ADDR2LINE = '/usr/lib/llvm-22/bin/llvm-addr2line'
LINK_BASE = 0x200000

ranges, load_base, samples = [], None, []
for line in open(path):
    if line.startswith('map '):
        f = line.split()
        lo, hi = (int(x, 16) for x in f[1].split('-'))
        ranges.append((lo, hi))
        if int(f[3], 16) == 0 and load_base is None:
            load_base = lo
    elif line.startswith('samples'):
        print(line.strip())
    else:
        f = line.split()
        if f:
            samples.append((int(f[0]), [int(x, 16) for x in f[1:]]))


def inside(a):
    return any(lo <= a < hi for lo, hi in ranges)


addresses = sorted({a for _, s in samples for a in s if inside(a)})
names = {}
if addresses:
    vaddrs = [a - load_base + LINK_BASE for a in addresses]
    out = subprocess.run([ADDR2LINE, '-f', '-C', '-e', binary], input='\n'.join('0x%x' % v for v in vaddrs),
                         capture_output=True, text=True).stdout.splitlines()
    for i, a in enumerate(addresses):
        names[a] = out[2 * i] if 2 * i < len(out) else '?'


def name(a):
    return names.get(a, '?') if inside(a) else '[outside the game]'


by_thread = collections.defaultdict(list)
for tid, s in samples:
    by_thread[tid].append(s)
for tid, stacks in sorted(by_thread.items(), key=lambda kv: -len(kv[1])):
    n = len(stacks)
    if n < len(samples) * 0.03:
        continue
    print('\nthread %d: %d samples (%.0f%%)' % (tid, n, 100.0 * n / len(samples)))
    self_count = collections.Counter(name(s[0]) for s in stacks)
    incl = collections.Counter()
    for s in stacks:
        # the interrupted pc, then lr only when the pc is a leaf (lr often repeats the first return address)
        incl.update(set(name(a) for a in s))
    print('  self:')
    for fn, c in self_count.most_common(top):
        print('    %5.1f%% %s' % (100.0 * c / n, fn[:150]))
    print('  inclusive:')
    for fn, c in incl.most_common(top):
        print('    %5.1f%% %s' % (100.0 * c / n, fn[:150]))
