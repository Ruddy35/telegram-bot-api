import re, glob, os
def val(t, p, cast=float):
    m = re.search(p, t); return cast(m.group(1)) if m else None
R = {}
for f in glob.glob('runs/*.txt'):
    n = os.path.basename(f)[:-4]; t = open(f).read()
    R[n] = dict(reg=val(t, r'REGISTRY after Stage 3: ([0-9.]+) MiB'), sav=val(t, r'saving ([0-9.]+) MiB'),
                pct=val(t, r'saving [0-9.]+ MiB = ([0-9.]+)%'), store=val(t, r'store [0-9.]+ MiB = ([0-9.]+) B/rec'),
                storemib=val(t, r'store ([0-9.]+) MiB = '), payload=val(t, r'payload ([0-9.]+) B/rec'),
                rss=val(t, r'delta Stage 3 .*RSS +([+-][0-9.]+) MiB'), trim=val(t, r'malloc_trim\(0\) took ([0-9.]+) ms'),
                trimret=val(t, r'RSS returned by trim ([0-9.-]+) MiB'),
                preg=val(t, r'REGISTRY \(used-heap delta of the build\): ([0-9.]+) MiB'),
                prss=val(t, r'REGISTRY \(used-heap .*; RSS ([0-9.]+) MiB'))
BASE = 606.2
out = []
P = out.append
P('## Table A: registry after Stage 3 alone (reference workload, glibc, used-heap delta; baseline 606.2 MiB)\n')
P('| store / codec | record payload B (95%) | store B/rec (95%) | 80%: registry / saving | 90%: registry / saving | 95%: registry / saving | RSS change at runtime (95%) |')
P('|---|---:|---:|---|---|---|---:|')
rows = [('malloc', 'tl', 'one malloc per record, TL of the node (prototype store_node), measured per node'),
        ('malloc', 'var', 'one malloc, varints and flags only, measured per node'),
        ('malloc', 'c1lit', 'one malloc, C1-style standalone C2+ record, literal remote_name (spec v1), measured'),
        ('malloc', 'c1canon', 'one malloc, standalone record with canonical remote_name, measured'),
        ('malloc', 'const155', 'one malloc, constant 155 B'), ('malloc', 'const95', 'one malloc, constant 95 B'),
        ('malloc', 'const80', 'one malloc, constant 80 B'), ('malloc', 'const56', 'one malloc, constant 56 B'),
        ('malloc', 'const43', 'one malloc, constant 43 B'),
        ('block', 'c2p', '4 KiB blocks, C2+ spec v1 (chains, literal remote_name), measured per node'),
        ('block', 'c2pcanon', '4 KiB blocks, C2+ with canonical remote_name, measured'),
        ('block', 'c1lit', '4 KiB blocks, standalone records (no chains), measured'),
        ('block', 'tl', '4 KiB blocks, TL record, measured'),
        ('block', 'const35', '4 KiB blocks, constant 35 B'), ('block', 'const43', '4 KiB blocks, constant 43 B'),
        ('block', 'const49', '4 KiB blocks, constant 49 B')]
for st, k, desc in rows:
    cells = []
    for c in ('0.80', '0.90', '0.95'):
        r = R.get(f'{st}_{k}_{c}')
        cells.append(f"{r['reg']:.1f} / -{r['sav']:.1f} ({r['pct']:.1f}%)" if r and r['reg'] else 'n/a')
    r = R.get(f'{st}_{k}_0.95')
    P(f"| {desc} | {r['payload']:.1f} | {r['store']:.1f} | {cells[0]} | {cells[1]} | {cells[2]} | {r['rss']:+.1f} MiB |")
P('\n## Table B: with Stage 1a (inline 8-B FileIdInfo) emulated before Stage 3\n')
P('| store / codec | 80% | 90% | 95% |')
P('|---|---|---|---|')
for st, k in (('malloc', 'tl'), ('malloc', 'c1lit'), ('block', 'c2p')):
    cells = []
    for c in ('0.80', '0.90', '0.95'):
        r = R.get(f's1a_{st}_{k}_{c}')
        cells.append(f"{r['reg']:.1f} / -{r['sav']:.1f} ({r['pct']:.1f}%)")
    P(f'| 1a + {st} {k} | ' + ' | '.join(cells) + ' |')
P('\n## Table C: production scaling (800 MiB reported; 193.8 MiB unexplained), registry after Stage 3 alone, MiB (saving)\n')
k2 = 800 / 606.2
P('| variant, cold share | (ii) more nodes, x1.320 | (iii) +193.8 MiB untouched | (i-a) +193.8 in node-owned slack, freed | (i-b) +193.8 in literal strings, carried in records (payload 0.9 of chunk, est.) |')
P('|---|---|---|---|---|')
for st, k in (('block', 'c2p'), ('block', 'c2pcanon'), ('malloc', 'c1lit'), ('malloc', 'tl')):
    for c in ('0.80', '0.90', '0.95'):
        r = R[f'{st}_{k}_{c}']; reg = r['reg']; cold = float(c); hot = 1 - cold
        a = reg * k2; b = reg + 193.8; ia = reg + 193.8 * hot; ib = reg + 193.8 * (hot + cold * 0.9)
        f = lambda x: f'{x:.0f} (-{800 - x:.0f}, {100 * (1 - x / 800):.0f}%)'
        P(f'| {st} {k}, {c} | {f(a)} | {f(b)} | {f(ia)} | {f(ib)} |')
P('\n## Table D: RSS realisation (glibc unless noted; 95% cold)\n')
P('| scenario | store / codec | registry MiB | RSS MiB (baseline built: 613.5 glibc, 605.9 jemalloc) |')
P('|---|---|---:|---:|')
for n, lab in (('block_c2p_0.95', 'spill at runtime, existing heap'), ('malloc_c1lit_0.95', 'spill at runtime, existing heap'),
               ('malloc_tl_0.95', 'spill at runtime, existing heap')):
    r = R[n]; P(f"| {lab} | {n[:-5]} | {r['reg']:.1f} | +{r['rss']:.1f} vs before; trim {r['trim']:.0f} ms returns {r['trimret']:.1f} |")
for n in ('progressive_block_c2p_0.05', 'progressive_malloc_c1lit_0.05', 'progressive_malloc_tl_0.05', 'progressive_block_c2pcanon_0.05',
          'progressive_block_c2p_0.10', 'progressive_malloc_c1lit_0.10', 'progressive_block_c2p_0.20', 'progressive_malloc_c1lit_0.20',
          'progressive_noise_block_c2p_0.05', 'progressive_noise_malloc_c1lit_0.05'):
    r = R[n]; P(f"| after restart: spill while the registry grows (hot = newest {n.split('_')[-1]}){' + noise' if 'noise' in n else ''} | {n} | {r['preg']:.1f} | {r['prss']:.1f} |")
open('runs/tables.md', 'w').write('\n'.join(out) + '\n')
print('\n'.join(out))
