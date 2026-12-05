#!/usr/bin/env python3
"""Summarise the null device's frame report (port/sdk/runtime/null_frame_stats.c) from a run log.

  nfs_report.py RUN.log [--skip N]   (N windows skipped as loading; default: up to the first window at >= 29 fps)

Prints one row per window, then the steady state: windows below 30 fps, the worst frame, CPU per frame (all threads,
presenting thread, the busiest thread), rss.
"""
import re
import sys

PAT = re.compile(r'null frames (\d+): ([\d.]+) fps, ([\d.]+) ms/frame \(([\d.]+)-([\d.]+)\), presenting thread ([-\d.]+) ms cpu, '
                 r'all threads ([\d.]+) ms cpu, rss (\d+) MB; threads \(ms cpu/frame\):(.*)')


def main():
    path = sys.argv[1]
    skip = None
    if '--skip' in sys.argv:
        skip = int(sys.argv[sys.argv.index('--skip') + 1])
    rows = []
    for line in open(path, errors='replace'):
        m = PAT.search(line)
        if not m:
            continue
        threads = [t.split(':') for t in m.group(9).split()]
        top = max(threads, key=lambda t: float(t[1])) if threads else ('-', '0')
        rows.append(dict(fps=float(m.group(2)), ms=float(m.group(3)), lo=float(m.group(4)), hi=float(m.group(5)),
                         present=float(m.group(6)), cpu=float(m.group(7)), rss=int(m.group(8)), top=top,
                         threads=m.group(9).strip()))
    if not rows:
        print('no frame report lines')
        return
    if skip is None:
        skip = next((i for i, r in enumerate(rows) if r['fps'] >= 29.0), len(rows))
    for i, r in enumerate(rows):
        mark = ' ' if i >= skip else 'L'
        print(f"{mark}{i:3d} {r['fps']:5.1f} fps  worst {r['hi']:7.1f} ms  cpu {r['cpu']:6.1f}  present {r['present']:5.1f}  "
              f"top {r['top'][0]}:{r['top'][1]:>5}  rss {r['rss']}")
    steady = rows[skip:]
    if not steady:
        return
    below = [i + skip for i, r in enumerate(steady) if r['fps'] < 29.5]
    worst = max(steady, key=lambda r: r['hi'])
    n = len(steady)
    print(f"\nsteady state ({n} windows after {skip} loading): {sum(r['fps'] for r in steady) / n:.1f} fps average, "
          f"{len(below)} windows under 29.5 fps {below[:12]}, worst frame {worst['hi']:.1f} ms; "
          f"cpu/frame {sum(r['cpu'] for r in steady) / n:.1f} (max {max(r['cpu'] for r in steady):.1f}), "
          f"busiest thread {sum(float(r['top'][1]) for r in steady) / n:.1f} (max {max(float(r['top'][1]) for r in steady):.1f}); "
          f"rss max {max(r['rss'] for r in rows)} MB")


if __name__ == '__main__':
    main()
