import re, glob, os, sys
rows = []
for f in sorted(glob.glob('runs/*.txt')):
    name = os.path.basename(f)[:-4]
    if name.startswith('stats_') or name.startswith('je_'): continue
    t = open(f).read()
    def g(p, cast=float, default=None):
        m = re.search(p, t)
        return cast(m.group(1)) if m else default
    cold = g(r'cold=([0-9.]+)\n')
    reg = g(r'REGISTRY after Stage 3: ([0-9.]+) MiB')
    before = g(r'\(before ([0-9.]+) MiB\)')
    sav = g(r'saving ([0-9.]+) MiB')
    pct = g(r'saving [0-9.]+ MiB = ([0-9.]+)%')
    store = g(r'store [0-9.]+ MiB = ([0-9.]+) B/rec')
    payload = g(r'payload ([0-9.]+) B/rec')
    rss = g(r'delta Stage 3 .*RSS +([+-][0-9.]+) MiB')
    trim_ms = g(r'malloc_trim\(0\) took ([0-9.]+) ms')
    trim_ret = g(r'RSS returned by trim ([0-9.-]+) MiB')
    peak = g(r'transient peak of live chunks during the emulation: \+([0-9.]+) MiB')
    hwm = g(r'VmHWM ([0-9.]+) MiB')
    rss0 = g(r'\[before Stage 3\].* RSS=([0-9.]+)')
    s1a = g(r'Stage 1a emulation .*used +([+-][0-9.]+) MiB')
    s1a_rss = g(r'Stage 1a emulation .*RSS +([+-][0-9.]+) MiB')
    grow = g(r'growth test: .*RSS ([+-][0-9.]+) MiB')
    spill2 = g(r'\.\.\.and spilled: .*RSS ([+-][0-9.]+) MiB')
    rows.append((name, cold, payload, store, reg, sav, pct, rss, trim_ms, trim_ret, peak, (hwm - rss0) if hwm and rss0 else None, s1a, s1a_rss, grow, spill2))
hdr = ['run','cold','payload B','store B/rec','registry MiB','saving MiB','saving %','RSS delta','trim ms','trim ret','peak MiB','HWM-RSS0','1a used','1a RSS','grow RSS','spill2 RSS']
print('| ' + ' | '.join(hdr) + ' |')
print('|' + '---|' * len(hdr))
for r in rows:
    print('| ' + ' | '.join('' if x is None else (f'{x:.1f}' if isinstance(x, float) else str(x)) for x in r) + ' |')
