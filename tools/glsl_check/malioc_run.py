#!/usr/bin/env python3
"""Arm Mali Offline Compiler over a version 5 pack's GLSL modules for one core, with the defines the GLES backend
would give each module alone (XE_LINKED and dense XE_LOC_L<n> / XE_ATTR_<k>; XE_TF<n>_3D past 16 units).

  malioc_run.py PACK MODULES_DIR OUT.tsv [--core Mali-G31] [--stage frag] [--every N] [--modules 1,2,...] [-j 12] [-D NAME=VALUE ...]
Writes per module: stage, ok, longest / shortest path cycles of the bound pipeline, the bound pipelines, work and
uniform registers, stack spill bytes, thread occupancy, the first error line; then prints a summary per stage.
"""
import argparse
import collections
import json
import os
import statistics
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

MALIOC = os.path.expanduser('~/halo/deps/arm/Arm_Performance_Studio_2025.5/mali_offline_compiler/malioc')


def bits(x):
    return [i for i in range(32) if x >> i & 1]


def run(job):
    path, stage, defines, core = job
    cmd = [MALIOC, '--core', core, '--format', 'json']
    for d in defines:
        cmd += ['-D', d]
    r = subprocess.run(cmd + [path], capture_output=True, text=True)
    row = dict(stage=stage, ok=False, longest=None, shortest=None, total=None, bound='', work=None, uniform=None,
               spill=None, occupancy=None, error='')
    try:
        d = json.loads(r.stdout)
        s = d['shaders'][0]
        errors = [e for e in s.get('errors', [])] if 'errors' in s else []
        v = [v for v in s.get('variants', []) if v['name'] == 'Main'] or s.get('variants', [])
        if not v:
            row['error'] = (' '.join(map(str, s.get('warnings', []) + errors)) or r.stderr or r.stdout)[:300]
            return path, row
        p = v[0]['performance']
        props = {x['name']: x['value'] for x in v[0]['properties']}
        # a path through a loop has no static length: its cycle counts are null (reported as unbounded, -1)
        cycles = lambda path: max((c if c is not None else -1.0) for c in p[path]['cycle_count'])
        row.update(ok=True, longest=cycles('longest_path_cycles'), shortest=cycles('shortest_path_cycles'),
                   total=cycles('total_cycles'),
                   bound='+'.join(b or 'unknown' for b in p['longest_path_cycles']['bound_pipelines']),
                   work=props.get('work_registers_used'),
                   uniform=props.get('uniform_registers_used'), spill=props.get('stack_spill_bytes'),
                   occupancy=props.get('thread_occupancy'))
    except Exception as e:
        lines = [l for l in (r.stdout + r.stderr).splitlines() if 'rror' in l]
        row['error'] = ('%s: %s' % (type(e).__name__, e) + ' | ' + (lines[0] if lines else (r.stdout + r.stderr).strip()[:200]))[:300]
    return path, row


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('pack')
    ap.add_argument('mods')
    ap.add_argument('out')
    ap.add_argument('--core', default='Mali-G31')
    ap.add_argument('--stage', default='')
    ap.add_argument('--every', type=int, default=1)
    ap.add_argument('--modules', default='')
    ap.add_argument('-j', type=int, default=12)
    ap.add_argument('-D', action='append', default=[])
    a = ap.parse_args()
    jobs = []
    for line in open(a.pack + '.modules.tsv'):
        if line.startswith('#'):
            continue
        f = line.rstrip('\n').split('\t')
        mi, stage = int(f[0]), f[1]
        if a.stage and stage != a.stage:
            continue
        if mi % a.every or (a.modules and str(mi) not in a.modules.split(',')):
            continue
        outputs, inputs, attributes = int(f[4], 16), int(f[5], 16), int(f[6], 16)
        units = [u for u in f[8].split(',') if u]
        d = ['XE_LINKED=1'] + list(a.D)
        slots = inputs if stage == 'frag' else outputs
        for i, n in enumerate(bits(slots)):
            d.append('XE_LOC_L%d=%d' % (n, i))
        for i, k in enumerate(bits(attributes)):
            d.append('XE_ATTR_%d=%d' % (k, i))
        if len(units) > 16:
            d += ['XE_TF%s_3D=1' % u.split(':')[1].split('/')[0] for u in units if u.startswith('3d:')]
        jobs.append((os.path.join(a.mods, '%d.%s' % (mi, stage)), stage, d, a.core))
    with ThreadPoolExecutor(a.j) as ex:
        results = list(ex.map(run, jobs))
    with open(a.out, 'w') as o:
        o.write('# module\tstage\tok\tlongest\tshortest\ttotal\tbound\twork_regs\tuniform_regs\tspill_bytes\toccupancy\terror\n')
        for path, r in results:
            o.write('%s\t%s\t%d\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' % (os.path.basename(path), r['stage'], r['ok'], r['longest'],
                    r['shortest'], r['total'], r['bound'], r['work'], r['uniform'], r['spill'], r['occupancy'], r['error']))
    by = collections.defaultdict(list)
    for path, r in results:
        by[r['stage']].append((path, r))
    for stage, rows in sorted(by.items()):
        compiled = [r for _, r in rows if r['ok']]
        ok = [r for r in compiled if r['longest'] >= 0]
        print('%s: %d / %d compiled (%d with a loop: no static longest path)' % (stage, len(compiled), len(rows),
                                                                               len(compiled) - len(ok)))
        if ok:
            ls = sorted(r['longest'] for r in ok)
            q = lambda f: ls[min(len(ls) - 1, int(f * len(ls)))]
            print('  longest path cycles (bound pipeline): median %.2f, p90 %.2f, max %.2f; spilling: %d; occupancy < 100%%: %d'
                  % (statistics.median(ls), q(0.9), ls[-1], sum(1 for r in compiled if r['spill']),
                     sum(1 for r in compiled if (r['occupancy'] or 100) < 100)))
            print('  bound: %s' % dict(collections.Counter(r['bound'] for r in ok).most_common()))
            worst = sorted(((r['longest'], os.path.basename(p), r['bound']) for p, r in rows if r['ok'] and r['longest'] >= 0), reverse=True)[:5]
            print('  worst: %s' % ', '.join('%s %.2f (%s)' % (n, c, b) for c, n, b in worst))
        looped = sorted(r['total'] for r in compiled if r['longest'] < 0 and r['total'] is not None and r['total'] >= 0)
        if looped:
            print('  with a loop: total cycles (every instruction once) median %.2f, p90 %.2f, max %.2f'
                  % (statistics.median(looped), looped[min(len(looped) - 1, int(0.9 * len(looped)))], looped[-1]))
        if compiled:
            tot = sorted(r['total'] for r in compiled if r['total'] is not None and r['total'] >= 0)
            print('  all: total cycles median %.2f, p90 %.2f; over 32 work registers (half occupancy): %d, spilling: %d'
                  % (statistics.median(tot), tot[min(len(tot) - 1, int(0.9 * len(tot)))],
                     sum(1 for r in compiled if (r['work'] or 0) > 32), sum(1 for r in compiled if r['spill'])))
        for p, r in rows:
            if not r['ok']:
                print('  FAIL %s: %s' % (os.path.basename(p), r['error']))


main()
