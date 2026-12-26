#!/system/bin/sh
# logs.sh - runs ON THE BOX, as root: how much is Android to write into its log? Survives a restart.
#
#   logs.sh small    errors only, the sources that repeat themselves not even those, no tracing
#   logs.sh full     everything again, to look for a fault
#   logs.sh show     what is set, how long the log is, what lies on the eMMC (the default)
#   logs.sh clear    deletes the old log files of logcatd in /data/misc/logd, up to 128 MB
#
# The log itself is in memory, 256 KB for each of its parts; this size is fixed in a userdebug build.
NOISE="SystemServiceRegistry SettingsState libprocessgroup cutils-trace BluetoothPowerStatsCollector
    SabrStream SabrProcessor SabrFragmentedMp4Adapter SabrMatroskaAdapter SabrExtractorInput DefaultSabrChunkSource"

[ "$(id -u)" = 0 ] || { echo "needs root: su 0 sh $0"; exit 1; }
case ${1:-show} in
small)
    setprop persist.log.tag E
    for t in $NOISE; do setprop persist.log.tag.$t S; done
    setprop persist.sys.strictmode.disable true      # complaints of the system about itself, userdebug only
    setprop persist.traced.enable 0
    setprop logd.logpersistd stop ;;                 # no copy of the log on the eMMC
full)
    getprop | grep -oE '^\[persist\.log\.tag[^]]*' | cut -c2- | while read -r p; do setprop "$p" ""; done
    setprop persist.sys.strictmode.disable ""
    setprop persist.traced.enable 1 ;;
clear)
    # not "setprop logd.logpersistd clear": without the old size it looks for logcat.001 and the like and
    # leaves logcat.01 to logcat.64, 128 MB
    setprop logd.logpersistd stop; sleep 1
    rm -f /data/misc/logd/logcat /data/misc/logd/logcat.[0-9]* ;;
show) ;;
*)  sed -n '2,/^NOISE/p' "$0" | sed '$d; s/^# \{0,1\}//'; exit 2 ;;
esac
l=$(getprop persist.log.tag); echo "level: ${l:-everything}, $(getprop | grep -cE '^\[persist\.log\.tag\..*\[S\]') sources silent"
echo "tracing: $(getprop persist.traced.enable), copy on the eMMC: $(getprop init.svc.logcatd | grep running || echo off)"
for b in main system events crash; do echo "$b: $(logcat -d -b $b | grep -vc -- ------) lines"; done
du -sk /data/misc/logd /data/tombstones /data/anr /data/system/dropbox 2>/dev/null
