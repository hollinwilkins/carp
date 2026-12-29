#!/usr/bin/env python3
"""Extracts the subset of koivg.h that the koibl stages call into kvg_dev.h.

Usage: extract.py koivg.h out.h root1 root2 ...

koivg.h is parsed into top-level items (functions, typedefs, structs,
macros, tables); the closure of the roots over identifier references is
written in source order, each item preceded by its koivg.h line. Names in
SKIP are left out (the hand-written prelude in kvg_dev_prelude.h provides
them, or they are host-only)."""
import re, sys

src, out, roots = sys.argv[1], sys.argv[2], sys.argv[3:]
L = open(src).read().split('\n')

# Conditionals resolved as false: koivg's vector-extension variants need
# clang builtins (__builtin_shufflevector, __builtin_elementwise_*) that the
# tiles' GCC 9.2 lacks, so the device takes the portable #else variants.
# Lane-wise, both compute the same IEEE operations. Dropped lines become
# blank (line numbers stay koivg.h's).
FALSE = ['#if defined(__GNUC__) || defined(__clang__)',
         '#if (defined(__GNUC__) || defined(__clang__)) && defined(__has_builtin)',
         '#ifdef KVG__F4_ELEMENTWISE']
k = 0
while k < len(L):
    if L[k].strip() in FALSE:
        depth, j = 0, k
        while True:
            t = L[j].strip()
            if re.match(r'#\s*if', t): depth += 1
            if re.match(r'#\s*endif', t): depth -= 1
            if depth == 1 and t == '#else':
                L[j] = ''
                break
            if depth == 0:
                L[j] = ''
                break
            L[j] = ''
            j += 1
        # the #else branch stays; its #endif goes
        d2 = 1
        while d2:
            j += 1
            t = L[j].strip()
            if re.match(r'#\s*if', t): d2 += 1
            if re.match(r'#\s*endif', t): d2 -= 1
        L[j] = ''
    k += 1
IDENT = re.compile(r'[A-Za-z_][A-Za-z0-9_]*')
SKIP = set(open(__file__.replace('extract.py', 'extract.skip')).read().split()) if True else set()

items = []          # (start, end, names, text)
defs = {}           # name -> item index (first definition wins)

def add(start, end, names):
    text = '\n'.join(L[start:end + 1])
    items.append((start, end, names, text))
    for n in names:
        defs.setdefault(n, len(items) - 1)

ALGO = '''// koi_algo.h:278-313 (KOI_ALGO_PREFIX_SUM_U8_TAG), instantiated for {name}
static unsigned {name}_prefix_tag_words_n(const unsigned tags_n)
{{
    return (tags_n >> 2u) + ((tags_n & 3u) != 0u ? 1u : 0u);
}}
static {monoid} {name}_prefix_tag_monoid(const unsigned * const tag_words, const {monoid} * const word_monoids, const unsigned tag_i)
{{
    const unsigned word_i = tag_i >> 2u;
    const unsigned below = (1u << ((tag_i & 3u) * 8u)) - 1u;
    return {combine}(word_monoids[word_i], {from_input}(tag_words[word_i] & below, word_i));
}}
static {monoid} {name}_prefix_tag_monoid_inclusive(const unsigned * const tag_words, const {monoid} * const word_monoids, const unsigned tag_i)
{{
    const unsigned word_i = tag_i >> 2u;
    const unsigned through = 0xffffffffu >> ((3u - (tag_i & 3u)) * 8u);
    return {combine}(word_monoids[word_i], {from_input}(tag_words[word_i] & through, word_i));
}}'''
algo = {}
i, n = 0, len(L)
while i < n:
    line = L[i]
    s = line.strip()
    m = re.match(r'#define KOI_ALGO_(NAME|MONOID|COMBINE|FROM_INPUT)\s+(\w+)', line)
    if m: algo[m.group(1)] = m.group(2)
    if line.startswith('#include "koi_algo.h"') and 'NAME' in algo and 'FROM_INPUT' in algo:
        nm = algo['NAME']
        text = ALGO.format(name=nm, monoid=algo['MONOID'], combine=algo['COMBINE'], from_input=algo['FROM_INPUT'])
        items.append((i, i, [], text))
        for suf in ('_prefix_tag_words_n', '_prefix_tag_monoid', '_prefix_tag_monoid_inclusive'):
            defs.setdefault(nm + suf, len(items) - 1)
        algo = {}
        i += 1; continue
    if line.startswith('#define'):
        m = re.match(r'#define\s+([A-Za-z_][A-Za-z0-9_]*)', line)
        j = i
        while L[j].endswith('\\'): j += 1
        if m: add(i, j, [m.group(1)])
        i = j + 1; continue
    m = re.match(r'typedef\s+(struct|union)\s+(\w+)\s*\{.*\}\s*(\w+)\s*;\s*$', line)
    if m:  # a one-line typedef struct
        add(i, i, [m.group(2), m.group(3)])
        i += 1; continue
    if line.startswith('typedef') and line.rstrip().endswith(';') and '{' not in line:
        names = IDENT.findall(line.split('(')[0] if '(*' not in line else line)
        nm = re.findall(r'\(\s*\*\s*([A-Za-z_]\w*)\s*\)', line)
        add(i, i, [nm[0]] if nm else [names[-1]])
        i += 1; continue
    m = re.match(r'(typedef\s+)?(struct|union|enum)\s+([A-Za-z_]\w*)?\s*(\{.*)?$', line)
    if m and (line.rstrip().endswith('{') or (i + 1 < n and L[i + 1].strip() == '{')):
        j = i + 1
        while not (L[j].startswith('}') and ';' in L[j]): j += 1
        names = [m.group(3)] if m.group(3) else []
        tail = IDENT.findall(L[j])
        if tail: names.append(tail[-1])
        # enum constants
        if m.group(2) == 'enum':
            for k in range(i + 1, j):
                mm = re.match(r'\s*([A-Za-z_]\w*)\s*(=|,|$)', L[k])
                if mm: names.append(mm.group(1))
        add(i, j, names)
        i = j + 1; continue
    # a function definition: a column-0 line with '(' (not a prototype), then '{' at column 0
    if line and not line[0].isspace() and line[0] not in '#/{}' and '(' in line and '{' in line and s.endswith('}'):
        name = IDENT.findall(line.split('(')[0])[-1]
        add(i, i, [name])
        i += 1; continue
    if line and not line[0].isspace() and line[0] not in '#/{}' and '(' in line and not s.endswith(';'):
        j = i
        while j < n and L[j] != '{' and not L[j].rstrip().endswith(';') and L[j].strip() != '': j += 1
        if j < n and L[j] == '{':
            k = j + 1
            while L[k] != '}': k += 1
            name = IDENT.findall(line.split('(')[0])[-1]
            add(i, k, [name])
            i = k + 1; continue
    m = re.match(r'(static\s+)?(const\s+)?[\w\s\*]+?\b([A-Za-z_]\w*)\s*\[[^\]]*\]\s*=\s*$|(static\s+)?const\s+[\w\s]+\b([A-Za-z_]\w*)\s*\[[^\]]*\]\s*=\s*\{', line)
    if m and not line[0].isspace():
        j = i
        while not L[j].rstrip().endswith('};'): j += 1
        add(i, j, [m.group(3) or m.group(5)])
        i = j + 1; continue
    i += 1

want, todo, why = set(), [(r, None) for r in roots], {}
while todo:
    nm, parent = todo.pop()
    if nm in SKIP or nm not in defs: continue
    k = defs[nm]
    if k in want: continue
    want.add(k)
    why[nm] = parent
    code = re.sub(r'/\*.*?\*/', ' ', items[k][3], flags=re.S)
    code = re.sub(r'//[^\n]*', ' ', code)
    code = re.sub(r'"(\\.|[^"\\])*"', '""', code)
    for t in set(IDENT.findall(code)):
        if t in defs and defs[t] not in want and t not in SKIP: todo.append((t, nm))
import os
if os.environ.get('WHY'):
    for nm in os.environ['WHY'].split(','):
        chain = [nm]
        while why.get(chain[-1]): chain.append(why[chain[-1]])
        print(' <- '.join(chain), file=sys.stderr)

missing = [r for r in roots if r not in defs]
if missing: print('roots not found:', missing, file=sys.stderr)
# Hooks: koivg.h text replaced in the extracted copy, each found exactly
# once (koivg.h itself is unchanged). kvg__line_put's store goes through
# kvg_dev_line_put when the device program defines KVG_DEV_LINE_PUT
# (milestone5.md 4.3: geom's line window, which yields when full).
HOOKS = {
    'kvg__line_put': (
        '        lines[line_i] = (kvg__line){ .p0 = p0, .p1 = p1, .coverage_index = sink->coverage_index };',
        '#ifdef KVG_DEV_LINE_PUT\n'
        '        (void)lines;\n'
        '        kvg_dev_line_put(line_i, p0, p1, sink->coverage_index);\n'
        '#else\n'
        '        lines[line_i] = (kvg__line){ .p0 = p0, .p1 = p1, .coverage_index = sink->coverage_index };\n'
        '#endif'),
}
for nm, (a, b) in HOOKS.items():
    k = defs.get(nm)
    if k is None or k not in want: continue
    st, en, names, text = items[k]
    if text.count(a) != 1: sys.exit(f'hook {nm}: its text is not in koivg.h exactly once')
    items[k] = (st, en, names, text.replace(a, b))
with open(out, 'w') as f:
    f.write('// Generated by tools/kvg/extract.py from dependencies/koivg/koivg.h: do not edit.\n')
    f.write('// Roots: ' + ' '.join(roots) + '\n\n')
    for k in sorted(want, key=lambda k: items[k][0]):
        st, en, names, text = items[k]
        text = re.sub(r'\b__host__\s+', '', text)
        text = re.sub(r'\b__device__\s+', '', text)
        f.write(f'// koivg.h:{st + 1}\n{text}\n\n')
print(f'{len(want)} items, {sum(items[k][1] - items[k][0] + 1 for k in want)} lines', file=sys.stderr)
