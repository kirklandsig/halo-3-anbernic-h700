#!/usr/bin/env python3
"""Link jobs for glsl_check from a version 5 (GLSL ES) shader pack's manifests, defining what the GLES backend would
when it links a program (shader_pack.h version 5): XE_LINKED, XE_LOC_L<n> dense over the slots the stages connect,
XE_ATTR_<k> dense, XE_VS_UNIT_<n> after the fragment shader's units, XE_TF<n>_3D for a fragment shader with more than
16 units, and XE_USER_CLIP (+ XE_LOC_CLIP0/1) on every fourth program.

  pairs.py PACK MODULES_DIR > jobs.txt      (PACK.sources.tsv, PACK.modules.tsv beside it; --xenos-modules DIR)

Programs (vertex + fragment modules as the game pairs them): an explicit shader's vertex and pixel shaders (the same
rasterizer tag); a render-method template's pixel shader with the vertex shader of its type ("shaders\\<type>" for
"shaders\\<type>_templates\\...") that feeds most of its inputs, and each vertex shader with the pixel shader of its
type it feeds best; other pixel shaders (the executable's) with the vertex shader feeding most of their inputs. Then
each rectangle-list GS between a vertex shader of its output set and one of that shader's fragment shaders, and the
water's tessellation pipeline (tess VS + TCS + the translated TES) with its fragment shaders. The interface
statistics go to stderr.
"""
import collections
import os
import sys

BS = chr(92)


def bits(x):
    return [i for i in range(32) if x >> i & 1]


def pop(x):
    return bin(x).count('1')


def main():
    pack, mods = sys.argv[1], os.path.abspath(sys.argv[2])
    modules = {}
    for line in open(pack + '.modules.tsv'):
        if line.startswith('#'):
            continue
        f = line.rstrip('\n').split('\t')
        units = [u for u in f[8].split(',') if u]
        modules[int(f[0])] = dict(stage=f[1], flags=int(f[2], 16), outputs=int(f[4], 16), inputs=int(f[5], 16),
                                  attributes=int(f[6], 16), units=units, label=f[11])
    sources = collections.defaultdict(set)  # module -> its tags
    for line in open(pack + '.sources.tsv'):
        if line.startswith('#'):
            continue
        f = line.rstrip('\n').split('\t')
        sources[int(f[2])].update(s for s in f[3].split('|') if s)
    vs_all = sorted(m for m, x in modules.items() if x['stage'] == 'vert' and x['label'] != 'tessellation VS')
    fs_all = sorted(m for m, x in modules.items() if x['stage'] == 'frag')
    tes_all = sorted(m for m, x in modules.items() if x['stage'] == 'tese')

    def rm_type(tag):  # shaders\<type>_templates\... -> shaders\<type>
        parts = tag.split(BS)
        if len(parts) == 3 and parts[0] == 'shaders' and parts[1].endswith('_templates'):
            return 'shaders' + BS + parts[1][:-len('_templates')]
        return None

    vs_by_tag = collections.defaultdict(list)
    for v in vs_all + tes_all:
        for s in sources[v]:
            vs_by_tag[s].append(v)
    best = lambda v, p: (pop(modules[v]['outputs'] & modules[p]['inputs']), -pop(modules[p]['inputs'] & ~modules[v]['outputs']), -v)
    pairs = set()
    fs_by_type = collections.defaultdict(list)
    for p in fs_all:
        cands = set()
        for s in sources[p]:
            cands.update(v for v in vs_by_tag.get(s, []) if modules[v]['stage'] == 'vert')  # explicit shaders
            t = rm_type(s)
            if t:
                cands.update(v for v in vs_by_tag.get(t, []) if modules[v]['stage'] == 'vert')
                fs_by_type[t].append(p)
        if not cands:
            cands = set(vs_all)
        v = max(cands, key=lambda v: best(v, p))
        pairs.add((v, p))
        for s in sources[p]:  # every vertex shader of an explicit shader with its pixel shader
            for v in vs_by_tag.get(s, []):
                if modules[v]['stage'] == 'vert':
                    pairs.add((v, p))
    for v in vs_all:
        cands = set()
        for s in sources[v]:
            cands.update(fs_by_type.get(s, []))
        if cands:
            pairs.add((v, max(cands, key=lambda p: best(v, p))))
    path = lambda m: '%s:%s/%d.%s' % (modules[m]['stage'], mods, m, modules[m]['stage'])

    def defines(stages, clip):
        vs, fs = stages[0] if modules[stages[0]]['stage'] != 'vert' or len(stages) < 4 else stages[2], stages[-1]
        out, inp = modules[vs]['outputs'], modules[fs]['inputs']
        d = ['XE_LINKED=1']
        connected = bits(out & inp)
        for i, n in enumerate(connected):
            d.append('XE_LOC_L%d=%d' % (n, i))
        if clip:
            d += ['XE_USER_CLIP=1', 'XE_LOC_CLIP0=%d' % len(connected), 'XE_LOC_CLIP1=%d' % (len(connected) + 1)]
        for i, k in enumerate(bits(modules[stages[0]]['attributes'])):
            d.append('XE_ATTR_%d=%d' % (k, i))
        fs_units = len(modules[fs]['units'])
        vs_units = max(len(modules[m]['units']) for m in stages[:-1])
        for n in range(vs_units):
            d.append('XE_VS_UNIT_%d=%d' % (n, fs_units + n))
        if fs_units > 16:
            for u in modules[fs]['units']:
                if u.startswith('3d:'):
                    d.append('XE_TF%s_3D=1' % u.split(':')[1].split('/')[0])
        return ';'.join(d), len(connected)

    jobs, connected = [], []
    for i, (v, p) in enumerate(sorted(pairs)):
        d, n = defines([v, p], i % 4 == 3)
        connected.append(n)
        jobs.append('X %s %s %s' % (d, path(v), path(p)))
    gs_jobs = 0
    for g, m in sorted(modules.items()):
        if m['stage'] != 'geom':
            continue
        for v, p in sorted(pairs):
            if modules[v]['outputs'] == m['outputs']:
                d, _ = defines([v, g, p], gs_jobs % 2 == 1)
                jobs.append('X %s %s %s %s' % (d, path(v), path(g), path(p)))
                gs_jobs += 1
                break
    tess = [k for k, m in modules.items() if m['label'] == 'tessellation VS'] + \
           [k for k, m in modules.items() if m['label'] == 'tessellation TCS']
    tess_jobs = 0
    for t in tes_all:
        cands = set()
        for s in sources[t]:
            cands.update(fs_by_type.get(s, []))
        for p in sorted(cands):
            d, _ = defines([tess[0], tess[1], t, p], tess_jobs % 2 == 1)
            jobs.append('X %s %s %s %s %s' % (d, path(tess[0]), path(tess[1]), path(t), path(p)))
            tess_jobs += 1
    for v, p in sorted(pairs)[:20]:  # without XE_LINKED: the ABI locations (Mesa has 32)
        jobs.append('X - %s %s' % (path(v), path(p)))
    print('\n'.join(jobs))
    print('programs: %d vertex/fragment pairs, %d with a rectangle-list GS, %d tessellation pipelines, 20 unlinked-'
          'location pairs' % (len(pairs), gs_jobs, tess_jobs), file=sys.stderr)
    vs = [modules[m] for m in vs_all + tes_all]
    print('interface: max VS/TES outputs %d, max FS inputs %d, max connected slots per pair %d (+2 with XE_USER_CLIP: '
          '%d, the Mali takes 15); pairs over 15: %d; connected-slot histogram %s' %
          (max(pop(m['outputs']) for m in vs), max(pop(modules[p]['inputs']) for p in fs_all), max(connected),
           max(connected) + 2, sum(1 for n in connected if n + 2 > 15), dict(sorted(collections.Counter(connected).items()))),
          file=sys.stderr)
    print('FS input histogram (all fragment modules): %s' % dict(sorted(collections.Counter(pop(modules[p]['inputs']) for p in fs_all).items())),
          file=sys.stderr)
    unfed = sum(1 for v, p in pairs if modules[p]['inputs'] & ~modules[v]['outputs'])
    print('pairs whose FS reads a slot the VS does not write (zero under XE_LINKED): %d' % unfed, file=sys.stderr)


main()
