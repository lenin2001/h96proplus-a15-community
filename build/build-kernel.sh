#!/bin/bash
# Build the kernel Image, Image.gz and the board DTB from a tree prepared by build/prepare-kernel.sh,
# always in a FRESH output directory (stale objects cannot leak in), and print SHA-256 values.
#
#   build/build-kernel.sh /path/to/linux /path/to/new-output-dir
#
# Needs: gcc-aarch64-linux-gnu, make, bc, flex, bison, libssl-dev, libelf-dev, dtc, and for the Binder
# driver, which Linux 7.4 has only in Rust: rustc 1.85 or newer with its sources, bindgen 0.71.1 or newer,
# libclang. Ubuntu 24.04: rustc-1.91 rust-1.91-src bindgen-0.71 libclang-18-dev. Other names or versions:
# RUSTC=... RUSTDOC=... BINDGEN=... RUST_LIB_SRC=... in the environment.
set -euo pipefail
KDIR=${1:?usage: $0 KERNEL_TREE OUTPUT_DIR}
O=${2:?usage: $0 KERNEL_TREE OUTPUT_DIR}
# both as seen from here, not from the kernel tree
[ -d "$KDIR" ] || { echo "no such kernel tree: $KDIR" >&2; exit 2; }
KDIR=$(cd "$KDIR" && pwd); case "$O" in /*) ;; *) O=$PWD/$O ;; esac
want=$(bash "$(dirname "$0")/series-digest.sh")
[ ! -e "$O" ] || { echo "REFUSED: $O exists; use a new, empty output directory" >&2; exit 3; }
export ARCH=arm64 CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
# The kernel embeds "user@host" and the build time in its version string: keep the builder's
# account and machine name out of the image, and make rebuilds comparable.
export KBUILD_BUILD_USER=${KBUILD_BUILD_USER:-h96} KBUILD_BUILD_HOST=${KBUILD_BUILD_HOST:-builder}
export KBUILD_BUILD_TIMESTAMP=${KBUILD_BUILD_TIMESTAMP:-2026-10-10}
cd "$KDIR"
# (no 'git log | grep -q' here: with pipefail, grep -q closing the pipe early makes git log fail)
mark=$(git log --format=%s --grep='^h96 series complete' -1)
[ -n "$mark" ] || { echo "REFUSED: tree was not prepared by build/prepare-kernel.sh" >&2; exit 3; }
[ "$mark" = "h96 series complete (inputs $want)" ] || {
    echo "REFUSED: series.json or one of its files has changed since this tree was prepared; prepare a clean one again" >&2; exit 3; }
tool() { local v; for v in "$@"; do command -v "$v" > /dev/null && { echo "$v"; return; }; done; echo "${!#}"; }
RUSTC=${RUSTC:-$(tool rustc-1.91 rustc-1.89 rustc-1.85 rustc)}
RUSTDOC=${RUSTDOC:-$(tool "${RUSTC/rustc/rustdoc}" rustdoc)}
BINDGEN=${BINDGEN:-$(tool bindgen-0.71 bindgen)}
RUST=("RUSTC=$RUSTC" "RUSTDOC=$RUSTDOC" "BINDGEN=$BINDGEN")
SRC=${RUST_LIB_SRC:-/usr/src/rustc-$("$RUSTC" --version 2>/dev/null | cut -d' ' -f2 || true)/library}
[ -d "$SRC" ] && RUST+=("RUST_LIB_SRC=$SRC")
mkdir -p "$O"
make -s O="$O" "${RUST[@]}" rustavailable || { echo "REFUSED: no usable Rust, see the first lines of this script" >&2; exit 3; }
make -s O="$O" "${RUST[@]}" h96proplus_defconfig
# guard against the classic trap: a make without ARCH=arm64 silently produces a host .config
grep -q '^CONFIG_ARM64=y' "$O/.config" || { echo "not an arm64 .config" >&2; exit 1; }
grep -q '^CONFIG_CMDLINE_PARTITION=y' "$O/.config" || { echo "CONFIG_CMDLINE_PARTITION missing" >&2; exit 1; }
# without Rust the option disappears without a word, and Android does not start
grep -q '^CONFIG_ANDROID_BINDER_IPC_RUST=y' "$O/.config" || { echo "CONFIG_ANDROID_BINDER_IPC_RUST missing" >&2; exit 1; }
[ "$(grep -c '^CONFIG_.*MESON.*=y' "$O/.config")" -ge 40 ] || { echo "Meson options missing" >&2; exit 1; }
make -s O="$O" "${RUST[@]}" -j"$(nproc)" Image Image.gz amlogic/meson-gxm-h96proplus.dtb
cd "$O/arch/arm64/boot"
sha256sum Image Image.gz dts/amlogic/meson-gxm-h96proplus.dtb
