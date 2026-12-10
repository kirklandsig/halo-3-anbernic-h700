#!/usr/bin/env python3
"""Summarizes a tools/device/slowprof.c session: the frame-time distribution (eglSwapBuffers to eglSwapBuffers), and
for slow frames against normal ones, each thread's CPU per frame and the functions whose time grows the most (self
and inclusive, ms per frame), symbolized with llvm-addr2line against the ARM64 build.
  slowprof_report.py slowprof.bin [binary] [--slow MS] [--top N] [--worst N] [--from FRAME] [--to FRAME] [--abs]
  [--threads TID,TID]
With --abs the lists rank by ms per frame over every selected frame, and time in a library names its game caller.
A sample taken while frame f+1 is being made (f swaps done) is counted to frame f+1: the interval from swap f to
swap f+1. CPU per sample = the sampling period (SLOWPROF_US, 1 ms by default; --us to change).
"""
import argparse
import bisect
import collections
import functools
import os
import struct
import subprocess

ap = argparse.ArgumentParser()
ap.add_argument('file')
ap.add_argument('binary', nargs='?', default=os.path.expanduser('~/h700/halo3/tmp/probe64-a64/halo3_probe'))
ap.add_argument('--slow', type=float, default=40.0, help='a frame at least this long (ms) is slow')
ap.add_argument('--top', type=int, default=18)
ap.add_argument('--worst', type=int, default=12, help='frames to list one by one')
ap.add_argument('--us', type=float, default=0.0, help='the sampling period (default: 1000 for version 1 files, 2000 after)')
ap.add_argument('--from', dest='first', type=int, default=0)
ap.add_argument('--to', dest='last', type=int, default=1 << 30)
ap.add_argument('--abs', action='store_true', help='rank functions by ms per frame over all selected frames')
ap.add_argument('--threads', default='', help='only these thread ids (comma-separated) in the function lists')
ap.add_argument('--sites', default='', help='list the call sites (source lines) in this function through which '
                'the samples pass, over the slow frames (every selected one with --abs): what of it costs')
ap.add_argument('--callers', default='', help='list the call chains (3 callers up) through this function instead, '
                'over the slow frames (every selected one with --abs)')
ap.add_argument('--skip-long', type=float, default=1000.0, help='frames longer than this (loads) are left out')
args = ap.parse_args()
ADDR2LINE = '/usr/lib/llvm-22/bin/llvm-addr2line'
LINK_BASE = 0x200000

data = open(args.file, 'rb').read()
assert data[:4] == b'SPRF', 'not a slowprof file'
version, = struct.unpack_from('<I', data, 4)
pos = 8
period_us = 0
if version >= 3:
    period_us, = struct.unpack_from('<I', data, 8)
    pos = 12
samples, swaps, maps, threads, cpu_marks = [], {}, [], {}, collections.defaultdict(list)
while pos + 4 <= len(data):
    kind, = struct.unpack_from('<I', data, pos)
    pos += 4
    if kind == 1:
        if version >= 2:
            if pos + 24 > len(data):
                break
            tid, frame, ns, flags, n = struct.unpack_from('<IIQII', data, pos)
            pos += 24
        else:
            if pos + 20 > len(data):
                break
            tid, frame, ns, n = struct.unpack_from('<IIQI', data, pos)
            flags = 0
            pos += 20
        if pos + 8 * n > len(data):
            break
        pcs = struct.unpack_from('<%dQ' % n, data, pos)
        pos += 8 * n
        samples.append((tid, frame, ns, pcs, flags))
    elif kind == 4:
        tid, ns, cpu = struct.unpack_from('<IQQ', data, pos)
        pos += 20
        cpu_marks[tid].append((ns, cpu))
    elif kind == 2:
        frame, ns = struct.unpack_from('<IQ', data, pos)
        pos += 12
        swaps[frame] = ns
    elif kind == 3:
        length, = struct.unpack_from('<I', data, pos)
        pos += 4
        line = data[pos:pos + length].decode(errors='replace').strip()
        pos += length
        if line.startswith('thread '):
            f = line.split(None, 2)
            threads[int(f[1])] = f[2] if len(f) > 2 else ''
        else:
            maps.append(line)
    else:
        print('bad record kind %d at %d' % (kind, pos))
        break
sample_ms = (args.us or period_us or (1000.0 if version < 2 else 2000.0)) / 1000.0

# mappings: the game's (for addr2line) and the libraries' (named by file)
game_ranges, lib_ranges, load_base = [], [], None
for line in maps:
    f = line.split()
    lo, hi = (int(x, 16) for x in f[0].split('-'))
    path = f[5] if len(f) > 5 else '?'
    if path.endswith('halo3_probe'):
        game_ranges.append((lo, hi))
        if int(f[2], 16) == 0 and load_base is None:
            load_base = lo
    else:
        lib_ranges.append((lo, hi, os.path.basename(path)))


def in_game(a):
    return any(lo <= a < hi for lo, hi in game_ranges)


def lib_of(a):
    for lo, hi, p in lib_ranges:
        if lo <= a < hi:
            return '[%s]' % p
    return '[outside the game]'


# frame intervals
frames = sorted(swaps)
interval = {}
for a, b in zip(frames, frames[1:]):
    if b == a + 1:
        interval[b] = (swaps[b] - swaps[a]) / 1e6
sel = {f: ms for f, ms in interval.items() if args.first <= f <= args.last and ms < args.skip_long}
vals = sorted(sel.values())


def pct(p):
    return vals[min(len(vals) - 1, int(p * len(vals)))] if vals else 0.0


print('%d samples, %d frames (%d in range, %d longer than %.0f ms left out)' % (
    len(samples), len(interval), len(sel), sum(1 for f, ms in interval.items()
                                              if args.first <= f <= args.last and ms >= args.skip_long),
    args.skip_long))
if vals:
    print('frame ms: p50 %.1f p90 %.1f p99 %.1f max %.1f; >=34: %.1f%%, >=40: %.1f%%, >=50: %.1f%%, >=100: %d frames' % (
        pct(0.5), pct(0.9), pct(0.99), vals[-1], 100.0 * sum(v >= 34 for v in vals) / len(vals),
        100.0 * sum(v >= 40 for v in vals) / len(vals), 100.0 * sum(v >= 50 for v in vals) / len(vals),
        sum(v >= 100 for v in vals)))
    hist = collections.Counter(min(int(v // 5) * 5, 150) for v in vals)
    print('histogram (5 ms bins): ' + ' '.join('%d:%d' % (k, hist[k]) for k in sorted(hist)))

slow = {f for f, ms in sel.items() if ms >= args.slow}
normal = {f for f, ms in sel.items() if ms < 34.5}
print('slow frames (>= %.0f ms): %d (%.1f%%), normal (< 34.5 ms): %d' % (args.slow, len(slow), 100.0 * len(slow) / max(1, len(sel)), len(normal)))

# symbolize
addresses = sorted({a for s in samples for a in s[3] if in_game(a)})
names = {}
if addresses and load_base is not None and os.path.exists(args.binary):
    vaddrs = [a - load_base + LINK_BASE for a in addresses]
    out = subprocess.run([ADDR2LINE, '-f', '-C', '-e', args.binary], input='\n'.join('0x%x' % v for v in vaddrs),
                         capture_output=True, text=True).stdout.splitlines()
    for i, a in enumerate(addresses):
        names[a] = out[2 * i] if 2 * i < len(out) else '?'


@functools.lru_cache(maxsize=None)  # (a few thousand distinct addresses, millions of lookups)
def name(a):
    if in_game(a):
        n = names.get(a, '?')
        return n.replace('(anonymous namespace)::', '').split('(')[0][:110]
    return lib_of(a)


def frame_of(s):
    return s[1] + 1


def first_game(s):
    for a in s[3][1:]:
        if in_game(a):
            return name(a)
    return '?'


def self_name(s):
    """the interrupted function, or for a thread waiting in a system call, what it waits in"""
    if s[4] & 1:
        return '[wait] ' + first_game(s)
    if args.abs and not in_game(s[3][0]):
        return '%s <- %s' % (lib_of(s[3][0]), first_game(s))
    return name(s[3][0])


by_frame = collections.defaultdict(list)
for s in samples:
    by_frame[frame_of(s)].append(s)

# threads: label by the most common inclusive function
tid_samples = collections.Counter(s[0] for s in samples)
main_threads = [t for t, c in tid_samples.most_common() if c >= len(samples) * 0.02]


def thread_label(t):
    c = collections.Counter()
    for s in samples:
        if s[0] == t:
            c.update(set(name(a) for a in s[3][2:8]))
    top = [n for n, _ in c.most_common(3) if not n.startswith('[')]
    return '%d %s (%s)' % (t, threads.get(t, ''), ', '.join(top[:2]))


labels = {t: thread_label(t) for t in main_threads}


def per_frame(frameset, key):
    """ms per frame of each key (thread, name) over the frames."""
    c = collections.Counter()
    for f in frameset:
        for s in by_frame.get(f, ()):
            for k in key(s):
                c[k] += sample_ms
    n = max(1, len(frameset))
    return {k: v / n for k, v in c.items()}


print('\nms per frame by thread, running (not in a system call) and waiting, slow / normal frames:')
ts = per_frame(slow, lambda s: [(s[0], s[4] & 1)])
tn = per_frame(normal, lambda s: [(s[0], s[4] & 1)])
for t in main_threads:
    print('  run %6.1f / %6.1f   wait %6.1f / %6.1f   %s' % (ts.get((t, 0), 0.0), tn.get((t, 0), 0.0),
                                                         ts.get((t, 1), 0.0), tn.get((t, 1), 0.0), labels[t]))
# exact CPU per thread over the whole selection (schedstat marks every 0.5 s)
if cpu_marks:
    t0 = swaps.get(min(sel), 0) if sel else 0
    t1 = swaps.get(max(sel), 0) if sel else 0
    print('on-CPU share over the selected frames (schedstat):')
    for t in main_threads:
        m = [(ns, c) for ns, c in cpu_marks.get(t, []) if t0 <= ns <= t1]
        if len(m) >= 2:
            print('  %5.1f%%  %s' % (100.0 * (m[-1][1] - m[0][1]) / max(1, m[-1][0] - m[0][0]), labels[t]))


only = {int(t) for t in args.threads.split(',') if t}

frames_of = sel if args.abs else slow  # --sites / --callers: the slow frames unless --abs


def picked_samples():
    for f in frames_of:
        for s in by_frame.get(f, ()):
            if not only or s[0] in only:
                yield s


if args.sites:
    c = collections.Counter()
    match = {a for a in addresses if name(a).startswith(args.sites)}
    for s in picked_samples():
        for i, a in enumerate(s[3]):
            if a in match:
                # the leaf's own line when the function itself runs, else the return address of its call
                c[(a if i == 0 else a - 4, s[4] & 1)] += sample_ms
                break
    sites = sorted({a for a, _ in c})
    lines = {}
    if sites and load_base is not None and os.path.exists(args.binary):
        out = subprocess.run([ADDR2LINE, '-a', '-i', '-C', '-f', '-e', args.binary],
                             input='\n'.join('0x%x' % (a - load_base + LINK_BASE) for a in sites) + '\n',
                             capture_output=True, text=True).stdout.splitlines()
        # per address: its "0x..." line, then (function, file:line) pairs from the innermost inlined frame out;
        # shown: the innermost line, and the outer lines it was inlined at
        blocks, current = [], None
        for line in out:
            if line.startswith('0x'):
                current = []
                blocks.append(current)
            elif current is not None and line.strip():
                current.append(line)
        for a, b in zip(sites, blocks):
            pairs = [(b[j], b[j + 1].split('/')[-1]) for j in range(0, len(b) - 1, 2)]
            lines[a] = ' < '.join('%s %s' % (loc, fn.split('(')[0][-40:]) for fn, loc in pairs[:3])
    by_line = collections.Counter()
    for (a, wait), v in c.items():
        by_line[(lines.get(a, '0x%x' % a), wait)] += v
    print('\ncall sites in %s, ms per %s frame:' % (args.sites, 'selected' if args.abs else 'slow'))
    for (line, wait), v in by_line.most_common(args.top):
        print('  %6.2f  %s%s' % (v / max(1, len(frames_of)), '[wait] ' if wait else '', line[:200]))
    raise SystemExit

if args.callers:
    c = collections.Counter()
    for s in picked_samples():
        ns = [name(a) for a in s[3]]
        for i, n in enumerate(ns):
            if n.startswith(args.callers):
                up = [m for j, m in enumerate(ns[i + 1:]) if m != (ns[i + j] if j else n)]  # runs collapsed
                c[(s[0], ' <- '.join(up[:3]))] += sample_ms
                break
    print('\ncall chains through %s, ms per %s frame:' % (args.callers, 'selected' if args.abs else 'slow'))
    for (t, chain), v in c.most_common(args.top):
        print('  %6.2f  %d  %s' % (v / max(1, len(frames_of)), t, chain[:220]))
    raise SystemExit


def report(kind, key):
    if args.abs:
        print('\n%s: functions by ms per frame over the %d selected frames, per thread' % (kind, len(sel)))
        a = per_frame(set(sel), key)
        for t in main_threads:
            if only and t not in only:
                continue
            rows = sorted(((v, k[1]) for k, v in a.items() if k[0] == t), reverse=True)
            print('  thread %s' % labels[t])
            for v, n in rows[:args.top]:
                if v < 0.1:
                    break
                print('    %6.2f  %s' % (v, n))
        return
    print('\n%s: functions by extra ms per slow frame (slow - normal), per thread' % kind)
    a = per_frame(slow, key)
    b = per_frame(normal, key)
    for t in main_threads:
        if only and t not in only:
            continue
        rows = sorted(((a.get(k, 0.0) - b.get(k, 0.0), a.get(k, 0.0), b.get(k, 0.0), k[1]) for k in set(a) | set(b)
                       if k[0] == t), reverse=True)
        print('  thread %s' % labels[t])
        for d, x, y, n in rows[:args.top]:
            if d < 0.15:
                break
            print('    %+6.2f  (%6.2f / %6.2f)  %s' % (d, x, y, n))


report('self', lambda s: [(s[0], self_name(s))])
report('inclusive', lambda s: [(s[0], n) for n in set(name(a) for a in s[3])] + ([(s[0], '[waiting]')] if s[4] & 1 else []))

print('\nworst frames:')
for f, ms in sorted(sel.items(), key=lambda kv: -kv[1])[:args.worst]:
    ss = by_frame.get(f, [])
    per_t = collections.Counter(s[0] for s in ss)
    print('  frame %d: %.1f ms, %d samples: %s' % (f, ms, len(ss), ', '.join('%d:%d' % kv for kv in per_t.most_common(4))))
    for t, _ in per_t.most_common(2):
        c = collections.Counter()
        for s in ss:
            if s[0] == t:
                c.update(set(name(a) for a in s[3]) | ({'[waiting]'} if s[4] & 1 else set()))
        print('     %d: %s' % (t, '; '.join('%s %d' % (n[:60], k) for n, k in c.most_common(7))))
