#!/usr/bin/env bash
# The main loop of device/h96proplus/bootwatchdog.sh with faked properties and a faked clock:
# it must restart a box that hangs, and must leave a healthy one alone.
set -euo pipefail
script="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/device/h96proplus/bootwatchdog.sh"
failed=0

# check NAME EXPECTED "SECOND:property=value ..."
check() {
    local got
    got=$(bash -c '
        T=0; EVENTS=$2; declare -A P
        getprop() {
            local e kv
            for e in $EVENTS; do kv=${e#*:}; [ "${e%%:*}" -le $T ] && P[${kv%%=*}]=${kv#*=}; done
            echo "${P[$1]:-}"
        }
        sleep() { T=$((T + $1)); [ $T -gt 5000 ] && { echo "still waiting"; exit; }; return 0; }
        is_sd_boot() { return 1; }
        clear_boot_counter() { :; }
        snapshot_wedge() { T=$((T + 20)); }
        escalate_try_flag() { :; }
        sync() { :; }
        IP=
        src=$(sed -e "s#/data/bootwatchdog.log#/dev/null#g; s#> /dev/kmsg#> /dev/null#g" "$1")
        eval "$(grep -E "^(WEDGE|SLOW)_CHECKS=" <<< "$src")"
        eval "$(sed -n "/^recovering()/,/^finished()/p" <<< "$src")"
        eval "$(sed -n "/^hard_reboot() {/,/^}/p" <<< "$src" | sed \
            -e "s#^ *echo [1s] > /proc.*#    :#" -e "s#^ *echo b > /proc.*#    echo \"restart at \$T\"; exit#")"
        eval "$(sed -n "/^RECOVER_CHECKS=/,\$p" <<< "$src" |
            sed "s#finished && exit 0#finished \&\& { echo \"done at \$T\"; exit 0; }#")"
    ' _ "$script" "$3")
    if [ "$got" = "$2" ]; then echo "ok: $1: $got"; else echo "FAILED: $1: '$got' instead of '$2'"; failed=1; fi
}

UP="0:init.svc.adbd=running"
CRASH="$UP 0:sys.boot_completed=1 0:vendor.h96.ui_restarted=1"
check "normal boot"                             "done at 90"      "10:init.svc.adbd=running 80:sys.boot_completed=1"
check "the first boot may take long"            "done at 900"     "60:init.svc.adbd=running 900:sys.boot_completed=1"
check "a boot that never ends"                  "restart at 1223" "60:init.svc.adbd=running"
check "init is stuck"                           "restart at 383"  ""
check "the interface crashes and comes back"    "done at 60"      "$CRASH 50:vendor.h96.ui_restarted=0"
check "it comes back late"                      "done at 300"     "$CRASH 290:vendor.h96.ui_restarted=0"
check "it comes back while the logs are saved"  "done at 350"     "$CRASH 310:vendor.h96.ui_restarted=0"
check "it never comes back"                     "restart at 323"  "$CRASH"
check "it crashes shortly before the watchdog's first deadline" "done at 1230" \
      "$UP 1150:sys.boot_completed=1 1140:x=1 1145:vendor.h96.ui_restarted=1 1210:vendor.h96.ui_restarted=0"
exit $failed
