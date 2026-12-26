#!/usr/bin/env python3
"""The tables in drivers/gpu/drm/meson/meson_hdr.c (kernel patch 0085): an HDR video on an SDR screen.

  video:  Y'CbCr -> R'G'B' (BT.2020) -> table 1, 33 points -> 3x3 -> table 2, 256 points -> Y'CbCr (BT.709)
  UI:     R'G'B' -> table 3, 33 points -> inverse 3x3 -> table 4, 32 steps -> Y'CbCr (BT.2020), then the video's way

  python3 gen.py                 print the tables as C
  python3 gen.py check           how large are the errors against an exact calculation?
  python3 gen.py compare FILE    does meson_hdr.c, or the patch with it, have these numbers?
  python3 gen.py fit             make the 3x3 again, after a change of the curve
"""
import math
import random
import re
import sys

SRC, DST = 1000.0, 203.0  # nits: brightest value of the video that is told from white; white of an SDR picture (BT.2408)
OUT = 2.4                 # gamma of the screen (BT.1886)
GC = 1.6                  # what is between the tables is light ** (1 / GC): see below
# BT.2020 to BT.709 primaries, for light ** (1 / GC): fitted, see fit(). Every row adds up to 1, grey stays grey.
MAT = None

M1, M2, C1, C2, C3 = 2610 / 16384, 2523 / 4096 * 128, 3424 / 4096, 2413 / 4096 * 32, 2392 / 4096 * 32
LINEAR = [[1.660491, -0.587641, -0.072850], [-0.124550, 1.132900, -0.008349], [-0.018151, -0.100579, 1.118730]]


def pq_to_nits(e):
    p = max(e, 0) ** (1 / M2)
    return 10000 * (max(p - C1, 0) / (C2 - C3 * p)) ** (1 / M1)


def nits_to_pq(l):
    y = (max(l, 0) / 10000) ** M1
    return ((C1 + C2 * y) / (1 + C3 * y)) ** M2


def hlg_to_nits(e):  # for a screen of 1000 nits, every colour by itself
    a, b, c = 0.17883277, 0.28466892, 0.55991073
    return 1000 * (e * e / 3 if e <= 0.5 else (math.exp((min(e, 1) - c) / a) + b) / 12) ** 1.2


def nits_to_hlg(l):
    a, b, c = 0.17883277, 0.28466892, 0.55991073
    e = (max(l, 0) / 1000) ** (1 / 1.2)
    return math.sqrt(3 * e) if e <= 1 / 12 else a * math.log(12 * e - b) + c


def tone(l):
    """BT.2390: the same light as in the video up to 88 nits, from there on a bend that ends at 1000"""
    top = nits_to_pq(SRC)
    e, mx = nits_to_pq(min(l, SRC)) / top, nits_to_pq(DST) / top
    ks = 1.5 * mx - 0.5
    if e > ks:
        t = (e - ks) / (1 - ks)
        e = (2 * t**3 - 3 * t * t + 1) * ks + (t**3 - 2 * t * t + t) * (1 - ks) + (3 * t * t - 2 * t**3) * mx
    return min(pq_to_nits(e * top) / DST, 1.0)


def signal(l):
    return tone(l) ** (1 / OUT)


def solve(f, y, lo=0.0, hi=1.0):
    """x with f(x) = y, f growing"""
    for _ in range(50):
        mid = (lo + hi) / 2
        lo, hi = (mid, hi) if f(mid) < y else (lo, mid)
    return (lo + hi) / 2


def lerp(t, x):
    i = min(max(int(x), 0), len(t) - 2)
    return t[i] + (t[i + 1] - t[i]) * (x - i)


def mul(m, v):
    return [sum(a * b for a, b in zip(r, v)) for r in m]


def inverse(m):
    (a, b, c), (d, e, f), (g, h, i) = m
    det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g)
    return [[(e*i - f*h) / det, (c*h - b*i) / det, (b*f - c*e) / det], [(f*g - d*i) / det, (a*i - c*g) / det, (c*d - a*f) / det],
            [(d*h - e*g) / det, (b*g - a*h) / det, (a*e - b*d) / det]]


class Tables:
    """
    Light itself between the tables, as in the vendor's driver, is right for the colours, but the first of the 256 steps of
    table 2 is 4 nits then: everything darker comes out black. With light ** (1 / 1.6) dark places are right to within one
    step of 8 bits, and the 3x3 is wrong by an amount that cannot be seen, if its numbers are made for it.
    """
    def __init__(self, to_nits, to_code, mat):
        self.to_code, self.mat, self.inv = to_code, mat, inverse(mat)
        self.t1 = [round(16384 * min(to_nits(min(32 * i / 1023, 1)) / SRC, 1) ** (1 / GC)) for i in range(33)]
        self.t2 = [round(1023 * signal(SRC * (i / 256) ** GC)) for i in range(256)]
        # Table 4 goes on behind 1.0, the inverse 3x3 gives no more than that
        self.t4 = [round(1023 * to_code(SRC * (i / 32) ** GC)) for i in range(33)]
        # The first steps of table 4 are coarse. Table 3 makes up for it, so that grey is exact at each of its points.
        self.t3 = [round(16384 * solve(lambda c: lerp(self.t4, 32 * c), 1023 * to_code(solve(lambda n: signal(n * SRC), i / 32) * SRC)))
                   for i in range(33)]

    def video(self, code):  # three values 0..1 of the HDR signal -> three of the SDR signal
        c = mul(self.mat, [round(lerp(self.t1, x * 1023 / 32)) / 16384 for x in code])
        c = [round(min(max(x, 0), 1) * 4096) / 4096 for x in c]
        return [round(lerp(self.t2 + [1023], x * 256)) / 1023 for x in c]

    def ui(self, rgb):
        c = mul(self.inv, [round(lerp(self.t3, x * 32)) / 16384 for x in rgb])
        return [round(lerp(self.t4, min(max(x, 0), 1) * 32)) / 1023 for x in c]


XYZ = [[.4124564, .3575761, .1804375], [.2126729, .7151522, .0721750], [.0193339, .1191920, .9503041]]


def lab(s):
    v = mul(XYZ, [max(x, 0) ** OUT for x in s])
    f = lambda t: t ** (1 / 3) if t > 216 / 24389 else (24389 / 27 * t + 16) / 116
    x, y, z = f(v[0] / .95047), f(v[1]), f(v[2] / 1.08883)
    return 116 * y - 16, 500 * (x - y), 200 * (y - z)


def distance(a, b):
    return math.dist(lab(a), lab(b))


def colours(n, sat, seed):
    """light of BT.2020 primaries: colours of BT.709 (sat = 1), some of them outside (sat > 1), 0.05 to 800 nits"""
    r, inv, out = random.Random(seed), inverse(LINEAR), []
    while len(out) < n:
        l = 10 ** r.gauss(1.2, 0.75)
        if not .05 < l < 800:
            continue
        a = [r.random() ** 1.5 for _ in range(3)]
        g, hi = r.random(), max(a)
        a = [g * x / hi + (1 - g) for x in a]
        y = sum(a) / 3
        v = [x * l for x in mul(inv, [y + (x - y) * sat for x in a])]
        if min(v) >= 0:
            out.append(v)
    return out


def exact(light):
    return [signal(max(x, 0)) for x in mul(LINEAR, light)]


def fit():
    """the 3x3 with the smallest mean error; six numbers, the third of every row follows from the sum"""
    pts = colours(200, 1.0, 1) + colours(100, 1.35, 2)
    want = [exact(p) for p in pts]
    mat = [r[:] for r in LINEAR]
    f = lambda x: (max(x, 0) / SRC) ** (1 / GC)
    g = lambda c: signal(SRC * min(max(c, 0), 1) ** GC)
    score = lambda: sum(distance([g(c) for c in mul(mat, [f(x) for x in p])], w) for p, w in zip(pts, want))
    best, step = score(), .08
    while step > .001:
        moved = False
        for r in range(3):
            for a, b in ((0, 1), (0, 2), (1, 2)):
                for d in (step, -step):
                    mat[r][a] += d
                    mat[r][b] -= d
                    e = score()
                    if e < best - 1e-6:
                        best, moved = e, True
                        break
                    mat[r][a] -= d
                    mat[r][b] += d
        if not moved:
            step /= 2
    return [[round(x, 3) for x in r[:2]] + [round(1 - round(r[0], 3) - round(r[1], 3), 3)] for r in mat]


MAT = [[1.647, -0.589, -0.058], [-0.128, 1.130, -0.002], [-0.012, -0.123, 1.135]]


def rows(t, width, per, indent='\t\t'):
    return '\n'.join(indent + ' '.join(('%d,' % x).rjust(width + 1) for x in t[i:i + per]) for i in range(0, len(t), per))


def fixed(m):
    """2048 is 1.0. Every row has to add up to exactly that, its largest number takes the rest."""
    out = []
    for r in m:
        v = [round(2048 * x) for x in r]
        v[max(range(3), key=lambda i: abs(v[i]))] += 2048 - sum(v)
        out += v
    return out


def curve(t):
    # table 4 begins four steps below 0 and ends four above 1.0
    return ('{\n\t.to_light = {\n%s\n\t},\n\t.ui_to_light = {\n%s\n\t},\n\t.light_to_ui = {\n%s\n\t},\n};\n'
            % (rows(t.t1, 5, 8), rows(t.t3, 5, 8), rows([0] * 4 + t.t4 + [t.t4[-1]] * 4, 4, 8)))


def parts(pq, hlg):
    """name -> its numbers as C, in the order of meson_hdr.c"""
    return {'meson_hdr_pq': curve(pq), 'meson_hdr_hlg': curve(hlg), 'light_to_sdr': rows(pq.t2, 4, 8, '\t'),
            'hdr_primaries': rows(fixed(MAT), 5, 3, '\t'), 'meson_hdr_ui_primaries': rows(fixed(pq.inv), 5, 3, '\t')}


def compare(text, pq, hlg):
    """names of the tables in |text| that are not there or have other numbers"""
    text = re.sub(r'(?m)^\+', '', text)
    bad = []
    for name, want in parts(pq, hlg).items():
        found = re.search(r'\b%s(?:\[\d*\])? = \{(.*?)\n\};' % name, text, re.S)
        got = [int(x) for x in re.findall(r'-?\b\d+\b(?=,|\n|$)', found.group(1))] if found else []
        want = [int(x) for x in re.findall(r'-?\d+', want)]
        if got[:len(want)] != want or len(got) - len(want) not in (0, 1):  # the 3x3 is followed by its shift
            bad.append(name)
    return bad


def main():
    pq, hlg = Tables(pq_to_nits, nits_to_pq, MAT), Tables(hlg_to_nits, nits_to_hlg, MAT)
    if sys.argv[1:] == ['fit']:
        print(fit())
    elif sys.argv[1:] == ['check']:
        for name, t, code in (('PQ', pq, nits_to_pq), ('HLG', hlg, nits_to_hlg)):
            grey = [.05, .1, .2, .5, 1, 2, 5, 10, 20, 50, 100, 203, 400, 800]
            print(name, 'grey, error in steps of 8 bits:', ' '.join('%g:%+.1f' % (l, 255 * (t.video([code(l)] * 3)[1] - signal(l))) for l in grey))
            for what, pts in (('colours of BT.709', colours(1500, 1.0, 5)), ('wider ones', colours(700, 1.35, 6))):
                e = sorted(distance(t.video([round(code(x) * 1023) / 1023 for x in p]), exact(p)) for p in pts)
                print(name, what + ', colour distance: mean %.2f, 95 %% below %.1f, largest %.1f' % (sum(e) / len(e), e[int(len(e) * .95)], e[-1]))
            back = lambda c: t.video(t.ui(c))
            e = [255 * (back([i / 255] * 3)[1] - i / 255) for i in range(256)]
            print(name, 'UI, grey: error %+.1f to %+.1f steps' % (min(e), max(e)))
            r = random.Random(3)
            pts = [[r.random() for _ in range(3)] for _ in range(1500)]
            e = sorted(max(abs(a - b) for a, b in zip(back(c), c)) * 255 for c in pts)
            print(name, 'UI, colours: mean %.1f, 95 %% below %.1f, largest %.1f steps' % (sum(e) / len(e), e[int(len(e) * .95)], e[-1]))
            print(name, 'UI, corners:', {n: [round(255 * x) for x in back(c)] for n, c in
                                        dict(red=(1, 0, 0), green=(0, 1, 0), blue=(0, 0, 1), white=(1, 1, 1), black=(0, 0, 0)).items()})
    elif sys.argv[1:2] == ['compare'] and len(sys.argv) == 3:
        bad = compare(open(sys.argv[2], encoding='utf-8').read(), pq, hlg)
        print('other numbers: ' + ', '.join(bad) if bad else 'all numbers are the same')
        sys.exit(bool(bad))
    else:
        for name, text in parts(pq, hlg).items():
            print('/* %s */\n%s\n' % (name, text))


if __name__ == '__main__':
    main()
