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
#
# pixels, planes and play need the app from tools/dectest. CLIPS = names of files in clips/, or @FILE.
cd "$(dirname "$0")" || exit 1
HERE=$(pwd); APP=com.h96.dectest; DBG=/sys/kernel/debug
[ -d $DBG/dri ] || mount -t debugfs none $DBG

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

*)  sed -n '2,13p' "$0"; exit 2 ;;
esac
