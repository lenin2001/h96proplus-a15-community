#!/bin/bash
# Make the test material on the computer: mkclips.sh OUTPUT_DIR
#
#   clips/   short MP4/WebM clips in awkward sizes: aWxH = H.264, hWxH = HEVC, vWxH = VP9;
#            *.cut.mp4 ask the player to hide the last 64 lines. The driver does not do that: it
#            gives the whole picture, which must be right and must fit into its buffer
#   es/      raw streams for vdecraw; in switch.* the size changes in the middle, switch10.*
#            are the same with 10 bits (Android does not offer that on this box, V4L2 does)
#   ref.json what ffmpeg makes of the clips: the hash of every plane of every frame (pixels.py)
#   edid.bin the identity of a plain 1920x1080 screen, for boxtest.sh tv
#
# Moving test pattern plus noise: every frame is different. Needs ffmpeg with libx264, libx265
# and libvpx-vp9, and python3. Takes a few minutes and about 200 MB.
set -euo pipefail
HERE=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
O=${1:?usage: $0 OUTPUT_DIR}; mkdir -p "$O/clips" "$O/es"; cd "$O/clips"
AVC="128x96 144x256 160x120 176x144 192x144 240x426 256x144 320x180 320x240 324x240 396x240 400x224
426x240 480x360 360x640 640x272 640x360 640x480 720x304 720x576 854x480 608x1080 960x720 1080x1080
1080x1920 1280x532 1280x720 1384x1080 1440x1080 1620x1080 1800x1080 1864x1080 1920x800 1920x804
1920x818 1920x1036 1920x1080"
VP9="144x256 176x144 256x144 320x180 426x240 640x360 608x1080 1384x1080 1920x818 1920x1080"
HEVC="144x256 320x180 1384x1080 1920x818 1920x1080"
TEN="640x360 1920x1080 1384x1080"

clip() {
    f=yuv420p
    case $1 in
        a) o=a$2.mp4;  e="-c:v libx264 -preset veryfast -profile:v high -bf 2 -g 25 -crf 23" ;;
        h) o=h$2.mp4;  e="-c:v libx265 -preset ultrafast -x265-params log-level=error -tag:v hvc1 -g 25" ;;
        v) o=v$2.webm; e="-c:v libvpx-vp9 -deadline realtime -cpu-used 8 -g 25 -b:v 1500k" ;;
        h10) f=yuv420p10le; o=h10_$2.mp4
             e="-c:v libx265 -preset ultrafast -profile:v main10 -x265-params log-level=error -tag:v hvc1 -g 25" ;;
        v10) f=yuv420p10le; o=v10_$2.webm
             e="-c:v libvpx-vp9 -profile:v 2 -deadline realtime -cpu-used 8 -g 25 -b:v 1500k" ;;
    esac
    [ -s "$o" ] || ffmpeg -nostdin -y -loglevel error -f lavfi \
        -i "testsrc2=size=$2:rate=25,noise=alls=12:allf=t" -t 3 -pix_fmt $f $e "$o"
}
export -f clip
{ for s in $AVC; do echo a $s; done; for s in $HEVC; do echo h $s; done; for s in $VP9; do echo v $s; done
  for s in $TEN; do echo h10 $s; echo v10 $s; done; } |
    xargs -P "${JOBS:-3}" -L 1 bash -c 'clip $0 $1'

# pictures with a wide strip cut off: cut LETTER WIDTH LINES STRIP
cut() {
    o=$1$2x$3.cut.mp4
    case $1 in a) e="-c:v libx264 -preset veryfast -bf 2"; b=h264 ;;
               h) e="-c:v libx265 -preset ultrafast -x265-params log-level=error -tag:v hvc1"; b=hevc ;; esac
    [ -s "$o" ] || ffmpeg -nostdin -y -loglevel error -f lavfi \
        -i "testsrc2=size=$2x$3:rate=25,noise=alls=12:allf=t" -t 3 -pix_fmt yuv420p $e -g 25 \
        -bsf:v "${b}_metadata=crop_bottom=$4" "$o"
}
for c in a h; do cut $c 1280 768 64; cut $c 1920 1024 64; done

# raw streams: part CODEC FORMAT FRAMES CLIP
part() {
    case $1 in
        h264) b="-bsf:v h264_mp4toannexb,h264_metadata=aud=insert" ;;
        hevc) b="-bsf:v hevc_mp4toannexb,hevc_metadata=aud=insert" ;;
        *) b="" ;;
    esac
    ffmpeg -nostdin -loglevel error -i "$4" -frames:v "$3" -c copy $b -f "$2" -
}
for s in 640x360 1384x1080 1800x1080 1920x818 1920x1080; do part h264 h264 75 a$s.mp4 > ../es/a$s.h264; done
for s in 320x180 1384x1080 1920x818 1920x1080; do part hevc hevc 75 h$s.mp4 > ../es/h$s.hevc; done
for s in 640x360 1384x1080 1920x818 1920x1080; do part vp9 ivf 75 v$s.webm > ../es/v$s.ivf; done
for s in 640x360 1920x1080 1384x1080 320x180 1920x818 1280x720; do part h264 h264 25 a$s.mp4; done > ../es/switch.h264
for s in 320x180 1920x1080 1384x1080 144x256 1920x818; do part hevc hevc 25 h$s.mp4; done > ../es/switch.hevc
for s in $TEN; do part hevc hevc 25 h10_$s.mp4; done > ../es/switch10.hevc
joined() {      # one IVF file header, then only packets
    part vp9 ivf 25 "$1"; shift
    for f in "$@"; do part vp9 ivf 25 "$f" | tail -c +33; done
}
joined v640x360.webm v1920x1080.webm v1384x1080.webm v256x144.webm v1920x818.webm > ../es/switch.ivf
joined v10_640x360.webm v10_1920x1080.webm v10_1384x1080.webm > ../es/switch10.ivf

python3 "$HERE/pixels.py" reference "$O/clips" "$O/ref.json"
python3 - "$O/edid.bin" <<'PY'
import sys
def timing(clock, ha, hb, hso, hsw, va, vb, vso, vsw, wmm, hmm, flags):
    return bytes([clock & 255, clock >> 8, ha & 255, hb & 255, (ha >> 8) << 4 | hb >> 8,
                  va & 255, vb & 255, (va >> 8) << 4 | vb >> 8, hso & 255, hsw & 255,
                  (vso & 15) << 4 | vsw & 15,
                  (hso >> 8) << 6 | (hsw >> 8) << 4 | (vso >> 4) << 2 | vsw >> 4,
                  wmm & 255, hmm & 255, (wmm >> 8) << 4 | hmm >> 8, 0, 0, flags])
b = bytearray(128)
b[0:8] = b"\0" + b"\xff" * 6 + b"\0"
b[8:10] = bytes([0x21, 0x36])                                  # vendor "HAV", not a real one
b[16:25] = bytes([1, 36, 1, 3, 0x80, 52, 29, 120, 0x0a])
b[25:35] = bytes([0xEE, 0x91, 0xA3, 0x54, 0x4C, 0x99, 0x26, 0x0F, 0x50, 0x54])
b[38:54] = b"\1\1" * 8
b[54:72] = timing(14850, 1920, 280, 88, 44, 1080, 45, 4, 5, 520, 290, 0x1E)   # 1920x1080 at 60 Hz
b[72:90] = b"\0\0\0\xfc\0" + b"H96 test\n    "
b[90:108] = b"\0\0\0\xfd\0" + bytes([50, 75, 30, 85, 16, 0, 10]) + b"      "
b[108:126] = b"\0\0\0\x10\0" + b"\0" * 13
b[127] = -sum(b[:127]) & 255
open(sys.argv[1], "wb").write(b)
PY
du -sh "$O" | cut -f1
