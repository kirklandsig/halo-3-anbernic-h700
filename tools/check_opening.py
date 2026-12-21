#!/usr/bin/env python3
"""Compare warm-cache logs of The Covenant's opening with the camera left alone.

The normal launcher uses HALO3_FRAME_STATS=60. GLES logs a cumulative draw
count once per five frame reports. Exclude the load and compare the same
interval across builds. This is a smoke test. Check the captured frames too.
"""
import argparse
import re
import statistics
from pathlib import Path

DRAW = re.compile(r"gles: draws: (\d+) issued, (\d+) skipped")
WINDOW = re.compile(r"frame stats: frames (\d+)\.\.(\d+): ([\d.]+) ms/frame .*?p99 ([\d.]+), worst ([\d.]+) ms")


def opening(path):
    log = path.read_text(errors="replace")
    windows = [tuple(map(float, m)) for m in WINDOW.findall(log)]
    counts = [tuple(map(int, m)) for m in DRAW.findall(log)]
    if len(counts) < 2 or len(windows) < 10:
        raise ValueError("the first 600 frames must be logged")
    if any(row[:2] != (60 * i + 1, 60 * i + 60) for i, row in enumerate(windows[:10])):
        raise ValueError("expected contiguous 60-frame reports starting at frame 1")
    issued, skipped = (b - a for a, b in zip(*counts[:2]))
    if issued <= 0 or skipped < 0:
        raise ValueError("draw counters reset")
    # Reports and frame windows may be written in either order near the boundary.
    for i, match in enumerate(list(DRAW.finditer(log))[:2], 1):
        closed = len(WINDOW.findall(log, 0, match.start()))
        if closed not in (5 * i - 1, 5 * i):
            raise ValueError("draw report missing or not at the usual cadence")
    return issued / 300, skipped / 300, statistics.mean(w[2] for w in windows[5:10])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference", type=Path, help="known good opening log")
    parser.add_argument("logs", nargs="+", type=Path)
    parser.add_argument("--minimum", type=float, default=0.75,
                        help="warn below this fraction of reference draws (default 0.75)")
    args = parser.parse_args()
    if not (0 < args.minimum <= 1):
        parser.error("minimum must be in (0, 1]")
    try:
        target = opening(args.reference)[0]
    except (ValueError, OSError) as err:
        parser.error(f"{args.reference} — {err}")
    print("Opening, second 300 frames    issued/f  skipped/f  ms/frame   vs ref")
    result = 0
    for path in [args.reference, *args.logs]:
        try:
            draws, skipped, ms = opening(path)
        except (ValueError, OSError) as err:
            print(f"{path.name} — incomplete — {err}")
            result = 2
            continue
        low = draws < target * args.minimum
        print(f"{path.name:29} {draws:8.1f}  {skipped:9.1f}  {ms:8.2f}  {draws / target:7.1%}"
              + ("   LOW DRAW COUNT" if low else ""))
        result = max(result, int(low))
    return result


if __name__ == "__main__":
    raise SystemExit(main())
