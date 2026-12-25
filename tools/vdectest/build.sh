#!/bin/bash
# Build the test programs as static arm64 binaries: build.sh OUTPUT_DIR
# Needs gcc-aarch64-linux-gnu (the same compiler that builds the kernel).
set -euo pipefail
O=${1:?usage: $0 OUTPUT_DIR}; mkdir -p "$O"
cd -- "$(dirname -- "${BASH_SOURCE[0]}")"
for p in vdecraw memguard kexecload; do
    "${CROSS_COMPILE:-aarch64-linux-gnu-}gcc" -static -O2 -Wall -Wextra -Werror -pthread -o "$O/$p" $p.c
done
ls -l "$O"/vdecraw "$O"/memguard "$O"/kexecload
