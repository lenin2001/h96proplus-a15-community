#!/bin/bash
# One number for everything the kernel tree is made from: series.json and the content of every active
# file. prepare-kernel.sh writes it into the last commit, build-kernel.sh compares it, so that a tree
# from before the last change of a patch, the DTS or the configuration is not built by mistake.
set -euo pipefail
cd "$(dirname "$0")/../kernel/patches"
python3 - <<'PY'
import hashlib, json
raw = open("series.json", "rb").read()
h = hashlib.sha256(raw)
for step in json.loads(raw)["active"]:
    h.update(open(step.get("file") or step["copy"], "rb").read())
print(h.hexdigest()[:16])
PY
