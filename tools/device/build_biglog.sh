#!/usr/bin/env bash
# WSL: biglog.c (the large-allocation logger) for the handheld.
set -euo pipefail
. "$(dirname "$0")/../env.sh"
cd "$(dirname "$0")"
gcc_dir=$(ls -d /usr/lib/gcc-cross/aarch64-linux-gnu/* | sort -V | tail -1)
clang --target=aarch64-linux-gnu --sysroot="$HALO3_SYSROOT" --gcc-install-dir="$gcc_dir" -fuse-ld=lld -static-libgcc \
    -shared -fPIC -O1 biglog.c -ldl -o ~/h700/h3tools/biglog.so
ls -la ~/h700/h3tools/biglog.so
