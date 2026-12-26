#!/usr/bin/env python3
"""Damaged copies of three test clips: the container stays intact, the coded pictures do not.

  damage.py CLIPS_DIR OUTPUT_DIR REFERENCE_DIR

CLIPS_DIR has a1920x1080.mp4, h1920x1080.mp4 and v1920x1080.webm from mkclips.sh. REFERENCE_DIR gets the
undamaged clips under the same names, for "pixels.py scenario". Wrong pictures are normal here. What
counts: the player gets to the end, the rest is right, and the next clip plays.

  one    20 wrong bytes in one picture         few    3 wrong bytes in every fifth picture
  zero   half of two pictures is empty         key    noise instead of the second key picture
  first  noise instead of the first picture    all    noise instead of pictures 10 to 34
"""
import json, os, random, shutil, subprocess, sys
src, out, ref = sys.argv[1:4]
os.makedirs(out, exist_ok=True); os.makedirs(ref, exist_ok=True)
for name in ("a1920x1080.mp4", "h1920x1080.mp4", "v1920x1080.webm"):
    path = os.path.join(src, name); data = open(path, "rb").read(); vp9 = name.endswith("webm")
    p = json.loads(subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v", "-show_entries", "packet=pos,size,flags",
                                   "-of", "json", path], capture_output=True, check=True).stdout)["packets"]
    packets = [(int(x["pos"]), int(x["size"]), "K" in x["flags"]) for x in p]
    if vp9:                                   # a block has a header of 4 bytes, ffprobe counts from the element
        packets = [(data.index(b"", a) , n, k) for a, n, k in packets]
    def body(i):                              # the coded bytes of picture i behind its headers
        a, n, _ = packets[i]
        if vp9:
            a = next(q for q in range(a, a + 16) if (data[q] >> 6) == 2 and (data[q + 1:q + 4] == b"\x49\x83\x42" or not packets[i][2]))
            return a + 24, a + n - 1
        best = (0, 0); q = a
        while q < a + n:
            size = int.from_bytes(data[q:q + 4], "big")
            if size > best[1]: best = (q + 4, size)
            q += 4 + size
        assert q == a + n, (name, i)
        return best[0] + 12, best[0] + best[1] - 1
    keys = [i for i, x in enumerate(packets) if x[2]]; rnd = random.Random(7)
    def flip(b, i, n):
        lo, hi = body(i)
        for _ in range(n): b[rnd.randrange(lo, max(hi, lo + 1))] ^= rnd.randrange(1, 256)
    def noise(b, i):
        lo, hi = body(i); b[lo:hi] = rnd.randbytes(hi - lo)
    def zero(b, i):
        lo, hi = body(i); lo = (lo + hi) // 2; b[lo:hi] = bytes(hi - lo)
    kinds = {
        "one": lambda b: flip(b, 12, 20),
        "few": lambda b: [flip(b, i, 3) for i in range(5, len(packets), 5)],
        "zero": lambda b: [zero(b, i) for i in (12, 40)],
        "key": lambda b: noise(b, keys[1]),
        "first": lambda b: noise(b, 0),
        "all": lambda b: [noise(b, i) for i in range(10, 35)],
    }
    stem, ext = name.rsplit(".", 1)
    for kind, f in kinds.items():
        b = bytearray(data); f(b); new = f"{stem}.{kind}.{ext}"
        open(os.path.join(out, new), "wb").write(b); shutil.copy(path, os.path.join(ref, new))
    print(name, len(packets), "packets, key pictures", keys)
