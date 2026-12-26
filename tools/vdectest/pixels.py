#!/usr/bin/env python3
"""Compare what the hardware decoder writes with what ffmpeg makes of the same clip.

  pixels.py reference CLIPS_DIR REF.json     hash every plane of every frame with ffmpeg
  pixels.py compare   REF.json LOG           LOG = output of "boxtest.sh pixels LIST" on the box
  pixels.py raw       STREAMS_DIR LOG        LOG = output of "boxtest.sh frames LIST" on the box
  pixels.py scenario  CLIPS_DIR LOG          LOG = output of "boxtest.sh scenario SCRIPT" on the box

Every frame must match in the Y, the U and the V plane, in the right size, and none may be
missing. Exit status 0 only if all clips do.
"""
import difflib
import hashlib
import json
import os
import re
import subprocess
import sys
import zlib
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


def every(value, size, count):
    """The same number in every sample, as one huge integer. Thousands of samples at a time then."""
    return int.from_bytes(value.to_bytes(size, "little") * count, "little")


def mean(a, b, size):
    """(a + b + 1) / 2 for every sample"""
    x, y = int.from_bytes(a, "little"), int.from_bytes(b, "little")
    half = (x ^ y) >> 1 & every((1 << 8 * size - 1) - 1, size, len(a) // size)
    return ((x | y) - half).to_bytes(len(a), "little")


def half_plane(plane, width, height, size):
    """Half the size as the decoder makes it: the mean of two neighbours, then of two lines."""
    pick = lambda data, first, step: memoryview(data).cast("BH"[size - 1])[first::step].tobytes()
    lines = lambda data, row, some: b"".join(data[r * row:r * row + row] for r in some)
    row = width * size
    plane = b"".join(plane[r * row:r * row + width // 2 * 2 * size] for r in range(height // 2 * 2))
    narrow, row = mean(pick(plane, 0, 2), pick(plane, 1, 2), size), width // 2 * size
    return mean(lines(narrow, row, range(0, height // 2 * 2, 2)),
                lines(narrow, row, range(1, height // 2 * 2, 2)), size)


def cut(plane, width, height, new_width, new_height):
    return b"".join(plane[r * width:r * width + new_width] for r in range(new_height))


def eight_bits(plane):
    """10 bits (two bytes each) to 8 as the decoder does it: rounded, not cut off"""
    n = len(plane) // 2
    v = (int.from_bytes(plane, "little") + every(2, 2, n)) >> 2 & every(0x1ff, 2, n)
    return (v - (v >> 8 & every(1, 2, n))).to_bytes(2 * n, "little")[0::2]      # 256 is 255


def ten_bits(path):
    return "10" in subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
                                   "stream=pix_fmt", "-of", "csv=p=0", path],
                                  capture_output=True, text=True).stdout


def raw_reference(path, sizes, half=False):
    """The checksums ffmpeg gets, for pictures of the sizes that the box has reported."""
    frames, size = [], 2 if ten_bits(path) else 1
    with subprocess.Popen(["ffmpeg", "-nostdin", "-loglevel", "error", "-i", path, "-autoscale", "0",
                           "-fps_mode", "passthrough", "-f", "rawvideo", "-pix_fmt",
                           "yuv420p10le" if size == 2 else "yuv420p", "-"],
                          stdout=subprocess.PIPE, stderr=subprocess.DEVNULL) as p:
        width, height = sizes[0] if sizes else (0, 0)
        while True:
            if len(frames) < len(sizes):
                width, height = sizes[len(frames)]
            planes = []
            for w, h in (width, height), ((width + 1) // 2, (height + 1) // 2), ((width + 1) // 2, (height + 1) // 2):
                b = p.stdout.read(w * h * size)
                if not b or len(b) != w * h * size:
                    break
                if half:
                    b, w, h = half_plane(b, w, h, size), w // 2, h // 2
                planes.append((b if size == 1 else eight_bits(b), w, h))
            if len(planes) != 3:
                break
            (y, w, h), (u, cw, ch), (v, _, _) = planes
            if half:        # an even size, the chroma decides
                y = cut(y, w, h, 2 * cw, 2 * ch)
            uv = bytearray(2 * len(u))
            uv[0::2], uv[1::2] = u, v
            frames.append((width, height, zlib.crc32(y), zlib.crc32(uv)))
    return frames


def compare_raw(directory, log):
    runs, notes, halves = [], {}, set()
    with open(log, encoding="utf-8", errors="replace") as f:
        for line in map(str.strip, f):
            if line.startswith("@@ "):
                runs.append((line[3:].strip(), []))
            elif m := re.match(r"(-?\d+) (\d+)x(\d+) ([0-9a-f]{8}) ([0-9a-f]{8})( half)?$", line):
                runs[-1][1].append((int(m[2]), int(m[3]), int(m[4], 16), int(m[5], 16)))
                if m[6]:
                    halves.add(len(runs) - 1)
            elif runs and line:
                notes[len(runs) - 1] = line

    known = {}          # the same stream often comes more than once

    def judge(item):
        number, (name, got) = item
        key = (name.split()[0], tuple(g[:2] for g in got), number in halves)
        want = known.get(key) or raw_reference(os.path.join(directory, key[0]), key[1], key[2])
        known[key] = want
        text = "exact"
        if got != want:
            parts, wrong, missing, extra = [], 0, 0, 0
            for op, a, b, c, d in difflib.SequenceMatcher(None, want, got, False).get_opcodes():
                if op == "equal":
                    continue
                both = min(b - a, d - c)
                wrong, missing, extra = wrong + both, missing + b - a - both, extra + d - c - both
                parts.append(f"{a}-{b - 1}" if b > a + 1 else str(a))
            text = f"{wrong} wrong, {missing} missing, {extra} too many, at " + " ".join(parts[:8])
        ok = bool(got) and got == want
        return ok, f"{'ok ' if ok else 'BAD'} {name:38} {len(got)} of {len(want)} frames, {text}; {notes.get(number, '')}"

    with ThreadPoolExecutor(6) as pool:
        results = list(pool.map(judge, enumerate(runs)))
    for _, text in results:
        print(text)
    good = sum(ok for ok, _ in results)
    print(f"{good} of {len(results)} exact")
    return 0 if results and good == len(results) else 1


def compare_scenario(directory, log):
    """Seeks, changes of quality and so on: every part must begin with its key frame and go on
    without a gap; if nothing threw its pictures away, also up to the last packet."""
    runs = []
    with open(log, encoding="utf-8", errors="replace") as f:
        for line in map(str.strip, f):
            if line.startswith("@@ "):
                runs.append({"name": line[3:], "parts": [], "bad": ["it did not finish"]})
                continue
            run = runs[-1] if runs else None
            if not run:
                continue
            if m := re.match(r"PART \d+ (\S+) (\d+)x(\d+) first=(\d+) (\w+)", line):
                run["parts"].append({"clip": m[1], "size": (int(m[2]), int(m[3])), "first": int(m[4]),
                                     "how": m[5], "last": None, "got": []})
            elif m := re.match(r"FED (\d+) packets=\d+ last=(-?\d+) all", line):
                run["parts"][int(m[1])]["last"] = int(m[2])
            elif m := re.match(r"CUT (\d+)", line):
                run["parts"][int(m[1])]["last"] = None
            elif m := re.match(r"PIC (\d+) (-?\d+) (\d+)x(\d+) (\w{8}) (\w{8})(.*)", line):
                run["parts"][int(m[1])]["got"].append(
                    (int(m[2]), (int(m[3]), int(m[4]), int(m[5], 16), int(m[6], 16))))
                if m[7]:
                    run["bad"].append(m[7].strip())
            elif line.startswith("SCENARIO END"):
                run["bad"].remove("it did not finish")
            elif re.search(r"SCENARIO|Exception", line):
                run["bad"].append(line[:150])

    sizes = {p["clip"]: p["size"] for r in runs for p in r["parts"]}
    with ThreadPoolExecutor(3) as pool:
        known = dict(zip(sizes, pool.map(
            lambda c: raw_reference(os.path.join(directory, c), [sizes[c]]), sizes)))
    good = 0
    for run in runs:
        text = []
        for n, p in enumerate(run["parts"]):
            want, numbers = known[p["clip"]], [i for i, _ in p["got"]]
            wrong = [i for i, picture in p["got"] if not 0 <= i < len(want) or want[i] != picture]
            text.append(f"{p['how']} {p['clip']} {len(numbers)}")
            if wrong:
                run["bad"].append(f"part {n} ({p['how']}): {len(wrong)} wrong pictures, {wrong[:8]}")
            if numbers != list(range(p["first"], p["first"] + len(numbers))):
                run["bad"].append(f"part {n} ({p['how']}): gaps or wrong order from {p['first']}: {numbers[:40]}")
            elif p["last"] is not None and p["first"] + len(numbers) - 1 != p["last"]:
                run["bad"].append(f"part {n} ({p['how']}): ends with {p['first'] + len(numbers) - 1}, "
                                  f"fed up to {p['last']}")
        good += not run["bad"]
        print(f"{'BAD' if run['bad'] else 'ok '} {run['name']}\n      " + ", ".join(text) +
              "".join("\n      !! " + b for b in run["bad"][:8]))
    print(f"{good} of {len(runs)} exact")
    return 0 if runs and good == len(runs) else 1


if __name__ == "__main__":
    if len(sys.argv) == 4 and sys.argv[1] == "scenario":
        sys.exit(compare_scenario(sys.argv[2], sys.argv[3]))
    if len(sys.argv) == 4 and sys.argv[1] == "raw":
        sys.exit(compare_raw(sys.argv[2], sys.argv[3]))
    if len(sys.argv) == 4 and sys.argv[1] == "reference":
        sys.exit(make_reference(sys.argv[2], sys.argv[3]))
    if len(sys.argv) == 4 and sys.argv[1] == "compare":
        sys.exit(compare(sys.argv[2], sys.argv[3]))
    sys.exit(__doc__)
