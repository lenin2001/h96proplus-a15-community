#!/system/bin/sh
# boxtest.sh - runs ON THE BOX, as root, in the directory with the test programs and clips.
#
#   boxtest.sh tv                    pretend that a 1920x1080 TV is attached (until the restart)
#   boxtest.sh readonly              make every file system read-only while Android keeps running
#   boxtest.sh pixels "CLIPS"        decode the clips with the hardware, print the frame hashes
#   boxtest.sh planes "CLIPS"        does the video reach the screen's video plane?
#   boxtest.sh play SECONDS GUARD_MB "CLIPS" [GAP]
#                                    clip after clip through Codec2 and the display, each one
#                                    killed by the next; memguard watches GUARD_MB of memory
#   boxtest.sh frames "FILES" [dma] [hold=N] [pause=N:MS] ...
#                                    raw streams (es/..., special/...) without Android, the checksums
#                                    of every picture. For pixels.py raw
#   boxtest.sh scenario "CLIP[,N:ACTION,...]"...
#                                    what a player does: seeks, another quality, a new surface, the end
#                                    and again. Actions: see tools/dectest. For pixels.py scenario
#   boxtest.sh smooth "CLIPS"        play them in real time: how many pictures are late or left out?
#
# pixels, planes, play, scenario and smooth need the app from tools/dectest. CLIPS = names of files in
# clips/, or @FILE.
cd "$(dirname "$0")" || exit 1
HERE=$(pwd); APP=com.h96.dectest; DBG=/sys/kernel/debug
[ -d $DBG/dri ] || mount -t debugfs none $DBG

# on a box with short logs (tools/logs) our own lines would be missing: let them in while this runs
TAGS="H96DEC V4L2Decoder V4L2Device RenderEngine drmhwc"
for t in $TAGS; do eval "old_$t=\$(getprop log.tag.$t)"; setprop log.tag.$t V; done
trap 'for t in $TAGS; do eval "setprop log.tag.$t \"\$old_$t\""; done' EXIT

names() { case $1 in @*) cat "${1#@}" ;; *) echo "$1" ;; esac; }

show() {        # show CLIP [more options for the test app]
    case $1 in
        a*) c=avc; m=video/avc ;;
        h*) c=hevc; m=video/hevc ;;
        v*) c=vp9; m=video/x-vnd.on2.vp9 ;;
    esac
    f=$1; shift
    am start -S -n $APP/.MainActivity --es file "$HERE/clips/$f" --es codec c2.v4l2.$c.decoder \
        --es mime $m "$@" > /dev/null 2>&1
}

display() {     # the card that has the HDMI connector
    ls -d /sys/class/drm/card*-HDMI-A-1 | sed 's/.*card\([0-9]*\)-.*/\1/'
}

case $1 in
tv)
    n=$(display)
    cat edid.bin > $DBG/dri/$n/HDMI-A-1/edid_override && echo on > /sys/class/drm/card$n-HDMI-A-1/status
    sleep 2; grep "mode:" $DBG/dri/$n/state ;;

readonly)
    # after this a lock-up or a forced restart cannot damage the data on the eMMC
    sync; echo s > /proc/sysrq-trigger; sleep 1; echo u > /proc/sysrq-trigger; sleep 1
    grep " /data " /proc/mounts | cut -d, -f1 ;;

pixels)
    for f in $(names "$2"); do
        s=${f#?}; s=${s%%.*}; w=${s%x*}; h=${s#*x}
        max=0; [ $((w * h)) -gt 700000 ] && max=20
        logcat -c
        show $f --ez bytebuffer true --ez realtime false --ei w $w --ei h $h --ei maxFrames $max
        n=0; while [ $n -lt 80 ]; do
            sleep 0.25; n=$((n + 1))
            logcat -d -s H96DEC:* 2>/dev/null | grep -qE "OUTPUT EOS|FATAL|maxFrames| END " && break
        done
        echo "@@ $f"
        logcat -d -v raw -s H96DEC:* | grep -E "FRAME|FATAL|Exception|WRONG|no image" | sed -E 's/sess=[0-9]+ //'
        logcat -d | grep "h96: CAPTURE" | tail -2
    done
    am force-stop $APP; echo "@@ done" ;;

planes)
    n=$(display)
    for f in $(names "$2"); do
        logcat -c; show $f; i=0; hit=0; where=
        while [ $i -lt 26 ]; do
            i=$((i + 1)); sleep 0.1
            p=$(sed -n '/meson_overlay_plane/,/crtc\[/p' $DBG/dri/$n/state |
                grep -E "crtc=|crtc-pos|src-pos" | tr -s ' \t' ' ' | tr '\n' ' ')
            case $p in *crtc=meson_crtc*) hit=$((hit + 1)); where=$p ;; esac
        done
        echo "$f: on the video plane in $hit of $i looks,$where rejected frames: $(logcat -d |
            grep -c 'Failed to commit pset'), shown as black: $(logcat -d | grep -c 'unimportable input buffer')"
    done
    am force-stop $APP ;;

play)
    g=0; log=/dev/h96guard.log
    [ "$3" -gt 0 ] && { ./memguard $3 $2 > $log 2>&1 & g=$!; }
    end=$(($(date +%s) + $2)); n=0
    while [ $(date +%s) -lt $end ]; do
        for f in $(names "$4"); do
            [ $(date +%s) -lt $end ] || break
            n=$((n + 1)); echo "<4>h96stress: play $n $f" > /dev/kmsg
            show $f; sleep ${5:-1.7}
        done
    done
    am force-stop $APP; echo "<4>h96stress: end after $n" > /dev/kmsg
    echo "$n clips started"
    [ $g != 0 ] && { wait $g; tail -3 $log; rm -f $log; }
    dmesg | grep -E "BUG|Unable to handle|Oops|stall|SError|Bad page|h96: CAPTURE" | tail -5 ;;

frames)
    files=$2; shift 2; chmod 755 vdecraw
    for f in $files; do echo "@@ $f"; timeout 120 ./vdecraw frames $f "$@"; done ;;

scenario)
    shift; logcat -G 4M
    for s in "$@"; do
        am force-stop $APP; logcat -c; echo "@@ $s"
        am start -S -n $APP/.MainActivity --es script "$HERE/clips/$s" > /dev/null 2>&1
        n=0; while [ $n -lt 120 ] && ! logcat -d -s H96DEC:* | grep -q "SCENARIO END"; do
            sleep 0.5; n=$((n + 1)); done
        logcat -d -v raw -s H96DEC:* | grep -vE "^-----"
    done
    am force-stop $APP ;;

smooth)
    for f in $(names "$2"); do
        dumpsys SurfaceFlinger --timestats -disable -clear > /dev/null
        dumpsys SurfaceFlinger --timestats -enable > /dev/null
        logcat -c; show $f --ez player true
        n=0; while [ $n -lt 80 ] && ! logcat -d -s H96DEC:* | grep -q " END "; do
            sleep 0.5; n=$((n + 1)); done
        dumpsys SurfaceFlinger --timestats -dump > /dev/h96ts
        echo "$f: $(logcat -d -s H96DEC:* | grep -oE "PLAYER .*" | tail -1), $(
            awk '/^layerName/ {on = index($0, "SurfaceView[com.h96.dectest") > 0}
                 on && /^totalFrames/ {print "on the screen " $3; exit}' /dev/h96ts)"
        rm -f /dev/h96ts
    done
    am force-stop $APP; dumpsys SurfaceFlinger --timestats -disable -clear > /dev/null ;;

*)  sed -n '2,24p' "$0"; exit 2 ;;
esac
