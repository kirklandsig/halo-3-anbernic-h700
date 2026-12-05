#!/usr/bin/env bash
# WSL: one C file of tools/device for the handheld (aarch64, the glibc 2.31 sysroot).
#   build_tool.sh SOURCE.c OUTPUT [compiler flags...]   e.g. build_tool.sh cpuprof.c cpuprof.so -shared -fPIC -lpthread
set -euo pipefail
. "$(dirname "$0")/../env.sh"
cd "$(dirname "$0")"
src=$1 out=$2
shift 2
gcc_dir=$(ls -d /usr/lib/gcc-cross/aarch64-linux-gnu/* | sort -V | tail -1)
clang --target=aarch64-linux-gnu --sysroot="$HALO3_SYSROOT" --gcc-install-dir="$gcc_dir" -fuse-ld=lld -static-libgcc \
    -O1 "$src" "$@" -o ~/h700/h3tools/"$out"
ls -la ~/h700/h3tools/"$out"
