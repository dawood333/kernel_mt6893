#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
set -euo pipefail

if [[ $# != 2 ]]; then
    printf 'Usage: %s {stock|bakasu|susfs} OUTPUT_DIR\n' "$0" >&2
    exit 2
fi

mode=$1
output=$(realpath -m "$2")
droidspaces=${DROIDSPACES:-false}
case "$mode" in stock|bakasu|susfs) ;; *) printf 'Unsupported mode: %s\n' "$mode" >&2; exit 2 ;; esac
case "$droidspaces" in true|false) ;; *) printf 'DROIDSPACES must be true or false\n' >&2; exit 2 ;; esac

cd "$(dirname "$0")/.."
exec 9> .build.lock
flock 9

unset KBUILD_KSU
bakasu_commit=none
if [[ "$mode" != stock ]]; then
    sh scripts/prepare-bakasu.sh
    export KBUILD_KSU=1
    bakasu_commit=$(git -C drivers/kernelsu rev-parse HEAD)
fi

mkdir -p "$output"
kmake=(make O="$output" ARCH=arm64 CC=clang LD=ld.lld
       CLANG_TRIPLE=aarch64-linux-gnu- CROSS_COMPILE=aarch64-linux-android-
       CROSS_COMPILE_ARM32=arm-linux-androideabi- CROSS_COMPILE_COMPAT=arm-linux-androideabi-)
"${kmake[@]}" ares_defconfig

if [[ "$droidspaces" == true ]]; then
    fragment=arch/arm64/configs/droidspaces.config
    scripts/kconfig/merge_config.sh -m -O "$output" "$output/.config" "$fragment"
    "${kmake[@]}" olddefconfig
    while IFS= read -r setting; do
        grep -Fxq -- "$setting" "$output/.config" || {
            printf 'Missing Droidspaces configuration: %s\n' "$setting" >&2
            exit 1
        }
    done < <(grep '^CONFIG_' "$fragment")
fi

if [[ "$mode" == stock ]]; then
    if grep -Eq '^CONFIG_KSU(_[A-Z0-9_]+)?=[ym]$' "$output/.config"; then
        printf 'Stock config unexpectedly enables BakaSU\n' >&2
        exit 1
    fi
else
    bash scripts/configure-bakasu.sh "$output/.config" "$mode" "${kmake[@]}"
fi

jobs=${BUILD_JOBS:-$(nproc)}
"${kmake[@]}" -j"$jobs" security/selinux/ init/
# Build the compressed kernel and Ares SoC DTB as independent targets.
"${kmake[@]}" -j"$jobs" Image.gz
"${kmake[@]}" -j"$jobs" arch/arm64/boot/dts/mediatek/mt6893.dtb

kernel="$output/arch/arm64/boot/Image.gz"
dtb="$output/arch/arm64/boot/dts/mediatek/mt6893.dtb"
test -s "$kernel"
test -s "$dtb"
mkdir -p "$output/split"
cp "$kernel" "$output/split/Image.gz"
cp "$dtb" "$output/split/mt6893.dtb"
printf 'device=ares\nmode=%s\nkernel_commit=%s\nbakasu_commit=%s\ndroidspaces=%s\n' \
    "$mode" "$(git rev-parse HEAD)" "$bakasu_commit" "$droidspaces" > "$output/split/build-info.txt"
