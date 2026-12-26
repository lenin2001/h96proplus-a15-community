#!/bin/bash
# Prepare the H96 Pro Plus kernel source tree from a CLEAN Linux v7.4 checkout by applying the
# active series of kernel/patches/series.json in order. Each step is committed, so that the
# result is inspectable with git log. Refuses on any other base or a dirty tree.
#
#   git clone --depth 1 --branch v7.4 https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git
#   build/prepare-kernel.sh /path/to/linux
#
# Then build with build/build-kernel.sh. Needs git and python3.
set -euo pipefail
REPO=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
KDIR=${1:?usage: $0 /path/to/clean/linux-v7.4}
SERIES="$REPO/kernel/patches/series.json"
PDIR="$REPO/kernel/patches"
cd "$KDIR"

want=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["base"]["commit"])' "$SERIES")
have=$(git rev-parse HEAD)
[ "$have" = "$want" ] || { echo "REFUSED: $KDIR is at $have, the series needs $want (Linux v7.4)" >&2; exit 3; }
dirt=$(git status --porcelain)       # on its own: a git that fails must not look like a clean tree
[ -z "$dirt" ] || { echo "REFUSED: $KDIR has local changes" >&2; exit 3; }
digest=$(bash "$REPO/build/series-digest.sh")

G="git -c user.name=h96-series -c user.email=h96-series@invalid -c commit.gpgsign=false"
steps=$(mktemp); trap 'rm -f "$steps"' EXIT
python3 - "$SERIES" <<'PY' > "$steps"
import json, sys
for s in json.load(open(sys.argv[1]))["active"]:
    if "copy" in s:
        print("copy", s["step"], s["copy"], s["to"])
    else:
        print(s["method"], s["step"], s["file"], "-")
PY
while read -r method step a b; do
    # one command after the other, not with &&: "set -e" does not stop at the first part of such a list,
    # and until 2026-12-26 a patch that did not apply was passed over with an "ok"
    case "$method" in
        git-am)  $G am -q "$PDIR/$a" ;;
        apply)   git apply --index "$PDIR/$a"; $G commit -qm "h96 step $step: $a" ;;
        reverse) git apply --index -R "$PDIR/$a"; $G commit -qm "h96 step $step: revert $a" ;;
        copy)    mkdir -p "$(dirname "$b")"; cp "$PDIR/$a" "$b"; git add -f "$b"
                 # nothing to commit if the file is the same already
                 git diff --cached --quiet || $G commit -qm "h96 step $step: add $b" ;;
        *)       echo "unknown method $method" >&2; exit 1 ;;
    esac
    echo "ok  step $step  $method  $a"
done < "$steps"
$G commit -q --allow-empty -m "h96 series complete (inputs $digest)"
echo "kernel tree prepared: $(git log --oneline -1)"
