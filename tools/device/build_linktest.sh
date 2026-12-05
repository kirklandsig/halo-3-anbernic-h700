#!/usr/bin/env bash
# WSL: linktest.c for the handheld.
set -euo pipefail
. "$(dirname "$0")/../env.sh"
cd "$(dirname "$0")"
gcc_dir=$(ls -d /usr/lib/gcc-cross/aarch64-linux-gnu/* | sort -V | tail -1)
clang --target=aarch64-linux-gnu --sysroot="$HALO3_SYSROOT" --gcc-install-dir="$gcc_dir" -fuse-ld=lld -static-libgcc \
    -I ~/h700/deps/glinc -O1 linktest.c -ldl -o ~/h700/h3tools/linktest
ls -la ~/h700/h3tools/linktest
