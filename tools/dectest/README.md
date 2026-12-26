# H96DecTest

Build from this checkout in Linux/WSL with an existing AOSP tree:

```sh
AOSP_ROOT=/path/to/aosp bash tools/dectest/build.sh
```

The compiled Java sources are `src/com/h96/dectest/MainActivity.java` and `Scenario.java`.
`build.sh` needs the AOSP SDK, JDK, r8 and a built
signapk from that tree; it signs with the public AOSP test key.

## What a player does to a decoder

`--es script "FILE,N:ACTION,N:ACTION,..."` plays FILE and does each ACTION as soon as N pictures
have come. Every picture is read back and logged with its checksums, `pixels.py scenario` from
[tools/vdectest](../vdectest/README.md) compares them with ffmpeg's:

| action | what happens |
|---|---|
| `seek=MS` | flush, go on from the key frame before MS |
| `switch=FILE` | another quality without a flush: FILE goes on at the next key frame, its parameter sets in front, as ExoPlayer does it |
| `reopen=FILE` | the same after a flush, at the place of the last picture |
| `codec=FILE` | release the decoder and make a new one, also for another format |
| `pause=MS` | take no pictures for a while |
| `surface` | go on to another surface, as after HOME and back |
| `again` | when the file has ended, flush and play it again |

```sh
adb shell am start -S -n com.h96.dectest/.MainActivity --es script \
  "/data/local/tmp/vdectest/clips/a1920x1080.mp4,20:seek=1000,55:surface,90:again"
```

Two more switches: `--ez player true` with `--es file` paces the pictures as ExoPlayer does and counts
late and dropped ones; `--ez caps true` prints which sizes and rates every decoder promises, wide and
upright. Players ask exactly this before they choose a quality.

## Hardware against software

Compare explicit hardware/software components on a connected box:

```sh
ANDROID_SERIAL=192.0.2.10:5555 H96_DIAG_DIR="$PWD/out/dectest" \
  bash tools/dectest/vp9-compare.sh vp9-1080 \
  /data/local/tmp/seek-vp9-1080p.webm \
  c2.v4l2.vp9.decoder c2.android.vp9.decoder 1800
```

Install the built APK using the existing development workflow first. The runner
force-stops only com.h96.dectest, saves the current logcat before clearing it, and
streams H96DEC records to the host. Both passes must finish within 120 seconds.
Set the expected displayed frame count explicitly; a shorter clip fails the test.

Recheck saved records without a box:

```sh
python3 tools/dectest/compare-ymd5.py \
  tools/dectest/fixtures/vp9-1080p-full.hw.ymd5 \
  tools/dectest/fixtures/vp9-1080p-full.sw.ymd5 \
  --expected-frames 1800
```

Records are `PTS_us Y_MD5 WIDTHxHEIGHT`. Success is **PASS_Y_ONLY**: it does not
validate chroma, final HDMI presentation, seek, or another VP9 stream. Empty,
malformed and duplicate-PTS data are invalid. Missing PTS, wrong counts,
different geometry or hashes fail. The exit status is nonzero on failure.
