#!/usr/bin/env python3
"""glsl_ssa.py MODULE.frag : symbolic trace of a translated Xenos pixel shader's main() (straight-line SSA:
vec4/float tN = ...; rK.mask = ...;) down to oC0, ignoring the zero rule (mix(x, 0, xe_zero4) -> x). Texture samples
become symbols (T<fetch><kind>#<n>, their coordinates listed). Prints the named subexpressions the output depends
on, then oC0."""
import re, struct, sys

path = sys.argv[1]
src = open(path).read()
main = src[src.index('\nvoid main()'):]
lines = main.split('\n')

defs = {}      # name -> expression (in order)


def name_of(expr):
    if len(expr) < 60 or re.fullmatch(r'[A-Za-z_][\w\.\[\]]*', expr):
        return expr
    for k, v in defs.items():
        if v == expr:
            return k
    k = 'e%d' % (len(defs) + 1)
    defs[k] = expr
    return k


def lit(hexv):
    f = struct.unpack('<f', struct.pack('<I', int(hexv, 16)))[0]
    return ('%.6g' % f)


val = {}   # t-variable -> list of component expressions (1 or 4)
reg = {}   # rK -> 4 component expressions
for i in range(32):
    reg['r%d' % i] = ['0'] * 4
reg['oC0'] = ['0'] * 4
reg['oC1'] = ['0'] * 4
SW = 'xyzw'


def comps(text):
    """The component expressions of an operand text (a variable with a swizzle, a constant row, a literal)."""
    text = text.strip()
    m = re.fullmatch(r'-\((.*)\)', text)
    if m:
        inner = comps(m.group(1))
        return None if inner is None else ['(-%s)' % c for c in inner]
    m = re.fullmatch(r'uintBitsToFloat\(uvec4\((0x\w+)u, (0x\w+)u, (0x\w+)u, (0x\w+)u\)\)', text)
    if m:
        return [lit(m.group(k)) for k in range(1, 5)]
    m = re.fullmatch(r'uintBitsToFloat\((0x\w+)u\)', text)
    if m:
        return [lit(m.group(1))]
    m = re.fullmatch(r'vec4\(([-\d\.e]+)\)', text)
    if m:
        return [m.group(1)] * 4
    m = re.fullmatch(r'xe_c_ps\[(\d+)\](?:\.(\w+))?', text)
    if m:
        sw = m.group(2) or 'xyzw'
        return ['c%s.%s' % (m.group(1), c) for c in sw]
    m = re.fullmatch(r'(t\d+|r\d+|xe_ps)(?:\.(\w+))?', text)
    if m:
        v = m.group(1)
        base = val.get(v) if v.startswith('t') or v == 'xe_ps' else reg.get(v)
        if base is None:
            return [v + '?'] * 4
        if m.group(2) is None:
            return list(base)
        return [base[SW.index(c)] if len(base) == 4 else base[0] for c in m.group(2)]
    m = re.fullmatch(r'[-\d\.]+', text)
    if m:
        return [text]
    m = re.fullmatch(r'FD(\d+)', text)
    if m:
        return ['fd%s' % m.group(1)]
    return None


def binop(a, b, op):
    n = max(len(a), len(b))
    a = a * n if len(a) == 1 else a
    b = b * n if len(b) == 1 else b
    out = []
    for x, y in zip(a, b):
        if op == '*' and (x == '0' or y == '0'):
            out.append('0')
        elif op == '*' and x == '1':
            out.append(y)
        elif op == '*' and y == '1':
            out.append(x)
        elif op == '+' and x == '0':
            out.append(y)
        elif op == '+' and y == '0':
            out.append(x)
        else:
            out.append(name_of('(%s %s %s)' % (x, op, y)))
    return out


samples = {}
skip_depth = 0
for line in lines:
    s = line.strip()
    if skip_depth:  # (inside a skipped block: the gamma sqrt branches)
        skip_depth += s.count('{') - s.count('}')
        continue
    if re.match(r'if \(\(\(xe_b\[', s):
        skip_depth = s.count('{') - s.count('}')
        continue
    if s.startswith('#') or not s or s.startswith('//'):
        continue
    s = re.sub(r'uintBitsToFloat\(xe_fetch_derived\[(\d+)\]\.y\)', r'FD\1', s)
    s = re.sub(r'mix\((t\d+), xe_pwl_gamma_to_linear\(\1\), t\d+\)', r'\1', s)
    m = re.fullmatch(r'(?:(?:vec4|float|vec2|vec3|bool|bvec4|uint|int) )?(t\d+) = (.*);', s)
    w = re.fullmatch(r'(r\d+|oC\d)(?:\.(\w+))? = (.+?);(?: //.*)?', s)
    if m:
        t, e = m.group(1), m.group(2)
        c = comps(e)
        if c is not None:
            val[t] = c
            continue
        mm = re.fullmatch(r'mix\((t\d+), vec4\(0\.0\), t\d+\)', e)
        if mm:
            val[t] = list(val[mm.group(1)])
            continue
        mm = re.fullmatch(r'xe_zero1\(.*\) \? 0\.0 : (t\d+)', e)
        if mm:
            val[t] = list(val[mm.group(1)])
            continue
        mm = re.fullmatch(r'\((\w+(?:\.\w+)?) >= (\w+(?:\.\w+)?)\) \? \1 : \2', e)
        if mm:
            val[t] = comps(mm.group(1))
            continue
        mm = re.fullmatch(r'mix\((t\d+), (t\d+), greaterThanEqual\(\2, \1\)\)', e)
        if mm:  # max(b, a) as the translator writes it
            a, b = val[mm.group(1)], val[mm.group(2)]
            val[t] = [name_of('max(%s, %s)' % (x, y)) for x, y in zip(b, a)]
            continue
        mm = re.fullmatch(r'(\S+) ([-+*/]) (\S+)', e)
        if mm:
            a, b = comps(mm.group(1)), comps(mm.group(3))
            if a is not None and b is not None:
                val[t] = binop(a, b, mm.group(2))
                continue
        mm = re.fullmatch(r'\((\S+) \* (\S+)\) \+ (\S+)', e)
        if mm:
            a, b, d = comps(mm.group(1)), comps(mm.group(2)), comps(mm.group(3))
            if None not in (a, b, d):
                val[t] = binop(binop(a, b, '*'), d, '+')
                continue
        mm = re.fullmatch(r'(\S+) \+ \(\((\S+) - (\S+)\) \* (\S+)\)', e)  # lerp
        if mm:
            a, b, f = comps(mm.group(1)), comps(mm.group(2)), comps(mm.group(4))
            val[t] = [name_of('mix(%s, %s, %s)' % (x, y, f[0])) for x, y in zip(a, b)]
            continue
        mm = re.fullmatch(r'texture\((xe_tf(\d+)_(\w+?)_s\d+), (.*?)(?:, t\d+)?\)', e)
        if mm:
            fetch, kind, coords = mm.group(2), mm.group(3), mm.group(4)
            key = 'T%s%s#%d' % (fetch, kind[0], len(samples))
            samples[key] = coords
            val[t] = ['%s.%s' % (key, c) for c in SW]
            continue
        mm = re.fullmatch(r'(abs|sqrt|inversesqrt|exp2|log2|floor|fract|clamp|max|min)\((.*)\)', e)
        if mm:
            args = [comps(a) for a in mm.group(2).split(', ')]
            if None not in args:
                n = max(len(a) for a in args)
                args = [a * n if len(a) == 1 else a for a in args]
                val[t] = [name_of('%s(%s)' % (mm.group(1), ', '.join(a[k] for a in args))) for k in range(n)]
                continue
        mm = re.fullmatch(r'vec4\((.*)\)', e)
        if mm:
            parts = [p.strip() for p in mm.group(1).split(',')]
            out = []
            for p in parts:
                c = comps(p)
                out.extend(c if c else [p])
            val[t] = out[:4]
            continue
        val[t] = [name_of(e)] * 4
    elif w:
        r, mask, srcv = w.groups()
        c = comps(srcv)
        if c is None:
            mi = re.fullmatch(r'xe_l(\d+)(?:\.(\w+))?', srcv)
            c = ['L%s.%s' % (mi.group(1), ch) for ch in (mi.group(2) or SW)] if mi else [name_of(srcv)] * 4
        mask = mask or 'xyzw'
        for k, ch in enumerate(mask):
            reg[r][SW.index(ch)] = c[k] if len(c) > k else c[0]
    elif s.startswith('xe_ps = '):
        mm = re.fullmatch(r'xe_ps = (t\d+);', s)
        if mm:
            val['xe_ps'] = val[mm.group(1)]


def deps(e, seen):
    for k in re.findall(r'\be\d+\b', e):
        if k not in seen:
            seen.add(k)
            deps(defs[k], seen)


seen = set()
for e in reg['oC0'][:3]:
    deps(e, seen)
for k in defs:
    if k in seen:
        print('%s = %s' % (k, defs[k]))
print('oC0.xyz =', reg['oC0'][:3])
print('samples:')
for k, v in samples.items():
    print(' ', k, v[:100])
