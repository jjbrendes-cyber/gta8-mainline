"""Compare the tables in gta8-cpufreq.c with the tablet's own device tree. Run: python -I check-tables.py"""
import os, re
here = os.path.dirname(os.path.abspath(__file__))
c = open(os.path.join(here, 'gta8-cpufreq.c'), encoding='utf-8').read()
d = open(os.path.join(here, '..', 'display', 'live.dts'), encoding='utf-8', errors='replace').read()
bad = 0

def chk(what, ok):
    global bad
    print(('ok   ' if ok else 'BAD  ') + what)
    bad += not ok

def cells(name, nth=0):
    m = re.findall(r'^\s*' + re.escape(name) + r' = <([^>]*)>;', d, re.M)
    return [int(x, 0) for x in m[nth].split()]

def rows(txt, n):
    v = [int(x) for x in re.findall(r'\d+', txt)]
    return [v[i:i + n] for i in range(0, len(v), n)]

def split(v, n):
    return [v[i:i + n] for i in range(0, len(v), n)]

def field(b, f):
    i = b.index('{', b.index('.' + f + ' = '))
    n = 0
    for j in range(i, len(b)):
        n += (b[j] == '{') - (b[j] == '}')
        if not n:
            return b[i:j]

big = rows(re.search(r'#define BIG_ROWS \{(.*?)\} \}', c, re.S).group(1), 7)
khz = {k: [int(x) for x in re.findall(r'\d+', re.search(k + r'_khz\[\w+\] = \{(.*?)\}', c, re.S).group(1))] for k in ('lit', 'big')}
for var, base, hotname in (('bin_t618_2', 'T618-2', 'T618-2-65'), ('bin_t618_1', 'T618-1', 'T618-1-65')):
    b = re.search(r'bin_tbl ' + var + r' = \{(.*?)\n\};', c, re.S).group(1)
    get = lambda f: field(b, f)
    lit = rows(get('lit'), 7)
    chk(f'{base} lit rows', lit == split(cells('lit-core-dvfs-tbl-' + base), 7))
    chk(f'{base} big rows', big == split(cells('big-core-dvfs-tbl-' + base), 7))
    chk(f'{base} scu rows', rows(get('scu'), 5) == split(cells('scu-dvfs-tbl-' + base), 5))
    chk(f'{base} periph rows', rows(get('periph'), 3) == split(cells('periph-dvfs-tbl-' + base), 3))
    chk(f'{base} gic rows', rows(get('gic'), 3) == split(cells('gic-dvfs-tbl-' + base), 3))
    for n, k in enumerate(('lit', 'big')):
        rw = lit if k == 'lit' else big
        uv = [int(x) for x in re.findall(r'\d+', get(k + '_uv'))]
        cold = dict(split(cells('operating-points-' + base, n), 2))
        hot = dict(split(cells('operating-points-' + hotname, n), 2))
        cap = int(re.search(r'\.' + k + r'_hot_khz = (\d+)', b).group(1))
        chk(f'{base} {k} hot limit {cap}', cap == max(hot))
        chk(f'{base} {k} speeds', khz[k][1:] == sorted(cold))
        for g in range(len(uv)):
            f = [khz[k][i] for i in range(1, len(rw)) if rw[i][2] == g]
            want = max(max(cold[x], hot.get(x, 0)) for x in f)
            chk(f'{base} {k} grade {g} {uv[g]} uV for {f} kHz (vendor max {want})', uv[g] == want)
    # bus clocks: our voltage must cover the vendor's cold and hot table for each row
    lu = [int(x) for x in re.findall(r'\d+', get('lit_uv'))]
    def grades(o):
        return sorted(set(split(cells('operating-points-' + o), 2)[i][1] for i in range(len(cells('operating-points-' + o)) // 2)))
    for dev, n, col in (('scu', 5, 2), ('periph', 3, 2), ('gic', 3, 2)):
        for o in (base, hotname):
            g = grades(o)
            t = split(cells(f'{dev}-dvfs-tbl-{o}'), n)
            mine = rows(get(dev), n)
            for i in range(len(mine)):
                same = [x for j, x in enumerate(t[i]) if j != col] == [x for j, x in enumerate(mine[i]) if j != col]
                if not same:
                    print(f'note {dev} row {i} is another clock in {o}, not compared')
                elif lu[mine[i][col]] < g[t[i][col]]:
                    chk(f'{dev} row {i} vs {o}: {lu[mine[i][col]]} < {g[t[i][col]]}', False)
        print(f'done {dev} voltage cover for {base} / {hotname}')
print('ALL OK' if not bad else f'{bad} BAD')
