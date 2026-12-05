#!/usr/bin/env bash
# WSL: the ABI checks, x86_64 (native) against aarch64 (qemu-aarch64-static on the glibc 2.31 sysroot). The game half
# (vmx_game.cpp) is compiled with a game unit's flags from each build's build.ninja, the host half (abi_host.c) with a
# runtime unit's, and both link the builds' own fiber, CRT and libc-bridge objects, so the check covers what ships.
# The x86_64 run is the reference: the arm64 build must compute the same VMX results and fiber sums.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
. "$here/../env.sh"
X64=${X64_BUILD:-$H3/build-pc/x64ref} # an x86_64 configuration of the same tree (only these objects are built)
work=${WORK:-$HOME/h700/h3tests}
mkdir -p "$work"
[ -f "$X64/build.ninja" ] || cmake -S "$H3/port/build" -B "$X64" -G Ninja \
  --toolchain "$H3/port/build/toolchains/x86_64-linux-gnu.cmake" > "$work/x64-configure.log"
units=(port/sdk/kernel/fibers_linux.c port/sdk/runtime/crt_linux.c port/sdk/runtime/libc_msabi_linux.c)

build() { # build BUILD_DIR ARCH OUT
  local dir=$1 arch=$2 out=$3 o=$work/$2
  mkdir -p "$o"
  local objs=() u
  for u in "${units[@]}"; do objs+=("CMakeFiles/halo3_runtime.dir$H3/$u.o"); done
  ninja -C "$dir" "${objs[@]}" > /dev/null
  local host=(--target=$arch-linux-gnu) link=()
  if [ "$arch" = aarch64 ]; then
    local cache=$dir/CMakeCache.txt
    host+=(--sysroot="$(sed -n 's/^HALO3_SYSROOT:[A-Z]*=//p' "$cache")")
    link=(--gcc-install-dir="$(sed -n 's/^HALO3_GCC_INSTALL_DIR:[A-Z]*=//p' "$cache")" -static-libgcc)
  fi
  flags() { # the DEFINES, INCLUDES and FLAGS of one object in DIR's build.ninja
    awk -v key="build $1:" 'index($0, key) == 1 { on = 1; next } on && /^build / { exit } on { print }' "$dir/build.ninja" \
      | sed -n 's/^  \(DEFINES\|INCLUDES\|FLAGS\) = //p' | tr '\n' ' '
  }
  (cd "$dir" && eval "clang++ ${host[*]} $(flags "CMakeFiles/halo3_game.dir$H3/tu/blamlibxbox/particle_system.cpp.o") \
     -c '$here/vmx_game.cpp' -o '$o/vmx_game.o'")
  "$H3/port/build/elf-names.sh" "$o/vmx_game.o" "$o/vmx_game.elf.o" "$("$H3/port/build/ms-libc-map.sh" "$arch" "$o")"
  (cd "$dir" && eval "clang ${host[*]} $(flags "CMakeFiles/halo3_runtime.dir$H3/port/sdk/kernel/fibers_linux.c.o") \
     -c '$here/abi_host.c' -o '$o/abi_host.o'")
  clang "${host[@]}" "${link[@]}" -fuse-ld=lld -no-pie -o "$out" "$o/abi_host.o" "$o/vmx_game.elf.o" \
    "${objs[@]/#/$dir/}" -lpthread -lm -Wl,--unresolved-symbols=ignore-in-object-files
  echo "$arch: __chkstk calls in the game half: $(llvm-objdump -dr "$o/vmx_game.o" | grep -c 'R_.*__chkstk' || true)"
}

build "$X64" x86_64 "$work/abi_x64"
build "$H3B" aarch64 "$work/abi_a64"
"$work/abi_x64" > "$work/out_x64.txt"
qemu-aarch64-static -L "$HALO3_SYSROOT" "$work/abi_a64" > "$work/out_a64.txt"
tail -2 "$work/out_a64.txt"
if diff -q "$work/out_x64.txt" "$work/out_a64.txt" > /dev/null; then
  echo "abi tests: aarch64 matches x86_64 ($(wc -l < "$work/out_a64.txt") lines)"
else
  echo "abi tests: DIFFER"; diff "$work/out_x64.txt" "$work/out_a64.txt" | head -20; exit 1
fi
