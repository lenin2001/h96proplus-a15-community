#!/usr/bin/env python3
"""Compare what the hardware decoder writes with what ffmpeg makes of the same clip.

  pixels.py reference CLIPS_DIR REF.json     hash every plane of every frame with ffmpeg
  pixels.py compare   REF.json LOG           LOG = output of "boxtest.sh pixels LIST" on the box

Every frame must match in the Y, the U and the V plane, in the right size, and none may be
missing. Exit status 0 only if all clips do.
"""
import hashlib
import json
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

LARGE = 700000          # pixels; boxtest.sh decodes only 20 frames of clips above this


def reference(directory, name):
    width, height = map(int, re.search(r"(\d+)x(\d+)", name).groups())
    luma, chroma = width * height, (width // 2) * (height // 2)
    frames = []
    whole = ["-apply_cropping", "0"] if ".cut." in name else []
    with subprocess.Popen(["ffmpeg", "-nostdin", "-loglevel", "error", *whole, "-i",
                           os.path.join(directory, name), "-f", "rawvideo", "-pix_fmt",
                           "yuv420p", "-"], stdout=subprocess.PIPE) as p:
        while len(b := p.stdout.read(luma + 2 * chroma)) == luma + 2 * chroma:
            frames.append([hashlib.md5(b[:luma]).hexdigest(),
                           hashlib.md5(b[luma:luma + chroma]).hexdigest(),
                           hashlib.md5(b[luma + chroma:]).hexdigest()])
    return name, frames


def make_reference(directory, out):
    names = sorted(f for f in os.listdir(directory) if re.fullmatch(r"[ahv]\d+x\d+(\.cut)?\.(mp4|webm)", f))
    with ThreadPoolExecutor(3) as pool:
        ref = dict(pool.map(lambda n: reference(directory, n), names))
    with open(out, "w") as f:
        json.dump(ref, f)
    print(len(ref), "clips,", sum(map(len, ref.values())), "frames")
    return 0 if ref and all(ref.values()) else 1


def compare(ref_file, log):
    with open(ref_file) as f:
        ref = json.load(f)
    seen, notes, clip = {}, {}, None
    with open(log, encoding="utf-8", errors="replace") as f:
        for line in map(str.strip, f):
            if line.startswith("@@"):
                clip = line.split()[1]
                seen[clip], notes[clip] = [], []
            elif m := re.match(r"FRAME \d+ pts=-?\d+ (\d+x\d+) ymd5=(\S+) umd5=(\S+) vmd5=(\S+)", line):
                seen[clip].append(m.groups())
            elif clip and re.search(r"FATAL|Exception|WRONG|no image|h96: CAPTURE", line):
                notes[clip].append(line[:120])
    seen.pop("done", None)
    good = 0
    for clip, frames in seen.items():
        want = re.search(r"\d+x\d+", clip)[0]
        width, height = map(int, want.split("x"))
        expected = ref.get(clip, [])
        if width * height > LARGE:
            expected = expected[:20]
        right = sum(list(f[1:]) == e and f[0] == want for f, e in zip(frames, expected))
        ok = bool(expected) and len(frames) == len(expected) == right
        good += ok
        size = frames[0][0] if frames else "none"
        print(f"{'ok ' if ok else 'BAD'} {clip:18} {right} of {len(expected)} frames exact, "
              f"{len(frames)} received, size {size}" + "".join("\n      " + n for n in notes[clip][:3]))
    print(f"{good} of {len(seen)} clips exact")
    return 0 if seen and good == len(seen) else 1


if __name__ == "__main__":
    if len(sys.argv) == 4 and sys.argv[1] == "reference":
        sys.exit(make_reference(sys.argv[2], sys.argv[3]))
    if len(sys.argv) == 4 and sys.argv[1] == "compare":
        sys.exit(compare(sys.argv[2], sys.argv[3]))
    sys.exit(__doc__)
