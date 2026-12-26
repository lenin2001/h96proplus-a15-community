#!/system/bin/sh
# sleeptest.sh - runs ON THE BOX, as root. It ends every sleep by the wake-up timer of meson_gx_pm, so
# nobody has to press a button. Start it detached from adb, the network is gone while the box sleeps:
#
#   su 0 sh -c 'nohup setsid sh /data/local/tmp/sleeptest.sh power 5 20 /data/local/tmp/power.txt > /dev/null 2>&1 &'
#
#   sleeptest.sh power CYCLES SECONDS LOG    Android goes to sleep as after the POWER button (the key comes
#                                            from "input", not from the remote): who ended the sleep, when?
#   sleeptest.sh hand CYCLES SECONDS LOG     "echo mem" while the picture is on, a way that POWER never takes.
#                                            Are the settings of the HDMI transmitter still there afterwards?
#   sleeptest.sh lowmem CYCLES SECONDS LOG   as power, with video memory for a single picture left (needs
#                                            ./dumbfill). Does Android survive the animation of the screen?
#   sleeptest.sh devices                     every device with its driver, to compare two kernels
#
# hand needs a screen; "boxtest.sh tv" of tools/vdectest pretends that there is one.
cd "$(dirname "$0")" || exit 1
TIMER=/sys/module/meson_gx_pm/parameters/auto_wake_s; DBG=/sys/kernel/debug
usage() { sed -n '2,/^cd /p' "${0##*/}" | sed '$d; s/^# \{0,1\}//'; exit 2; }

prepare() {     # CYCLES SECONDS LOG
    for v in "$1" "$2"; do case $v in ''|0|*[!0-9]*) usage ;; esac; done
    [ "$2" -ge 5 ] && [ "$2" -le 3600 ] && [ -n "$3" ] || usage
    # out of the control group of adb, or Android stops us together with adb
    echo $$ > /sys/fs/cgroup/cgroup.procs; exec > "$3" 2>&1; uname -rv
    # The timer stays armed until the end. Switched off after every cycle, it was missing just when Android
    # went to sleep later than expected, and nobody can wake the box over the network.
    echo "$2" > $TIMER
    [ "$(cat $TIMER)" = "$2" ] || { echo "the wake-up timer can not be set, no test"; exit 1; }
    [ -d $DBG/dri ] || mount -t debugfs none $DBG
}
finish() {      # first wake Android up for good, then disarm: a sleep that is still to come needs the timer
    input keyevent 224; sleep 3; echo 0 > $TIMER; echo "$1"
}
slept() { cat /sys/power/suspend_stats/success; }
wait_wake() {   # SECONDS: until the driver says who has woken the box, false if it did not sleep at all
    n=0; while [ $n -lt $(($1 * 2 + 60)) ]; do dmesg | grep -q "woken by" && return 0; sleep 0.5; n=$((n + 1)); done; return 1
}
reason() { echo "$(dmesg | grep -oE 'woken by.*' | head -1) $(dmesg | grep -oE '[0-9]+ false alarm.*' | head -1)"; }

case $1 in
power|lowmem)
    kind=$1; prepare "$2" "$3" "$4"; i=0; bad=0
    while [ $i -lt "$2" ]; do
        i=$((i + 1)); input keyevent 224; sleep 2; input keyevent 3; sleep 2
        a=$(pidof system_server); s=$(slept)
        if [ $kind = lowmem ]; then
            : > dumbfill.txt; ./dumbfill 10 1 > dumbfill.txt 2>&1 &
            n=0; while [ $n -lt 16 ] && ! grep -q holding dumbfill.txt; do sleep 0.5; n=$((n + 1)); done
            grep -q holding dumbfill.txt || { cat dumbfill.txt; finish "the memory could not be used up, no test"; exit 1; }
        fi
        dmesg -C; input keyevent 26
        if wait_wake "$3"; then sleep 3; r="$(reason)"
        else r="DID NOT SLEEP: $(dumpsys power 2>/dev/null | grep WAKE_LOCK | grep -v SCREEN_BRIGHT | head -2 | tr -s ' ' | tr '\n' ';')"; bad=$((bad + 1)); fi
        [ "$a" = "$(pidof system_server)" ] || { r="$r, ANDROID STARTED ANEW"; bad=$((bad + 1)); }
        echo "$i: slept $(($(slept) - s)) time(s), $r"; sync
    done
    finish "done, $bad faults" ;;

hand)
    prepare "$2" "$3" "$4"; input keyevent 224; input keyevent 3; sleep 3
    regs=$(ls -d $DBG/regmap/*hdmi-tx | head -1)
    # sixteen registers of the frame composer (0x1000 to 0x100f). The length of a line depends on the kernel:
    # 10 characters in 7.1, 9 in 7.4. Never read the whole file: some blocks have no clock, and reading
    # them stops the box
    line=$(dd if="$regs/registers" bs=12 count=1 2>/dev/null | head -n 1 | wc -c)
    composer() { dd if="$regs/registers" bs="$line" skip=4096 count=16 2>/dev/null | cut -d: -f2 | tr -d ' \n'; }
    before=$(composer); echo "before: $before"; i=0; bad=0
    [ ${#before} = 32 ] || { finish "the transmitter can not be read, no test"; exit 1; }
    while [ $i -lt "$2" ]; do
        i=$((i + 1)); input keyevent 224; dmesg -C; echo mem > /sys/power/state; e=$?; sleep 2; after=$(composer)
        [ $e = 0 ] && [ "$after" = "$before" ] && r=fine || { r="WRONG: $after"; bad=$((bad + 1)); }
        echo "$i: result $e, $(reason), transmitter $r"; sync; sleep 2
    done
    finish "done, $bad of $2 wrong" ;;

devices)
    for b in /sys/bus/*; do for d in "$b"/devices/*; do
        [ -e "$d" ] || continue; l=$(readlink "$d/driver"); echo "${b##*/} ${d##*/} -> ${l##*/}"
    done; done | sort ;;

*)  usage ;;
esac
