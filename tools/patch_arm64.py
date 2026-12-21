#!/usr/bin/env python3
"""The H700 (aarch64) port of summers-aaron/halo-3, as edits to upstream.

Every file is rebuilt from the checkout's HEAD plus these edits, so the script is idempotent and reproduces the port
on a fresh clone:  python3 patch_arm64.py ~/h700/halo3
x86 builds keep upstream's preprocessor results (the new guards are equivalent on x86_64 and i686).
"""
import os
import re
import subprocess
import sys

REPO = os.path.expanduser(sys.argv[1] if len(sys.argv) > 1 else '~/h700/halo3')


def head(rel):
    return subprocess.run(['git', '-C', REPO, 'show', 'HEAD:' + rel], check=True, capture_output=True,
                          text=True).stdout


def sub(s, old, new, count=1, where=''):
    n = s.count(old)
    assert n == count, '%s: expected %d of %r, found %d' % (where, count, old[:70], n)
    return s.replace(old, new)


WRITTEN = set()  # files this run wrote (or found already right): their patched form, for apply_diff


def write(rel, text, mode=None):
    WRITTEN.add(rel)
    path = os.path.join(REPO, rel)
    old = open(path, newline='').read() if os.path.exists(path) else None
    if old != text:
        os.makedirs(os.path.dirname(path), exist_ok=True)
        open(path, 'w', newline='').write(text)
        print('wrote', rel)
    if mode is not None:
        os.chmod(path, mode)


def patch(rel, *pairs):
    s = head(rel)
    for pair in pairs:
        old, new = pair[0], pair[1]
        count = pair[2] if len(pair) > 2 else 1
        s = sub(s, old, new, count, rel)
    write(rel, s)


def wrap_body(s, signature, after_line, arm_body, where):
    """Inside the function that starts with `signature`, put the lines after `after_line` (to its closing brace) under
    #else of an #ifdef PORT_ARM64 whose branch is `arm_body`."""
    start = s.index(signature)
    cut = s.index(after_line, start) + len(after_line)
    end = s.index('\n}\n', cut) + 1
    assert end > cut, where
    return s[:cut] + '#ifdef PORT_ARM64\n' + arm_body + '#else\n' + s[cut:end] + '#endif\n' + s[end:]


# ---------------------------------------------------------------------------------------------------------------------
# Build: toolchain, CMake, stage-1 link, probe link, the libc map.

write('port/build/toolchains/aarch64-linux-gnu.cmake', r'''# 64-bit native Linux on ARM64 (the H700 handhelds: Cortex-A53, ARMv8.0-A).
# Game code (halo3_game, halo3_sdk) uses aarch64-pc-windows-msvc-elf (MS C++ ABI, LLP64: 4-byte long, 8-byte pointers,
# ELF64 objects, Windows on ARM64's calling convention). Host runtime / GPU / data code (halo3_runtime, halo3_data,
# halo3_gpu) uses native aarch64-linux-gnu against a glibc 2.31 sysroot (Debian 11), so one binary runs on every H700
# firmware (PortMaster's floor).
#
#   HALO3_SYSROOT=/path/to/bullseye-arm64/sysroot \
#   cmake -S port/build -B build-pc/a64 -G Ninja --toolchain port/build/toolchains/aarch64-linux-gnu.cmake
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)
set(CMAKE_C_COMPILER clang)
set(CMAKE_CXX_COMPILER clang++)
set(CMAKE_C_COMPILER_TARGET aarch64-linux-gnu)
set(CMAKE_CXX_COMPILER_TARGET aarch64-linux-gnu)
if(NOT HALO3_SYSROOT AND DEFINED ENV{HALO3_SYSROOT})
  set(HALO3_SYSROOT "$ENV{HALO3_SYSROOT}")
endif()
set(HALO3_SYSROOT "${HALO3_SYSROOT}" CACHE PATH "glibc 2.31 aarch64 sysroot")
if(HALO3_SYSROOT)
  set(CMAKE_SYSROOT "${HALO3_SYSROOT}")
endif()
# GCC's runtime for the link (crtbegin.o, libgcc): the sysroot has glibc only. The newest cross GCC by default.
if(NOT HALO3_GCC_INSTALL_DIR)
  file(GLOB _halo3_gcc_dirs LIST_DIRECTORIES true "/usr/lib/gcc-cross/aarch64-linux-gnu/*")
  list(SORT _halo3_gcc_dirs COMPARE NATURAL ORDER DESCENDING)
  list(GET _halo3_gcc_dirs 0 HALO3_GCC_INSTALL_DIR)
endif()
set(HALO3_GCC_INSTALL_DIR "${HALO3_GCC_INSTALL_DIR}" CACHE PATH "GCC install dir for the aarch64 link (crtbegin.o, libgcc)")
# Cortex-A53: ARMv8.0-A with CRC (no LSE atomics, no FP16, no dot product).
set(CMAKE_C_FLAGS_INIT "-mcpu=cortex-a53")
set(CMAKE_CXX_FLAGS_INIT "-mcpu=cortex-a53")
# libgcc linked in: the cross GCC's libgcc_s needs a newer glibc (2.34+) than the sysroot's 2.31.
set(CMAKE_EXE_LINKER_FLAGS_INIT "-fuse-ld=lld --gcc-install-dir=${HALO3_GCC_INSTALL_DIR} -static-libgcc")
set(HALO3_PORT_TARGET linux)
set(HALO3_PORT_ARCH aarch64)
# ThinLTO off: its MS-ABI bitcode path (port/build/lto-ms-elf.sh) is x86_64-only so far; the plain-object link is used.
set(HALO3_THINLTO OFF CACHE BOOL "Enable ThinLTO (-flto=thin) for optimized builds")
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
''')

patch('port/build/CMakeLists.txt',
      ('add_compile_options(-msse2 -mfpmath=sse -fno-strict-aliasing -fwrapv -fno-delete-null-pointer-checks\n'
       '                    -ftrivial-auto-var-init=zero)\n',
       '# The H700 port (aarch64) has no SSE flags (its float registers are IEEE single and double already), defines\n'
       '# PORT_ARM64 for every object (the game objects see a PowerPC Xbox, without __aarch64__), and does not realign the\n'
       '# host\'s stack (sp is 16-aligned in both of its ABIs).\n'
       'if(HALO3_PORT_ARCH STREQUAL "aarch64")\n'
       '  add_compile_definitions(PORT_ARM64=1)\n'
       '  set(halo3_simd_flags)\n'
       '  set(halo3_host_realign)\n'
       'else()\n'
       '  set(halo3_simd_flags -msse2 -mfpmath=sse)\n'
       '  set(halo3_host_realign -mstackrealign)\n'
       'endif()\n'
       'if(HALO3_PORT_ARCH STREQUAL "x86_64" OR HALO3_PORT_ARCH STREQUAL "aarch64")\n'
       '  set(HALO3_64 ON)\n'
       'endif()\n'
       'add_compile_options(${halo3_simd_flags} -fno-strict-aliasing -fwrapv -fno-delete-null-pointer-checks\n'
       '                    -ftrivial-auto-var-init=zero)\n'),
      ('    "SHELL:-include ${HALO3_PORT}/sdk/include/port_game_compat.h")\n'
       'if(HALO3_PORT_ARCH STREQUAL "x86_64")\n'
       '  list(APPEND halo3_defines HALO3_64BIT=1)\n'
       'endif()\n',
       '    "SHELL:-include ${HALO3_PORT}/sdk/include/port_game_compat.h")\n'
       'if(HALO3_PORT_ARCH STREQUAL "aarch64")\n'
       '  # As for x86 above: the game sees the PowerPC Xbox, not the target\'s macros. Each float operation is rounded on\n'
       '  # its own (no fused multiply-add), as in the SSE2 builds, so the game computes what the PC builds compute.\n'
       '  list(APPEND halo3_flags -ffp-contract=off -U_M_ARM64 -U__aarch64__ -U__arm64__ -U__ARM_NEON -U__ARM_NEON__\n'
       '       -U__ARM_ARCH)\n'
       'endif()\n'
       'if(HALO3_64)\n'
       '  list(APPEND halo3_defines HALO3_64BIT=1)\n'
       'endif()\n'),
      ('  # SEH (__try) has no Linux runtime: port/sdk/include/port_seh.h maps it to plain blocks.\n'
       '  if(HALO3_PORT_ARCH STREQUAL "x86_64")\n'
       '    list(APPEND halo3_flags --target=x86_64-pc-windows-msvc-elf "SHELL:-include ${HALO3_PORT}/sdk/include/port_seh.h")\n'
       '  else()\n'
       '    list(APPEND halo3_flags --target=i686-pc-windows-msvc-elf "SHELL:-include ${HALO3_PORT}/sdk/include/port_seh.h")\n'
       '  endif()\n',
       '  # SEH (__try) has no Linux runtime: port/sdk/include/port_seh.h maps it to plain blocks.\n'
       '  # On aarch64 that is Windows on ARM64\'s convention (port/sdk/runtime/port_abi.h bridges its varargs).\n'
       '  set(halo3_game_arch "${HALO3_PORT_ARCH}")\n'
       '  if(NOT halo3_game_arch)\n'
       '    set(halo3_game_arch i686)\n'
       '  endif()\n'
       '  list(APPEND halo3_flags --target=${halo3_game_arch}-pc-windows-msvc-elf "SHELL:-include ${HALO3_PORT}/sdk/include/port_seh.h")\n'),
      ('"${HALO3_PORT}/sdk/d3d/gpu_*.cpp" "${HALO3_PORT}/sdk/d3d/xenos_*.cpp" "${HALO3_PORT}/sdk/d3d/d3d12_*.cpp")\n',
       '"${HALO3_PORT}/sdk/d3d/gpu_*.cpp" "${HALO3_PORT}/sdk/d3d/xenos_*.cpp" "${HALO3_PORT}/sdk/d3d/d3d12_*.cpp"\n'
       '     "${HALO3_PORT}/sdk/d3d/gles_*.cpp")\n'),
      ('"/sdk/d3d/(vulkan|gpu|xenos|d3d12)_[^/]*\\\\.cpp$"', '"/sdk/d3d/(vulkan|gpu|xenos|d3d12|gles)_[^/]*\\\\.cpp$"'),
      ('if(HALO3_PORT_ARCH STREQUAL "x86_64")\n  target_compile_definitions(halo3_', 'if(HALO3_64)\n  target_compile_definitions(halo3_', 3),
      ('target_compile_options(halo3_gpu PRIVATE -fno-exceptions -fno-rtti -fno-threadsafe-statics',
       'target_compile_options(halo3_gpu PRIVATE -O3 -fno-exceptions -fno-rtti -fno-threadsafe-statics'),
      ('PRIVATE -mstackrealign)', 'PRIVATE ${halo3_host_realign})', 3),
      ('"${HALO3_RETAIL_PE}" "${HALO3_PORT_ARCH}"\n',
       '"${HALO3_RETAIL_PE}" "${HALO3_PORT_ARCH}"\n          "${CMAKE_SYSROOT}" "${HALO3_GCC_INSTALL_DIR}"\n'))

write('port/sdk/runtime/ms_libc_direct_a64.txt', '''# The C library functions of ms_libc_linux64.map that the aarch64 game calls directly (port/build/ms-libc-map.sh):
# their __ms_* wrappers only forward the same arguments, and Windows on ARM64 passes them as AAPCS64 does (fixed
# arguments, no long, wchar_t or callback types). No game object defines them itself. Every other entry keeps its
# wrapper: 32-bit long (labs, atol, strtol, strtoul, fseek, ftell), 16-bit wchar_t (isw*, towlower), varargs (fscanf),
# callbacks (atexit, qsort), the MS rounding and domain rules (ceil, floor, fabs, sqrt), abort and free.
abs acos acosf asin asinf atan atan2 atan2f atanf atoi calloc cos cosf exp expf fclose fflush fgets fmod fmodf fopen
fread fwrite getenv isalnum isalpha isdigit isspace isxdigit ldexp log log10 log10f logf malloc memcmp memcpy memmove
memset pow powf realloc sin sinf strcat strchr strcmp strcpy strcspn strlen strncat strncmp strncpy strpbrk strrchr
strspn strstr strtod tan tanf tolower toupper
''')

write('port/build/ms-libc-map.sh', r'''#!/usr/bin/env bash
# port/build/ms-libc-map.sh ARCH WORK_DIR: prints the path of the symbol map that renames the 64-bit game objects' C
# library references to the MS-ABI wrappers (port/sdk/runtime/libc_msabi_linux.c), for port/build/elf-names.sh.
# x86_64: ms_libc_linux64.map as it is. aarch64: without the names in ms_libc_direct_a64.txt, which the game calls
# directly (WORK_DIR/ms_libc_a64.map, rewritten only when it changes, so the renamed objects stay current).
set -euo pipefail
arch=$1 work=$2
runtime=$(cd "$(dirname "$0")/../sdk/runtime" && pwd)
if [ "$arch" != aarch64 ]; then
  echo "$runtime/ms_libc_linux64.map"
  exit 0
fi
mkdir -p "$work"
map=$work/ms_libc_a64.map
awk 'FNR == NR { if ($0 !~ /^#/) for (i = 1; i <= NF; i++) direct[$i] = 1; next } !($1 in direct)' \
  "$runtime/ms_libc_direct_a64.txt" "$runtime/ms_libc_linux64.map" > "$map.new"
if cmp -s "$map.new" "$map"; then rm -f "$map.new"; else mv "$map.new" "$map"; fi
echo "$map"
''', 0o755)

patch('port/build/link-stage1.sh',
      ('# port/build/link-stage1.sh TARGET BUILD_DIR RETAIL_PE: the stage-1 link',
       '# port/build/link-stage1.sh TARGET BUILD_DIR RETAIL_PE [ARCH [SYSROOT [GCC_INSTALL_DIR]]]: the stage-1 link'),
      ('target=$1 build=$(cd "$2" && pwd) retail=$3 arch=${4:-i686}\n',
       'target=$1 build=$(cd "$2" && pwd) retail=$3 arch=${4:-i686} sysroot=${5:-} gcc_dir=${6:-}\n'),
      ('if [ ! -f "$retail" ]; then\n',
       '# HALO3_TRIAL_ONLY=1: stop after the trial link and the stub list (a build check that needs no retail image).\n'
       'trial_only=${HALO3_TRIAL_ONLY:-0}\n'
       'if [ "$trial_only" != 1 ] && [ ! -f "$retail" ]; then\n'),
      ('  # On x86_64 Linux, game/SDK objects use Win64 ms_abi so their libc/libm calls are redirected to __ms_* wrappers.\n',
       '  # On 64-bit Linux, game/SDK objects use the MS ABI (LLP64; Win64 ms_abi or Windows on ARM64) so their libc/libm\n'
       '  # calls are redirected to __ms_* wrappers (port/build/ms-libc-map.sh).\n'),
      ('  [ "$arch" = x86_64 ] && ms_map=$port/sdk/runtime/ms_libc_linux64.map\n',
       '  if [ "$arch" = x86_64 ] || [ "$arch" = aarch64 ]; then ms_map=$("$port/build/ms-libc-map.sh" "$arch" "$out"); fi\n'),
      ('    if [ "$arch" = x86_64 ]; then\n      sed "s|^$build/CMakeFiles/||" "$out/objects.txt" | grep -E',
       '    if [ -n "$ms_map" ]; then\n      sed "s|^$build/CMakeFiles/||" "$out/objects.txt" | grep -E'),
      ('  if [ "$arch" = x86_64 ]; then\n    stub_target=x86_64-linux-gnu\n    format=elf64\n  else\n',
       '  if [ "$arch" = x86_64 ]; then\n    stub_target=x86_64-linux-gnu\n    format=elf64\n'
       '  elif [ "$arch" = aarch64 ]; then\n    stub_target=aarch64-linux-gnu\n    format=elf64a\n'
       '    host_link=-static-libgcc # the cross GCC\'s libgcc_s needs glibc 2.34+; the sysroot has 2.31\n  else\n'),
      ('    clang --target="$stub_target" -fuse-ld=lld -no-pie',
       '    clang --target="$stub_target" ${sysroot:+--sysroot="$sysroot"} ${gcc_dir:+--gcc-install-dir="$gcc_dir"} ${host_link:-} -fuse-ld=lld -no-pie'),
      ('  > /dev/null 2> "$out/stubgen-list.log"\n',
       '  > /dev/null 2> "$out/stubgen-list.log"\n'
       'if [ "$trial_only" = 1 ]; then\n  echo "link-stage1: trial only: $(cat "$out/stubgen-list.log")"\n  exit 0\nfi\n'))

patch('port/probe/probe64.sh',
      ('# port/probe/probe64.sh: native 64-bit (x86_64) Linux probe link -> tmp/probe64/halo3_probe.\n',
       '# port/probe/probe64.sh: native 64-bit Linux probe link -> tmp/probe64/halo3_probe (x86_64) or\n'
       '# tmp/probe64-a64/halo3_probe (aarch64, the H700 handhelds: PROBE64_BUILD=build-pc/a64).\n'),
      ('--target=x86_64-linux-gnu', '$host', 7),  # before the arch block below, which spells the x86_64 target itself
      ('probe=${PROBE64_OUT:-$repo/tmp/probe64}\n'
       'out=$probe/stage1\n'
       'ms_map=$repo/port/sdk/runtime/ms_libc_linux64.map\n',
       '# The base build\'s arch, from its game flags (as winprobe.sh tells x86_64 from i686). aarch64 cross-links against\n'
       '# the toolchain\'s sysroot and GCC runtime (libgcc linked in: the cross GCC\'s libgcc_s needs glibc 2.34+).\n'
       'cache() { sed -n "s/^$1:[A-Z]*=//p" "$build/CMakeCache.txt"; }\n'
       'if grep -q -- \'--target=aarch64-pc-windows-msvc-elf\' "$build/build.ninja"; then\n'
       '  arch=aarch64 sysroot=$(cache HALO3_SYSROOT) gcc_dir=$(cache HALO3_GCC_INSTALL_DIR)\n'
       '  host="--target=aarch64-linux-gnu${sysroot:+ --sysroot=$sysroot}" link_flags="${gcc_dir:+--gcc-install-dir=$gcc_dir }-static-libgcc"\n'
       '  host_realign= probe_default=$repo/tmp/probe64-a64\n'
       'else\n'
       '  arch=x86_64 host=--target=x86_64-linux-gnu link_flags= host_realign=-mstackrealign probe_default=$repo/tmp/probe64\n'
       'fi\n'
       'probe=${PROBE64_OUT:-$probe_default}\n'
       'out=$probe/stage1\n'
       'ms_map=$("$repo/port/build/ms-libc-map.sh" "$arch" "$out")\n'),
      ('-std=c++17 -O2 -g -mstackrealign ', '-std=c++17 -O2 -g $host_realign '),
      ('"$(clang++ $host -print-file-name=libstdc++.a)"', '"$(clang++ $host $link_flags -print-file-name=libstdc++.a)"'),
      ('clang++ $host -fuse-ld=lld -no-pie -o "$probe/halo3_probe"', 'clang++ $host $link_flags -fuse-ld=lld -no-pie -o "$probe/halo3_probe"'))

# ---------------------------------------------------------------------------------------------------------------------
# The ABI bridge, PowerPC barriers and intrinsics, va_start.

write('port/sdk/runtime/port_abi.h', r'''// port/sdk/runtime/port_abi.h: 64-bit Linux calling-convention bridge between the game/SDK objects (compiled with
// --target=<arch>-pc-windows-msvc-elf: Win64 ms_abi on x86_64, Windows on ARM64's convention on aarch64) and the Linux
// host runtime/data/gpu objects (compiled with <arch>-linux-gnu: SysV AMD64 / AAPCS64). On i686 and Windows, both
// sides already share one ABI.
//
// On aarch64 the two conventions agree except for variadic functions (Windows passes every argument of one, floats
// included, in x0-x7 then the stack) and x18 (reserved on Windows; the game never reads it: its TLS is ELF TLS through
// TPIDR_EL0). So PORT_MS_ABI is empty there, and PORT_MS_VARIADIC_ABI gives a variadic host function the game calls the
// Windows convention (clang's ms_abi; __builtin_ms_va_start reads its arguments). An MS va_list is a char pointer,
// passed like any pointer: a function that takes one needs no attribute.
#ifndef PORT_ABI_H
#define PORT_ABI_H

#if defined(__x86_64__) && !defined(_WIN32)
#define PORT_MS_ABI __attribute__((ms_abi))
#define PORT_SYSV_ABI __attribute__((sysv_abi))
#define PORT_MS_VARIADIC_ABI PORT_MS_ABI
#elif defined(__aarch64__) && !defined(_WIN32)
#define PORT_MS_ABI
#define PORT_SYSV_ABI
#define PORT_MS_VARIADIC_ABI __attribute__((ms_abi))
#else
#define PORT_MS_ABI
#define PORT_SYSV_ABI
#define PORT_MS_VARIADIC_ABI
#endif

// The PowerPC ordering barriers lwsync and eieio (port/sdk/include/ppcintrinsics.h, port/sdk/vmx/ppc_intrinsics.c,
// winbase.h's lock barriers). x86 keeps that order itself (TSO): a compiler barrier. ARM64 does not: a dmb ish, as on
// the PowerPC. PORT_ARM64 is defined for every object of the aarch64 build (port/build/CMakeLists.txt).
#ifdef PORT_ARM64
#define PORT_PPC_ORDER_FENCE() __atomic_thread_fence(__ATOMIC_ACQ_REL)
// The spin-wait hint the x86 code spells as the pause instruction.
#define __builtin_ia32_pause() __builtin_arm_yield()
#else
#define PORT_PPC_ORDER_FENCE() __atomic_signal_fence(__ATOMIC_SEQ_CST)
#endif

#endif
''')

patch('port/sdk/include/ppcintrinsics.h',
      ('#define PORT_SDK_PPCINTRINSICS_H\n',
       '#define PORT_SDK_PPCINTRINSICS_H\n#include "../runtime/port_abi.h" /* PORT_PPC_ORDER_FENCE; the yield hint on ARM64 */\n'),
      ('__atomic_signal_fence(__ATOMIC_SEQ_CST)', 'PORT_PPC_ORDER_FENCE()', 2))

patch('port/sdk/xbox-api/include/ppcintrinsics.h',
      ('unsigned int _CountLeadingZeros(long val);\n',
       '#ifndef PORT_ARM64 /* clang declares it as an MSVC ARM64 intrinsic; port/sdk/include/ppcintrinsics.h maps the game\'s uses */\n'
       'unsigned int _CountLeadingZeros(long val);\n#endif\n'))

s = head('port/sdk/vmx/ppc_intrinsics.c')
s = sub(s, '// The barriers map to the x86 ordering that gives what they give (x86 is TSO:',
        '// The barriers map to the x86 ordering that gives what they give (on ARM64, PORT_PPC_ORDER_FENCE is a dmb ish; x86 is TSO:',
        1, 'ppc_intrinsics comment')
s = sub(s, '    case 0x7c0006ac: // eieio\n        __atomic_signal_fence(__ATOMIC_SEQ_CST);\n',
        '    case 0x7c0006ac: // eieio\n        PORT_PPC_ORDER_FENCE();\n', 1, 'ppc_intrinsics eieio')
clz = re.search(r'unsigned int PORT_MS_ABI _CountLeadingZeros\(long value\)[^\n]*\n', s)
s = (s[:clz.start()] + '#ifndef __aarch64__ // an MSVC ARM64 intrinsic in clang; the game uses port_ppc_clz there\n'
     + clz.group(0) + '#endif\n' + s[clz.end():])
write('port/sdk/vmx/ppc_intrinsics.c', s)

patch('port/sdk/xbox-api/include/vadefs.h',
      ('#ifdef HALO3_64BIT\n#define _INTSIZEOF(n) ((sizeof(n) + sizeof(__int64) - 1) & ~(sizeof(__int64) - 1))\n',
       '#ifdef PORT_ARM64\n'
       '/* clang\'s Windows on ARM64 __va_start takes other arguments: va_start (below) and code that calls the builtin\n'
       '   directly (Havok\'s hkString) start the list with the generic builtin, whose second argument names the last\n'
       '   parameter. */\n'
       '#define __va_start(pap, pv) __builtin_va_start(*(pap), *(pv))\n'
       '#endif\n\n'
       '#ifdef HALO3_64BIT\n#define _INTSIZEOF(n) ((sizeof(n) + sizeof(__int64) - 1) & ~(sizeof(__int64) - 1))\n'))

patch('port/sdk/xbox-api/include/winbase.h',
      ('#if defined(HALO3_64BIT)\n#define AcquireLockBarrier() __atomic_signal_fence(__ATOMIC_SEQ_CST)\n'
       '#define ReleaseLockBarrier() __atomic_signal_fence(__ATOMIC_SEQ_CST)\n',
       '#if defined(HALO3_64BIT)\n#include "../../runtime/port_abi.h" // PORT_PPC_ORDER_FENCE: lwsync\n'
       '#define AcquireLockBarrier() PORT_PPC_ORDER_FENCE()\n#define ReleaseLockBarrier() PORT_PPC_ORDER_FENCE()\n'))

# VMX helpers: AArch64 forms of the x86 builtins they are built on.
s = head('port/sdk/include/vectorintrinsics.h')
s = sub(s, '    int m = __builtin_ia32_movmskps(port_vmx_u32_to_f32(mask));\n'
           '    return (m == 0xf) ? 0x80u : ((m == 0) ? 0x20u : 0u);\n',
        '#ifdef PORT_ARM64\n'
        '    /* the sign bits, as movmskps reads them: all set when the smallest lane has it, none when the largest lacks it */\n'
        '    unsigned int all = __builtin_reduce_min(mask) >> 31, any = __builtin_reduce_max(mask) >> 31;\n'
        '    return all ? 0x80u : (any ? 0u : 0x20u);\n'
        '#else\n'
        '    int m = __builtin_ia32_movmskps(port_vmx_u32_to_f32(mask));\n'
        '    return (m == 0xf) ? 0x80u : ((m == 0) ? 0x20u : 0u);\n'
        '#endif\n', 1, 'vectorintrinsics cr6')
for name, op in (('vmaxfp', 'maximum'), ('vminfp', 'minimum')):
    s = wrap_body(s, 'static inline __vector4 port_vmx_%s(__vector4 VRA, __vector4 VRB)' % name,
                  '    port_v4sf b = port_vmx_to_v4sf(VRB);\n',
                  '    /* fmax/fmin order -0.0 below +0.0 and return a NaN quieted (b\'s when only b is one); VMX returns a\'s\n'
                  '       whenever a is one */\n'
                  '    port_v4su res = port_vmx_f32_to_u32(__builtin_elementwise_%s(a, b));\n'
                  '    port_v4su nan_a = port_vmx_i32_to_u32(a != a);\n'
                  '    port_v4su qnan_bit = { 0x00400000u, 0x00400000u, 0x00400000u, 0x00400000u };\n'
                  '    res = (res & ~nan_a) | ((port_vmx_f32_to_u32(a) | qnan_bit) & nan_a);\n'
                  '    return port_vmx_from_v4sf(port_vmx_u32_to_f32(res));\n' % op, name)
s = wrap_body(s, 'static inline __vector4 port_vmx_vctsxs(__vector4 VRB, unsigned int scale)',
              '    port_v4sf s = port_vmx_to_v4sf(VRB) * fvec;\n',
              '    /* fcvtzs truncates and saturates as vctsxs does: 2^31 and up give 0x7fffffff, NaN gives 0 */\n'
              '    port_v4si r;\n'
              '    __asm__("fcvtzs %0.4s, %1.4s" : "=w"(r) : "w"(s));\n'
              '    return port_vmx_from_v4si(r);\n', 'vctsxs')
write('port/sdk/include/vectorintrinsics.h', s)

# ---------------------------------------------------------------------------------------------------------------------
# Runtime: 64-bit guards, fibers, __chkstk, crash registers, libc and printf bridges, the low-4GB allocator.

H64 = '#ifdef HALO3_64BIT\n'  # "64-bit host with an MS-ABI game" (x86_64, aarch64); the build defines it for both
patch('port/sdk/kernel/kernel_linux.c',
      ('#ifdef __x86_64__\n', H64, 6),
      ('// Low-4GB segregated free-list heap for RtlAllocateHeap/HeapAlloc on x86_64 Linux',
       '// Low-4GB segregated free-list heap for RtlAllocateHeap/HeapAlloc on 64-bit Linux'),
      ('            void *p = mmap((void *)cand, size, prot, flags | MAP_FIXED_NOREPLACE, -1, 0);\n            if (p != MAP_FAILED) {\n',
       '            void *p = mmap((void *)cand, size, prot, flags | MAP_FIXED_NOREPLACE, -1, 0);\n'
       '            if (p != MAP_FAILED && p != (void *)cand) {\n'
       '                // a kernel before 4.17 reads MAP_FIXED_NOREPLACE as a hint and maps elsewhere: the range is taken\n'
       '                munmap(p, size);\n                errno = EEXIST;\n                p = MAP_FAILED;\n            }\n'
       '            if (p != MAP_FAILED) {\n'),
      ('    pthread_mutex_unlock(&port_low4g_lock);\n    return MAP_FAILED;\n}\n#endif\n',
       '    pthread_mutex_unlock(&port_low4g_lock);\n    return MAP_FAILED;\n}\n\n'
       '#ifndef MAP_32BIT\n'
       '// Read-write memory below 4 GB for host code where mmap has no MAP_32BIT (aarch64: port/data/cache_swap.cpp).\n'
       '// SIZE a multiple of 64 KB; released with munmap. 0 when there is no room.\n'
       'void *port_low4g_mmap(port_size size)\n{\n'
       '    void *p = port_mmap_low4g(size, 0x10000ul, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS);\n'
       '    return p == MAP_FAILED ? 0 : p;\n}\n#endif\n#endif\n'))

FIBER_A64 = r'''#elif defined(__aarch64__)
// AArch64 (AAPCS64 and Windows on ARM64 agree): the callee-saved x19-x28, the frame pointer x29, the link register x30,
// sp, the low halves of v8-v15 (d8-d15), and FPCR (rounding, flush-to-zero), as x86 keeps MXCSR and the x87 word.
typedef struct port_fiber {
    void *parameter;                // offset 0: matches Win32 GetFiberData()
    unsigned long long sp;          // 8
    unsigned long long x19_x30[12]; // 16: x19..x28, x29, x30
    unsigned long long d8_d15[8];   // 112
    unsigned long long fpcr;        // 176
    unsigned short is_thread;
    void *stack_map;
    unsigned long stack_map_size;
    void (PORT_MS_ABI *start_routine)(void *);
} port_fiber;
_Static_assert(__builtin_offsetof(port_fiber, x19_x30) == 16 && __builtin_offsetof(port_fiber, d8_d15) == 112
               && __builtin_offsetof(port_fiber, fpcr) == 176, "port_fiber_swap's offsets");

static __thread port_fiber *port_current_fiber;

__attribute__((naked)) static void port_fiber_swap(port_fiber *from, port_fiber *to)
{
    __asm__ volatile(
        // x0 = from, x1 = to
        "mov x9, sp\n\t"
        "str x9, [x0, #8]\n\t"
        "stp x19, x20, [x0, #16]\n\t"
        "stp x21, x22, [x0, #32]\n\t"
        "stp x23, x24, [x0, #48]\n\t"
        "stp x25, x26, [x0, #64]\n\t"
        "stp x27, x28, [x0, #80]\n\t"
        "stp x29, x30, [x0, #96]\n\t"
        "stp d8, d9, [x0, #112]\n\t"
        "stp d10, d11, [x0, #128]\n\t"
        "stp d12, d13, [x0, #144]\n\t"
        "stp d14, d15, [x0, #160]\n\t"
        "mrs x9, fpcr\n\t"
        "str x9, [x0, #176]\n\t"

        "ldr x9, [x1, #8]\n\t"
        "mov sp, x9\n\t"
        "ldp x19, x20, [x1, #16]\n\t"
        "ldp x21, x22, [x1, #32]\n\t"
        "ldp x23, x24, [x1, #48]\n\t"
        "ldp x25, x26, [x1, #64]\n\t"
        "ldp x27, x28, [x1, #80]\n\t"
        "ldp x29, x30, [x1, #96]\n\t"
        "ldp d8, d9, [x1, #112]\n\t"
        "ldp d10, d11, [x1, #128]\n\t"
        "ldp d12, d13, [x1, #144]\n\t"
        "ldp d14, d15, [x1, #160]\n\t"
        "ldr x9, [x1, #176]\n\t"
        "msr fpcr, x9\n\t"
        "ret\n\t"
    );
}
#else
'''
patch('port/sdk/kernel/fibers_linux.c',
      ('// port/sdk/kernel (Linux host): 32-bit i686 Win32 fiber API', '// port/sdk/kernel (Linux host): the Win32 fiber API (i686, x86_64, aarch64)'),
      ('        "retq\\n\\t"\n    );\n}\n#else\n', '        "retq\\n\\t"\n    );\n}\n' + FIBER_A64),
      ('    __asm__ volatile("stmxcsr %0" : "=m"(f->mxcsr));\n    __asm__ volatile("fnstcw %0" : "=m"(f->x87_cw));\n',
       '#ifdef __aarch64__\n    __asm__ volatile("mrs %0, fpcr" : "=r"(f->fpcr));\n#else\n'
       '    __asm__ volatile("stmxcsr %0" : "=m"(f->mxcsr));\n    __asm__ volatile("fnstcw %0" : "=m"(f->x87_cw));\n#endif\n'),
      ('    f->mxcsr = 0x1f80u;\n    f->x87_cw = 0x027fu;\n\n#ifdef __x86_64__\n',
       '#ifndef __aarch64__ // aarch64: fpcr stays 0 (calloc), IEEE round-to-nearest, as the default MXCSR and x87 word\n'
       '    f->mxcsr = 0x1f80u;\n    f->x87_cw = 0x027fu;\n#endif\n\n'
       '#if defined(__aarch64__)\n'
       '    // port_fiber_swap\'s ret goes to x30 with sp 16-aligned at the top of the new stack (x29 = 0 from calloc: the\n'
       '    // end of the frame chain).\n'
       '    f->sp = ((unsigned long long)(__UINTPTR_TYPE__)((char *)mem + total)) & ~15ull;\n'
       '    f->x19_x30[11] = (unsigned long long)(__UINTPTR_TYPE__)port_fiber_entry_trampoline; // x30\n'
       '#elif defined(__x86_64__)\n'))

patch('port/sdk/runtime/crt_linux.c',
      ('#ifdef __x86_64__\n// Win64 __chkstk:',
       '#if defined(__aarch64__)\n'
       '// Windows on ARM64 __chkstk: x15 holds the frame size in 16-byte units; it touches each page from sp down without\n'
       '// moving sp (the caller subtracts x15 << 4 itself) and may clobber only x16 and x17 (compiler-rt\'s chkstk.S).\n'
       '__asm__(\n'
       '    "\\t.text\\n"\n'
       '    "\\t.globl\\t__chkstk\\n"\n'
       '    "\\t.type\\t__chkstk, %function\\n"\n'
       '    "\\t.p2align\\t2\\n"\n'
       '    "__chkstk:\\n"\n'
       '    "\\tlsl\\tx16, x15, #4\\n"\n'
       '    "\\tmov\\tx17, sp\\n"\n'
       '    "1:\\n"\n'
       '    "\\tsub\\tx17, x17, #4096\\n"\n'
       '    "\\tsubs\\tx16, x16, #4096\\n"\n'
       '    "\\tldr\\txzr, [x17]\\n"\n'
       '    "\\tb.gt\\t1b\\n"\n'
       '    "\\tret\\n");\n'
       '#elif defined(__x86_64__)\n// Win64 __chkstk:'))

s = head('port/sdk/runtime/crash_linux.c')
s = sub(s, '#ifdef __x86_64__\n#define PORT_REG_IP REG_RIP\n#define PORT_REG_BP REG_RBP\n#define PORT_REG_SP REG_RSP\n#else\n'
           '#define PORT_REG_IP REG_EIP\n#define PORT_REG_BP REG_EBP\n#define PORT_REG_SP REG_ESP\n#endif\n',
        '#if defined(__aarch64__)\n'
        '// pc, the frame pointer x29 (frame[0] = the caller\'s x29, frame[1] = the return address, as on x86), sp\n'
        '#define PORT_UC_IP(uc) ((uc)->uc_mcontext.pc)\n#define PORT_UC_BP(uc) ((uc)->uc_mcontext.regs[29])\n'
        '#define PORT_UC_SP(uc) ((uc)->uc_mcontext.sp)\n'
        '#elif defined(__x86_64__)\n'
        '#define PORT_UC_IP(uc) ((uc)->uc_mcontext.gregs[REG_RIP])\n#define PORT_UC_BP(uc) ((uc)->uc_mcontext.gregs[REG_RBP])\n'
        '#define PORT_UC_SP(uc) ((uc)->uc_mcontext.gregs[REG_RSP])\n'
        '#else\n'
        '#define PORT_UC_IP(uc) ((uc)->uc_mcontext.gregs[REG_EIP])\n#define PORT_UC_BP(uc) ((uc)->uc_mcontext.gregs[REG_EBP])\n'
        '#define PORT_UC_SP(uc) ((uc)->uc_mcontext.gregs[REG_ESP])\n'
        '#endif\n', 1, 'crash')
s = sub(s, '(unsigned long)uc->uc_mcontext.gregs[PORT_REG_IP], (unsigned long)uc->uc_mcontext.gregs[PORT_REG_BP]',
        '(unsigned long)PORT_UC_IP(uc), (unsigned long)PORT_UC_BP(uc)', 2, 'crash frames')
s = sub(s, '(unsigned long *)uc->uc_mcontext.gregs[PORT_REG_SP]', '(unsigned long *)PORT_UC_SP(uc)', 1, 'crash sp')
write('port/sdk/runtime/crash_linux.c', s)

patch('port/sdk/runtime/libc_msabi_linux.c',
      ('// port/sdk/runtime/libc_msabi_linux.c: Win64 ms_abi -> SysV AMD64 libc/libm forwarders for Linux x86_64.\n'
       '// Game/SDK objects are compiled with --target=x86_64-pc-windows-msvc-elf (Win64 ms_abi, 32-bit long).\n',
       '// port/sdk/runtime/libc_msabi_linux.c: MS ABI -> host libc/libm forwarders for 64-bit Linux (x86_64: Win64\n'
       '// ms_abi -> SysV AMD64; aarch64: Windows on ARM64 -> AAPCS64, port/build/ms-libc-map.sh).\n'
       '// Game/SDK objects are compiled with --target=<arch>-pc-windows-msvc-elf (MS ABI, 32-bit long).\n'),
      ('#ifdef __x86_64__\n\n#include "port_abi.h"\n', H64 + '\n#include "port_abi.h"\n'),
      ('#include <emmintrin.h>\n', '#ifdef __x86_64__\n#include <emmintrin.h>\n#endif\n'),
      ('    return _mm_cvtsd_f64(_mm_sqrt_sd(_mm_setzero_pd(), _mm_set_sd(x)));\n',
       '#ifdef __aarch64__\n    return __builtin_elementwise_sqrt(x); // fsqrt (correctly rounded, as sqrtsd; never a libm call)\n#else\n'
       '    return _mm_cvtsd_f64(_mm_sqrt_sd(_mm_setzero_pd(), _mm_set_sd(x)));\n#endif\n'),
      ('    return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(x)));\n',
       '#ifdef __aarch64__\n    return __builtin_elementwise_sqrt(x); // fsqrt (correctly rounded, as sqrtss; never a libm call)\n#else\n'
       '    return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(x)));\n#endif\n'),
      ('PORT_MS_ABI int __ms_fscanf(FILE *f, const char *fmt, ...)', 'PORT_MS_VARIADIC_ABI int __ms_fscanf(FILE *f, const char *fmt, ...)'))

patch('port/sdk/runtime/ms_printf_linux.c', ('#ifdef __x86_64__\ntypedef __builtin_ms_va_list port_ms_va_list;\n',
                                             H64 + 'typedef __builtin_ms_va_list port_ms_va_list;\n'))

patch('port/sdk/kernel/xapi_system.c',
      ('void PORT_MS_ABI pix_add_named_counter(float value, const char *name, ...)',
       'void PORT_MS_VARIADIC_ABI pix_add_named_counter(float value, const char *name, ...)'))

patch('port/data/cache_swap.cpp',
      ('defined(__x86_64__) || defined(_M_X64)', 'defined(HALO3_64BIT)', 4),
      ('#else\n#include <sys/mman.h>\n#endif\n',
       '#else\n#include <sys/mman.h>\n#ifndef MAP_32BIT\nextern "C" void *port_low4g_mmap(size_t size); // port/sdk/kernel/kernel_linux.c\n#endif\n#endif\n'),
      ('#else\n    void *mem = mmap(0, map_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);\n',
       '#elif !defined(MAP_32BIT) // aarch64: below 4 GB through the kernel layer\'s allocator; munmap(mem, map_sz) releases it\n'
       '    void *mem = port_low4g_mmap(map_sz);\n    if (!mem) return 0;\n'
       '#else\n    void *mem = mmap(0, map_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);\n'))

# The reader also takes version 5 (GLSL ES modules for the GLES renderer: shader_pack.h, tools/patch_gles_shaders.py):
# the version 3 path with the 120-byte header, NUL-terminated text for modules, and each module's record and units.
patch('port/shaders/shader_pack.cpp',
      ('#if defined(__x86_64__) && !defined(_WIN32)\n// z_inflate* live in halo3_sdk (Win64 ms_abi, LLP64 where uLong is 32-bit); match its z_stream layout and ABI.\n',
       '#if defined(HALO3_64BIT) && !defined(_WIN32)\n// z_inflate* live in halo3_sdk (the MS ABI, LLP64 where uLong is 32-bit); match its z_stream layout and ABI.\n'),
      ('        if ((uint64_t)m.blob_offset + m.compressed_size > blob_size || m.spirv_size == 0 || (m.spirv_size & 3u))\n',
       '        // SPIR-V and DXBC are whole words; GLSL text (version 5) any length\n'
       '        if ((uint64_t)m.blob_offset + m.compressed_size > blob_size || m.spirv_size == 0 ||\n'
       '            ((m.spirv_size & 3u) && pack->module_format != SHADER_PACK_MODULE_FORMAT_GLSL))\n'),
      # The pack file mapped, not read into the heap (Linux): its pages stay file-backed and clean, so the kernel can
      # drop and reread them; on the 1 GB handhelds a 40-55 MB pack in the heap was a tenth of what the game had.
      ('#include "../data/data_crt.h"\n',
       '#include "../data/data_crt.h"\n#if defined(__linux__)\n#include <fcntl.h>\n#include <sys/mman.h>\n'
       '#include <sys/stat.h>\n#include <unistd.h>\n#endif\n'),
      ('uint8_t *read_file(const char *path, size_t *out_size)\n{\n',
       '// Frees what read_file or a copy gave: a mapping (mapped) or a heap block.\n'
       'void release_data(uint8_t *data, size_t size, bool mapped)\n{\n#if defined(__linux__)\n'
       '    if (mapped) {\n        munmap(data, size);\n        return;\n    }\n#endif\n'
       '    (void)size;\n    (void)mapped;\n    free(data);\n}\n\n'
       'uint8_t *read_file(const char *path, size_t *out_size, bool *out_mapped)\n{\n'
       '    *out_mapped = false;\n#if defined(__linux__)\n'
       '    const int fd = open(path, O_RDONLY | O_CLOEXEC);\n    if (fd >= 0) {\n        struct stat st;\n'
       '        void *map = fstat(fd, &st) == 0 && st.st_size > 0\n'
       '                        ? mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0) : MAP_FAILED;\n'
       '        close(fd);\n        if (map != MAP_FAILED) {\n            *out_size = (size_t)st.st_size;\n'
       '            *out_mapped = true;\n            return (uint8_t *)map;\n        }\n    }\n#endif\n'),
      ('s_shader_pack *open_owned(uint8_t *data, size_t size)\n{\n',
       's_shader_pack *open_owned(uint8_t *data, size_t size, bool mapped)\n{\n'),
      ('    if (!pack) {\n        free(data);\n        fail("shader pack: out of memory");\n        return NULL;\n    }\n'
       '    pack->data = data;\n    pack->size = size;\n    if (!validate(pack)) {\n        free(data);\n',
       '    if (!pack) {\n        release_data(data, size, mapped);\n        fail("shader pack: out of memory");\n'
       '        return NULL;\n    }\n    pack->data = data;\n    pack->size = size;\n    pack->mapped = mapped;\n'
       '    if (!validate(pack)) {\n        release_data(data, size, mapped);\n'),
      ('        free(pack->module_code);\n        free(data);\n        free(pack);\n',
       '        free(pack->module_code);\n        release_data(data, size, mapped);\n        free(pack);\n'),
      ('        size_t size = 0;\n        uint8_t *data = read_file(candidates[i], &size);\n        if (data)\n'
       '            return open_owned(data, size);\n',
       '        size_t size = 0;\n        bool mapped = false;\n        uint8_t *data = read_file(candidates[i], &size, &mapped);\n'
       '        if (data)\n            return open_owned(data, size, mapped);\n'),
      ('    return open_owned(copy, size);\n', '    return open_owned(copy, size, false);\n'),
      ('    free(pack->xenos_slots);\n    free(pack->data);\n    free(pack);\n',
       '    free(pack->xenos_slots);\n    release_data(pack->data, pack->size, pack->mapped);\n    free(pack);\n'),
      ('    uint32_t point_gs_module, root_signature_module; // version 4\'s, else SHADER_PACK_NOT_FOUND\n',
       '    uint32_t point_gs_module, root_signature_module; // version 4\'s, else SHADER_PACK_NOT_FOUND\n'
       '    bool mapped; // data is a mapping of the file (read_file), not a heap block\n'
       '    const s_shader_pack_file_glsl_module *glsl_modules; // version 5: a record per module, and their units\n'
       '    const s_shader_pack_file_glsl_unit *glsl_units;\n'
       '    uint32_t glsl_unit_count;\n'),
      ('                               : version == SHADER_PACK_VERSION_XENOS_DXIL ? sizeof(s_shader_pack_file_header_v4)\n',
       '                               : version == SHADER_PACK_VERSION_XENOS_DXIL ? sizeof(s_shader_pack_file_header_v4)\n'
       '                               : version == SHADER_PACK_VERSION_XENOS_GLSL ? sizeof(s_shader_pack_file_header_v5)\n'),
      ('        pack->root_signature_module = h4->root_signature_module;\n    }\n',
       '        pack->root_signature_module = h4->root_signature_module;\n    }\n'
       '    if (version == SHADER_PACK_VERSION_XENOS_GLSL) {\n'
       '        const s_shader_pack_file_header_v5 *h5 = (const s_shader_pack_file_header_v5 *)pack->data;\n'
       '        if (h5->module_format != SHADER_PACK_MODULE_FORMAT_GLSL)\n'
       '            return fail("shader pack: version 5 with an unknown module format");\n'
       '        if (!range_ok_v3(pack, h5->glsl_module_offset, h->module_count, sizeof(s_shader_pack_file_glsl_module)) ||\n'
       '            !range_ok_v3(pack, h5->glsl_unit_offset, h5->glsl_unit_count, sizeof(s_shader_pack_file_glsl_unit)))\n'
       '            return fail("shader pack: GLSL tables outside the file");\n'
       '        pack->module_format = SHADER_PACK_MODULE_FORMAT_GLSL;\n'
       '        pack->glsl_modules = (const s_shader_pack_file_glsl_module *)(pack->data + h5->glsl_module_offset);\n'
       '        pack->glsl_units = (const s_shader_pack_file_glsl_unit *)(pack->data + h5->glsl_unit_offset);\n'
       '        pack->glsl_unit_count = h5->glsl_unit_count;\n'
       '        for (uint32_t i = 0; i < h->module_count; ++i)\n'
       '            if ((uint64_t)pack->glsl_modules[i].first_unit + pack->glsl_modules[i].unit_count > h5->glsl_unit_count)\n'
       '                return fail("shader pack: bad GLSL module record");\n'
       '    }\n'),
      ('    if (h->version == SHADER_PACK_VERSION_XENOS || h->version == SHADER_PACK_VERSION_XENOS_DXIL)\n'
       '        return validate_v3(pack, h->version);\n',
       '    if (h->version == SHADER_PACK_VERSION_XENOS || h->version == SHADER_PACK_VERSION_XENOS_DXIL ||\n'
       '        h->version == SHADER_PACK_VERSION_XENOS_GLSL)\n'
       '        return validate_v3(pack, h->version);\n'),
      ('        if (!complete || crc32((const uint8_t *)words, m.spirv_size) != m.spirv_crc32 || words[0] != magic) {\n',
       '        // version 5: GLSL text, its last byte the NUL\n'
       '        const bool code_ok = pack->module_format == SHADER_PACK_MODULE_FORMAT_GLSL\n'
       '                                 ? m.spirv_size != 0 && ((const char *)words)[m.spirv_size - 1] == \'\\0\'\n'
       '                                 : words[0] == magic;\n'
       '        if (!complete || crc32((const uint8_t *)words, m.spirv_size) != m.spirv_crc32 || !code_ok) {\n'),
      ('    return pack != 0 && (pack->version == SHADER_PACK_VERSION_XENOS || pack->version == SHADER_PACK_VERSION_XENOS_DXIL);\n',
       '    return pack != 0 && (pack->version == SHADER_PACK_VERSION_XENOS || pack->version == SHADER_PACK_VERSION_XENOS_DXIL ||\n'
       '                         pack->version == SHADER_PACK_VERSION_XENOS_GLSL);\n'),
      ('uint32_t shader_pack_module_format(const s_shader_pack *pack) { return pack != 0 ? pack->module_format : 0u; }\n',
       'uint32_t shader_pack_module_format(const s_shader_pack *pack) { return pack != 0 ? pack->module_format : 0u; }\n\n'
       'int shader_pack_glsl_module(const s_shader_pack *pack, uint32_t module_index,\n'
       '                            const s_shader_pack_file_glsl_module **out_record,\n'
       '                            const s_shader_pack_file_glsl_unit **out_units)\n{\n'
       '    if (pack == 0 || pack->glsl_modules == 0 || module_index >= pack->header->module_count)\n        return 0;\n'
       '    const s_shader_pack_file_glsl_module *record = pack->glsl_modules + module_index;\n'
       '    if (out_record != 0)\n        *out_record = record;\n'
       '    if (out_units != 0)\n        *out_units = pack->glsl_units + record->first_unit;\n'
       '    return 1;\n}\n\n'
       'void shader_pack_module_release(s_shader_pack *pack, uint32_t module_index)\n{\n'
       '    if (pack == 0 || module_index >= pack->header->module_count)\n        return;\n'
       '    free(pack->module_code[module_index]);\n'
       '    pack->module_code[module_index] = NULL;\n}\n\n'
       'extern "C" void *shader_pack_module_inflate(const s_shader_pack *pack, uint32_t module_index,\n'
       '                                            size_t *out_size_bytes)\n{\n'
       '    if (pack == 0 || module_index >= pack->header->module_count)\n        return NULL;\n'
       '    const s_shader_pack_file_module &m = pack->modules[module_index];\n'
       '    void *buf = malloc(m.spirv_size);\n'
       '    if (buf == NULL)\n        return NULL;\n'
       '    z_stream stream;\n    memset(&stream, 0, sizeof(stream));\n'
       '    stream.zalloc = zlib_alloc;\n    stream.zfree = zlib_free;\n'
       '    if (z_inflateInit2_(&stream, MAX_WBITS, ZLIB_VERSION, (int)sizeof(stream)) != Z_OK) {\n'
       '        free(buf);\n        return NULL;\n    }\n'
       '    stream.next_in = (Bytef *)(pack->blob + m.blob_offset);\n'
       '    stream.avail_in = m.compressed_size;\n'
       '    stream.next_out = (Bytef *)buf;\n'
       '    stream.avail_out = m.spirv_size;\n'
       '    int rc = Z_OK;\n'
       '    for (int guard = 0; rc == Z_OK && guard < 64; ++guard)\n        rc = z_inflate(&stream, Z_FINISH);\n'
       '    const bool complete = rc == Z_STREAM_END && stream.total_out == m.spirv_size && stream.avail_out == 0;\n'
       '    z_inflateEnd(&stream);\n'
       '    if (!complete || crc32((const uint8_t *)buf, m.spirv_size) != m.spirv_crc32) {\n'
       '        free(buf);\n        return NULL;\n    }\n'
       '    if (out_size_bytes != NULL)\n        *out_size_bytes = m.spirv_size;\n'
       '    return buf;\n}\n'))

patch('port/sdk/d3d/vulkan_device.cpp',
      ('#include "vulkan_device.h"\n', '#include "vulkan_device.h"\n#if defined(__aarch64__)\n#include <arm_neon.h>\n#endif\n'),
      # mesh_cull.h's boxes over memory the pager rewrites are made again
      ('void PORT_MS_ABI port_vk_memory_streamed(const void *base, uint32_t size)\n{\n    if (record_remote()) {\n'
       '        resource_touch_changed();\n        record_drop_export_hints();\n'
       '        return record_dispatch([=] {\n            port_vk_memory_streamed(base, size);\n',
       'extern "C" void PORT_MS_ABI port_mesh_memory_streamed(const void *base, uint32_t size); // (null_device.cpp)\n'
       'static void memory_streamed(const void *base, uint32_t size);\n'
       'void PORT_MS_ABI port_vk_memory_streamed(const void *base, uint32_t size)\n{\n'
       '    if (base != 0 && size != 0)\n        port_mesh_memory_streamed(base, size);\n    memory_streamed(base, size);\n}\n'
       'static void memory_streamed(const void *base, uint32_t size)\n{\n    if (record_remote()) {\n'
       '        resource_touch_changed();\n        record_drop_export_hints();\n'
       '        return record_dispatch([=] {\n            memory_streamed(base, size);\n'),
      # HALO3_TRACE_FRAME: the material's own registers too (c96..c107: diffuse/specular coefficients, tints, fresnel)
      ('            for (uint32_t c = 4; c <= 15; c += 4) {\n',
       '            for (uint32_t c = 4; c <= 107; c = c == 12 ? 96 : c + 4) {\n'),
      # The recording worker (HALO3_VK_THREAD: the game's render thread publishes packets, a worker runs the frontend
      # and the backend) for the GLES backend too, opt-in with HALO3_VK_THREAD=1: the worker becomes the GL thread
      # (it begins the frames), so the Mali driver's work leaves the game's render thread.
      ('    const char *setting = getenv("HALO3_VK_THREAD");\n'
       '    if (!g_vk || (setting && strcmp(setting, "0") == 0)) return;\n',
       '    const char *setting = getenv("HALO3_VK_THREAD");\n'
       '    if (setting && strcmp(setting, "0") == 0) return;\n'
       '    if (!g_vk && !(setting && strcmp(setting, "1") == 0)) return; // (GLES: opt-in, the H700 port)\n'),
      ('    const uint32_t *offsets = cached.offsets;\n'
       '    const gpu_bind_group cset = g_xe_constant_set[g_vk ? gpu_fp_frame_index(g_vk) : gpu_frame_index(g_gpu)];\n',
       '    const uint32_t *offsets = cached.offsets;\n'
       '#if defined(__linux__)\n'
       '    if (!g_vk) {\n'
       '        // each block\'s source pairs with its ring address (a block the pipeline does not read: none); a memexport\n'
       '        // draw\'s XeSystem is a local copy, read from the ring\n'
       '        const uint8_t *ring = g_rings[gpu_frame_index(g_gpu)].mapped;\n'
       '        g_gles_block_ring[0] = rows[k_xe_block_system].chunk_mask && !has_memexport\n'
       '                                   ? ring + offsets[k_xe_block_system] : nullptr;\n'
       '        g_gles_block_cpu[0] = sys;\n'
       '        g_gles_block_ring[1] = rows[k_xe_block_vertex_fetch].chunk_mask ? ring + offsets[k_xe_block_vertex_fetch]\n'
       '                                                                         : nullptr;\n'
       '        g_gles_block_cpu[1] = vertex_fetch ? vertex_fetch : &zero_fetch;\n'
       '        g_gles_vf_gen = vertex_fetch ? vf_gen : 0u;\n'
       '    }\n'
       '#endif\n'
       '    const gpu_bind_group cset = g_xe_constant_set[g_vk ? gpu_fp_frame_index(g_vk) : gpu_frame_index(g_gpu)];\n'),
      ('    using t_i16 = int16_t __attribute__((vector_size(16)));\n    using t_i8 = char __attribute__((vector_size(16)));\n'
       '    uint64_t mask = 0;\n    for (unsigned i = 0; i < 64; i += 16) {\n',
       '#if defined(__aarch64__)\n'
       '    // The same bit order as the SSE packs below: narrow each 16 chunks\' masks to bytes, weight them 1..128, and\n'
       '    // add pairwise until each byte holds eight chunks.\n'
       '    static const uint8_t k_weights[16] = {1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};\n'
       '    const uint8x16_t weights = vld1q_u8(k_weights);\n'
       '    uint8x16_t bytes[4];\n'
       '    for (unsigned g = 0; g < 4; ++g) {\n'
       '        const uint16x8_t lo = vuzp1q_u16(vreinterpretq_u16_u32((uint32x4_t)changed(16 * g)),\n'
       '                                         vreinterpretq_u16_u32((uint32x4_t)changed(16 * g + 4)));\n'
       '        const uint16x8_t hi = vuzp1q_u16(vreinterpretq_u16_u32((uint32x4_t)changed(16 * g + 8)),\n'
       '                                         vreinterpretq_u16_u32((uint32x4_t)changed(16 * g + 12)));\n'
       '        bytes[g] = vandq_u8(vuzp1q_u8(vreinterpretq_u8_u16(lo), vreinterpretq_u8_u16(hi)), weights);\n'
       '    }\n'
       '    const uint8x16_t sums = vpaddq_u8(vpaddq_u8(bytes[0], bytes[1]), vpaddq_u8(bytes[2], bytes[3]));\n'
       '    return vgetq_lane_u64(vreinterpretq_u64_u8(vpaddq_u8(sums, sums)), 0);\n'
       '#else\n'
       '    using t_i16 = int16_t __attribute__((vector_size(16)));\n    using t_i8 = char __attribute__((vector_size(16)));\n'
       '    uint64_t mask = 0;\n    for (unsigned i = 0; i < 64; i += 16) {\n'),
      ('        mask |= uint64_t(uint32_t(__builtin_ia32_pmovmskb128(bytes))) << i;\n    }\n    return mask;\n',
       '        mask |= uint64_t(uint32_t(__builtin_ia32_pmovmskb128(bytes))) << i;\n    }\n    return mask;\n#endif\n'),
      ('         : format == SHADER_PACK_MODULE_FORMAT_SPIRV ? "SPIR-V" : "unknown";\n',
       '         : format == SHADER_PACK_MODULE_FORMAT_SPIRV ? "SPIR-V"\n'
       '         : format == SHADER_PACK_MODULE_FORMAT_GLSL ? "GLSL ES" : "unknown";\n'),
      # Each frame slot's upload ring: HALO3_RING_MB (8-256; default 64). The handhelds' 1 GB is the GPU's memory too:
      # two 64 MB rings were a fifth of what the GLES renderer had.
      ('const uint32_t k_ring_size = 64u << 20;\n',
       'uint32_t k_ring_size = 64u << 20; // HALO3_RING_MB (the H700 port), set before the rings are made\n'),
      ('    for (uint32_t i = 0; i < g_gpu->caps.frames_in_flight; i++) {\n'
       '        const uint32_t usage = k_gpu_buffer_vertex | k_gpu_buffer_index | k_gpu_buffer_uniform | k_gpu_buffer_storage;\n',
       '    if (const char *ring_mb = getenv("HALO3_RING_MB")) {\n'
       '        const unsigned long mb = strtoul(ring_mb, 0, 10);\n'
       '        if (mb >= 8 && mb <= 256)\n            k_ring_size = (uint32_t)mb << 20;\n    }\n'
       '    for (uint32_t i = 0; i < g_gpu->caps.frames_in_flight; i++) {\n'
       '        const uint32_t usage = k_gpu_buffer_vertex | k_gpu_buffer_index | k_gpu_buffer_uniform | k_gpu_buffer_storage;\n'),
      ('    if (!g_frame_open || g_rings[gpu_frame_index(g_gpu)].cursor <= k_ring_size - k_ring_headroom ||\n',
       '    const uint32_t headroom = k_ring_size >= 4u * k_ring_headroom ? k_ring_headroom : k_ring_size / 4u;\n'
       '    if (!g_frame_open || g_rings[gpu_frame_index(g_gpu)].cursor <= k_ring_size - headroom ||\n'),
      # HALO3_READBACK_LAG=1: a CPU read of resolved memory (port_vk_texture_lock) that would wait for the last frame
      # takes the readback before it, whose frame is done. The exposure reads its 1x1 luminance every frame
      # (c_camera_fx_settings), so waiting for the frame that resolved it put a whole CPU / GPU serialization in
      # every frame: the handheld's render thread recorded while the GPU idled and the other way round (frame time
      # = recording + GPU). The exposure then follows the scene one frame later (it adapts by at most 5% a frame).
      ('    uint32_t readback_level, readback_layer, readback_x, readback_y, readback_w, readback_h;\n',
       '    uint32_t readback_level, readback_layer, readback_x, readback_y, readback_w, readback_h;\n'
       '    // HALO3_READBACK_LAG (the H700 port): the readback before the last, in its own buffer\n'
       '    s_gpu_buffer *readback_older;\n'
       '    uint32_t readback_older_size, readback_older_serial;\n'
       '    uint32_t readback_older_level, readback_older_layer, readback_older_x, readback_older_y, readback_older_w,\n'
       '        readback_older_h;\n'),
      ('// A resolve into memory the CPU reads (s_texture_entry::cpu_read): the rectangle also goes into the entry',
       'static bool readback_lag()\n{\n    static int on = -1;\n    if (on < 0) {\n'
       '        const char *v = getenv("HALO3_READBACK_LAG");\n        on = v != 0 && v[0] == \'1\';\n    }\n'
       '    return on != 0;\n}\n\n'
       '// A resolve into memory the CPU reads (s_texture_entry::cpu_read): the rectangle also goes into the entry'),
      ('    const uint32_t size = w * h * bytes;\n',
       '    const uint32_t size = w * h * bytes;\n'

       '    if (readback_lag() && entry->readback_serial != 0 && entry->readback_serial != g_frame_serial) {\n'
       '        // the last readback becomes the older one (its buffer stays as it is); the new copy takes the older buffer\n'
       '        s_gpu_buffer *const buffer = entry->readback_older;\n'
       '        const uint32_t buffer_size = entry->readback_older_size;\n'
       '        entry->readback_older = entry->readback;\n'
       '        entry->readback_older_size = entry->readback_size;\n'
       '        entry->readback_older_serial = entry->readback_serial;\n'
       '        entry->readback_older_level = entry->readback_level;\n'
       '        entry->readback_older_layer = entry->readback_layer;\n'
       '        entry->readback_older_x = entry->readback_x;\n'
       '        entry->readback_older_y = entry->readback_y;\n'
       '        entry->readback_older_w = entry->readback_w;\n'
       '        entry->readback_older_h = entry->readback_h;\n'
       '        entry->readback = buffer;\n'
       '        entry->readback_size = buffer_size;\n'
       '    }\n'),
      ('    if (entry->readback_serial + g_gpu->caps.frames_in_flight > g_frame_serial &&\n'
       '        gpu_frame_wait(g_gpu, entry->readback_slot) != k_gpu_ok)\n',
       '    if (readback_lag() && entry->readback_serial + g_gpu->caps.frames_in_flight > g_frame_serial &&\n'
       '        entry->readback_older != 0 && entry->readback_older_serial + g_gpu->caps.frames_in_flight <= g_frame_serial &&\n'
       '        entry->readback_older_level == level && entry->readback_older_layer == layer) {\n'
       '        // the older readback: its frame is done (its slot was begun again); the last one is still on the GPU\n'
       '        s_texture_entry older = *entry;\n'
       '        older.readback = entry->readback_older;\n'
       '        older.readback_level = entry->readback_older_level;\n'
       '        older.readback_layer = entry->readback_older_layer;\n'
       '        older.readback_x = entry->readback_older_x;\n'
       '        older.readback_y = entry->readback_older_y;\n'
       '        older.readback_w = entry->readback_older_w;\n'
       '        older.readback_h = entry->readback_older_h;\n'
       '        write_back(&older, source);\n'
       '        return;\n'
       '    }\n'
       '    if (entry->readback_serial + g_gpu->caps.frames_in_flight > g_frame_serial &&\n'
       '        gpu_frame_wait(g_gpu, entry->readback_slot) != k_gpu_ok)\n'),
      ('        if (entry->readback != 0)\n            gpu_buffer_destroy(g_gpu, entry->readback);\n',
       '        if (entry->readback != 0)\n            gpu_buffer_destroy(g_gpu, entry->readback);\n'
       '        if (entry->readback_older != 0)\n            gpu_buffer_destroy(g_gpu, entry->readback_older);\n'),
      ('        entry->readback = 0;\n',
       '        entry->readback = 0;\n        entry->readback_older = 0;\n        entry->readback_older_size = 0;\n'
       '        entry->readback_older_serial = 0;\n'),
      ('        if (g_textures.items[i].readback != 0)\n            gpu_buffer_destroy(g_gpu, g_textures.items[i].readback);\n',
       '        if (g_textures.items[i].readback != 0)\n            gpu_buffer_destroy(g_gpu, g_textures.items[i].readback);\n'
       '        if (g_textures.items[i].readback_older != 0)\n'
       '            gpu_buffer_destroy(g_gpu, g_textures.items[i].readback_older);\n'),
      # HALO3_LOGICAL_EXCHANGE=1: two color views of one logical target with the same storage (format, size, scale)
      # take turns with one image instead of copying it: the view being synced takes the owner's image and the owner
      # keeps the synced view's (stale: its content 0, so binding it again exchanges them back). Halo 3's scene target
      # (the albedo pass's surface and the lighting's) was copied twice a frame at full size.
      ('void logical_sync(s_target_entry *entry)\n{\n',
       'static bool logical_exchange()\n{\n    static int on = -1;\n    if (on < 0) {\n'
       '        const char *v = getenv("HALO3_LOGICAL_EXCHANGE");\n        on = v != 0 && v[0] == \'1\';\n    }\n'
       '    return on != 0;\n}\n\n'
       'void logical_sync(s_target_entry *entry)\n{\n'),
      # HALO3_GAMMA_SRGB=1: gamma targets (8_8_8_8_GAMMA) stored as 8-bit sRGB instead of 16-bit linear (xenia's
      # gamma_render_target_as_srgb): the GPU still blends in linear, encodes on write and decodes on sampling, so the
      # image holds linear light as before, at the console's 8 bits (sRGB's curve for PWL's); half the bytes of the
      # scene target's passes and copies.
      ('uint32_t target_host_format(uint32_t d3d_format, uint32_t depth)\n{\n',
       'static bool gamma_srgb()\n{\n    static int on = -1;\n    if (on < 0) {\n'
       '        const char *v = getenv("HALO3_GAMMA_SRGB");\n        on = v != 0 && v[0] == \'1\';\n    }\n'
       '    return on != 0;\n}\n\n'
       'static bool hw_srgb_tex()\n{\n    static int on = -1;\n    if (on < 0) {\n'
       '        const char *v = getenv("HALO3_HW_SRGB_TEX");\n        on = v != 0 && v[0] == \'1\';\n    }\n'
       '    return on != 0;\n}\n\n'
       'static bool hw_srgb_tex_log()\n{\n    static int on = -1;\n    if (on < 0) {\n'
       '        const char *v = getenv("HALO3_HW_SRGB_TEX_LOG");\n        on = v != 0 && v[0] == \'1\';\n    }\n'
       '    return on != 0;\n}\n\n'
       'uint32_t target_host_format(uint32_t d3d_format, uint32_t depth)\n{\n'),
      ('    if (format_is_gamma(d3d_format))\n        return k_gpu_format_r16g16b16a16_unorm;\n',
       '    if (format_is_gamma(d3d_format))\n'
       '        return gamma_srgb() ? k_gpu_format_r8g8b8a8_srgb : k_gpu_format_r16g16b16a16_unorm;\n'),
      # HALO3_HW_SRGB_TEX=1: keep GPUSIGN_GAMMA textures linearized on upload (hardware *_SRGB for BC1-3, CPU PWL->16-bit
      # for 8-bit/packed formats) and clear derived[n][0] via out_skip_gamma so shaders skip software PWL degamma.
      ('    uint32_t linear_storage;\n    uint32_t resolve_serial;\n',
       '    uint32_t linear_storage;\n    uint32_t hw_linear;\n    uint32_t resolve_serial;\n'),
      ('        if (!g_texture_recheck || g_presented - entry->source_checked < 30u)\n'
       '            return view_of(entry->image);\n'
       '        entry->source_checked = g_presented;\n'
       '        if (texture_source_hash(texture) == entry->source_hash)\n'
       '            return view_of(entry->image);\n',
       '        if (!g_texture_recheck || g_presented - entry->source_checked < 30u) {\n'
       '            if (out_skip_gamma != 0 && entry->hw_linear != 0)\n'
       '                *out_skip_gamma = true;\n'
       '            return view_of(entry->image);\n'
       '        }\n'
       '        entry->source_checked = g_presented;\n'
       '        if (texture_source_hash(texture) == entry->source_hash) {\n'
       '            if (out_skip_gamma != 0 && entry->hw_linear != 0)\n'
       '                *out_skip_gamma = true;\n'
       '            return view_of(entry->image);\n'
       '        }\n'),
      ('    entry->source_hash = g_texture_recheck ? texture_source_hash(texture) : 0;\n'
       '    entry->source_checked = g_presented;\n',
       '    entry->source_hash = g_texture_recheck ? texture_source_hash(texture) : 0;\n'
       '    entry->source_checked = g_presented;\n'
       '    entry->hw_linear = 0;\n'),
      ('    if (g_xenos)\n'
       '        for (uint32_t c = 0; c < 4; c++)\n'
       '            if (xenos_d3dformat_sign(convert_desc.d3d_format, c) == 3u)\n'
       '                convert_desc.d3d_format &= ~(3u << (9u + 2u * c));\n',
       '    bool hw_linear = false;\n'
       '    if (g_xenos) {\n'
       '        if (hw_srgb_tex()) {\n'
       '            s_pc_texture_info probe_info;\n'
       '            if (xenos_texture_get_pc_info(&convert_desc, &probe_info) && probe_info.gamma_channels != 0 &&\n'
       '                (probe_info.gamma_channels & ~probe_info.gamma_mask) == 0 &&\n'
       '                gpu_format_of_pc(probe_info.pc_format) != k_gpu_format_undefined)\n'
       '                hw_linear = true;\n'
       '        }\n'
       '        if (!hw_linear)\n'
       '            for (uint32_t c = 0; c < 4; c++)\n'
       '                if (xenos_d3dformat_sign(convert_desc.d3d_format, c) == 3u)\n'
       '                    convert_desc.d3d_format &= ~(3u << (9u + 2u * c));\n'
       '    }\n'),
      ('    texture_scratch_release(pixels, pixel_bytes);\n'
       '    return view_of(entry->image);\n',
       '    if (hw_linear && entry->image != 0) {\n'
       '        entry->hw_linear = 1;\n'
       '        if (out_skip_gamma != 0)\n'
       '            *out_skip_gamma = true;\n'
       '        if (hw_srgb_tex_log()) {\n'
       '            char msg[160];\n'
       '            snprintf(msg, sizeof(msg), "hw_srgb upload: d3d=%08x pc=%u gpu=%s %ux%ux%u lvls=%u bytes=%u",\n'
       '                     desc.d3d_format, info.pc_format, gpu_format_name(image_desc.format), image_desc.width,\n'
       '                     image_desc.height, image_desc.depth, levels, info.total_size);\n'
       '            report(desc.d3d_format ^ (image_desc.format << 8) ^ 0x73726762u, msg);\n'
       '        }\n'
       '    }\n'
       '    texture_scratch_release(pixels, pixel_bytes);\n'
       '    return view_of(entry->image);\n'),
      ('    uint8_t array_view_valid;\n    uint8_t skip_gamma;\n',
       '    uint8_t array_view_valid;\n    uint8_t skip_gamma;\n    uint8_t array_skip_gamma;\n'),
      ('            sc.array_view_valid = 0;\n            sc.skip_gamma = 0;\n',
       '            sc.array_view_valid = 0;\n            sc.skip_gamma = 0;\n            sc.array_skip_gamma = 0;\n'),
      ('                s_gpu_image *owner = 0;\n'
       '                sc.array_view = texture_view_resolved(&slot.texture, k_shader_pack_image_2d_array, resolved, 0, 0,\n'
       '                                                      token ? &owner : 0);\n'
       '                if (token)\n'
       '                    sc.array_view_token = xe_view_token(owner, sc.array_view, binding);\n'
       '                if (sc.array_view != GPU_NULL_HANDLE)\n'
       '                    sc.array_view_valid = 1;\n'
       '            }\n'
       '            if (!sc.array_view_valid)\n',
       '                bool array_skip_gamma = false;\n'
       '                s_gpu_image *owner = 0;\n'
       '                sc.array_view = texture_view_resolved(&slot.texture, k_shader_pack_image_2d_array, resolved,\n'
       '                                                      &array_skip_gamma, 0, token ? &owner : 0);\n'
       '                if (token)\n'
       '                    sc.array_view_token = xe_view_token(owner, sc.array_view, binding);\n'
       '                if (sc.array_view != GPU_NULL_HANDLE) {\n'
       '                    sc.array_view_valid = 1;\n'
       '                    sc.array_skip_gamma = array_skip_gamma ? 1u : 0u;\n'
       '                }\n'
       '            }\n'
       '            if (sc.array_skip_gamma != 0)\n'
       '                linear_gamma_mask |= 1u << fetch;\n'
       '            if (!sc.array_view_valid)\n'),
      ('        xe_fetch_derive(shadow.data.constants[n], shadow.data.derived[n]);\n'
       '        if (linear_gamma_mask & (1u << n))\n'
       '            shadow.data.derived[n][0] = 0;\n',
       '        xe_fetch_derive(shadow.data.constants[n], shadow.data.derived[n]);\n'
       '        if (linear_gamma_mask & (1u << n))\n'
       '            shadow.data.derived[n][0] = 0;\n'
       '        else if (hw_srgb_tex() && hw_srgb_tex_log() && shadow.data.derived[n][0] != 0 && draw != 0 &&\n'
       '                 n < PORT_VK_SAMPLER_COUNT && draw->samplers[n].bound) {\n'
       '            const uint32_t fmt = draw->samplers[n].texture.source.desc.d3d_format;\n'
       '            char msg[160];\n'
       '            snprintf(msg, sizeof(msg), "hw_srgb STILL derived[%u]=%x d3d=%08x %ux%u",\n'
       '                     n, shadow.data.derived[n][0], fmt, draw->samplers[n].texture.source.desc.width,\n'
       '                     draw->samplers[n].texture.source.desc.height);\n'
       '            report(fmt ^ (n << 24) ^ 0x64656761u, msg);\n'
       '        }\n'),
      # HALO3_PWL_SHARE=1: a gamma 8_8_8_8 surface whose logical target also has a linear 8_8_8_8 view (Halo 3's
      # bloom source: the lighting writes it through the linear view, the transparents blend through the gamma view)
      # takes the linear view's format and holds the PWL codes, as the console's memory does: its draws encode their
      # output (the GLES backend's XE_PWL_ENCODE, keyed by state.pwl_encode_mask) and blend in code space (not the
      # console's linear blend: an approximation on the bloom source). The two views then share one image
      # (HALO3_LOGICAL_EXCHANGE) instead of a PWL decode pass and an encode pass a frame. Clears are not encoded
      # (exact for 0 and 1, the colours Halo 3 clears it to).
      ('    float pending_clear_depth;\n    uint32_t pending_clear_stencil;\n};\n',
       '    float pending_clear_depth;\n    uint32_t pending_clear_stencil;\n'
       '    uint32_t pwl_codes; // HALO3_PWL_SHARE: a gamma view whose image holds PWL codes in the linear view\'s format\n'
       '    uint32_t bloom_ho_frame;\n'
       '    uint8_t bloom_ho_seq;\n};\n'),
      ('s_target_entry *target_for(const s_port_vk_surface *surface)\n{\n',
       'static bool pwl_share()\n{\n    static int on = -1;\n    if (on < 0) {\n'
       '        const char *v = getenv("HALO3_PWL_SHARE");\n        on = v != 0 && v[0] == \'1\';\n    }\n'
       '    return on != 0;\n}\n\n'
       '// HALO3_PWL_SHARE: the format a gamma 8_8_8_8 surface takes as a code view (its logical target\'s linear 8_8_8_8\n'
       '// view\'s), or 0.\n'
       'uint32_t pwl_codes_host_format(const s_port_vk_surface *surface)\n{\n'
       '    if (!pwl_share() || surface->depth || !format_is_gamma(surface->d3d_format) || surface->logical_target == 0 ||\n'
       '        surface->logical_target == 0xffffffffu)\n        return 0;\n'
       '    for (uint32_t i = 0; i < g_targets.count; i++) {\n'
       '        const s_target_entry &t = g_targets.items[i];\n'
       '        if (t.key != surface->key && !t.back_buffer && !t.depth && t.image != 0 &&\n'
       '            t.logical_target == surface->logical_target && texel_layout(t.d3d_format) == k_xenos_format_8_8_8_8 &&\n'
       '            !format_is_gamma(t.d3d_format) && t.width == surface->width && t.height == surface->height &&\n'
       '            t.msaa == surface->msaa_samples)\n'
       '            return t.host_format;\n'
       '    }\n    return 0;\n}\n\n'
       's_target_entry *target_for(const s_port_vk_surface *surface)\n{\n'),
      ('    const uint32_t host_format = target_host_format(surface->d3d_format, surface->depth);\n'
       '    if (entry != 0 && entry->color_exp_bias != surface->color_exp_bias) {\n',
       '    const uint32_t pwl_codes_format = pwl_codes_host_format(surface);\n'
       '    const uint32_t host_format =\n'
       '        pwl_codes_format != 0 ? pwl_codes_format : target_host_format(surface->d3d_format, surface->depth);\n'
       '    if (entry != 0 && entry->color_exp_bias != surface->color_exp_bias) {\n'),
      ('    entry->host_format = host_format;\n    entry->depth = surface->depth;\n',
       '    entry->host_format = host_format;\n    entry->pwl_codes = pwl_codes_format != 0 ? 1u : 0u;\n'
       '    entry->depth = surface->depth;\n'),
      # (the mask goes in fragcoord_offset[1]: always 0 for the translated shaders, keyed with the pipeline, and the
      # pipeline key's persisted wire layout keeps its size)
      ('    state->fragcoord_offset[0] = alpha_test ? 1 : 0;\n    state->fragcoord_offset[1] = 0;\n',
       '    state->fragcoord_offset[0] = alpha_test ? 1 : 0;\n    state->fragcoord_offset[1] = 0;\n'
       '    for (uint32_t i = 0; i < GPU_MAX_COLOR_ATTACHMENTS; i++) // HALO3_PWL_SHARE: the outputs written as PWL codes\n'
       '        if (state->color_formats[i] != k_gpu_format_undefined && g_bound_color[i] != 0 && g_bound_color[i]->pwl_codes)\n'
       '            state->fragcoord_offset[1] |= (int32_t)(1u << i);\n'),
      ('                entry->linear_storage = !depth && resolve_keeps_gamma_codes(source->d3d_format, desc.d3d_format) ? 1u : 0u;\n',
       '                entry->linear_storage =\n'
       '                    !depth && !source->pwl_codes && resolve_keeps_gamma_codes(source->d3d_format, desc.d3d_format) ? 1u : 0u;\n'),
      ('    materialize_pending_7e3_for_owner(depth_target);\n    logical_sync(depth_target);\n',
       '    materialize_pending_7e3_for_owner(depth_target);\n    logical_sync(depth_target);\n'
       '    gather_colors(); // a sync can give a target another image (HALO3_LOGICAL_EXCHANGE)\n'),
      ('    if (owner->host_format == entry->host_format) {\n'
       '        gpu_cmd_copy_image(g_gpu, from, 0, 0, owner->width * os, owner->height * os,\n',
       '    if (owner->host_format == entry->host_format && logical_exchange() && !owner->depth && os == es &&\n'
       '        owner->msaa == entry->msaa && owner->host_width == entry->host_width &&\n'
       '        owner->host_height == entry->host_height && !owner->back_buffer && !entry->back_buffer &&\n'
       '        owner->snapshot_texture == 0 && from == owner->image) {\n'
       '        if (entry->snapshot_texture != 0)\n'
       '            unlink_color_snapshot(entry);\n'
       '        materialize_pending_7e3_for_owner(owner);\n'
       '        s_gpu_image *spare = entry->image;\n'
       '        entry->image = owner->image;\n'
       '        owner->image = spare;\n'
       '        owner->content = 0;\n'
       '        map_set(&g_logical_owner, logical_key(entry->logical_target), (uint32_t)(entry - g_targets.items) + 1u);\n'
       '        if (tracing()) {\n'
       '            char text[160];\n'
       '            snprintf(text, sizeof(text), "trace logical exchange: target %u (format %x) takes target %u\'s image (format %x)\\n",\n'
       '                     (uint32_t)(entry - g_targets.items), entry->d3d_format, (uint32_t)(owner - g_targets.items),\n'
       '                     owner->d3d_format);\n'
       '            port_write_error(text);\n'
       '        }\n'
       '    } else if (owner->host_format == entry->host_format) {\n'
       '        gpu_cmd_copy_image(g_gpu, from, 0, 0, owner->width * os, owner->height * os,\n'),
      # Stage 32/33: HALO3_GLSL_ROWS=1 (live UBO row scanning for GLSL pack v5, Pass-2 handheld minimal rows & texture
      # filtering, skipping XeVertexFetch ring copy under VERTEX_SPEC+FAST_BINDS), and HALO3_VK_CPU_PROFILE=1.
      ('void color_snapshot_sampleable(s_gpu_image *image)\n{\n'
       '    gpu_fp_color_snapshot_sampleable(g_vk, image);\n}\n',
       'static int glsl_rows_mode()\n{\n    static int mode = -1;\n    if (mode < 0) {\n'
       '        const char *v = getenv("HALO3_GLSL_ROWS");\n        mode = v != 0 ? atoi(v) : 0;\n    }\n'
       '    return mode;\n}\n\n'
       'static bool glsl_rows_enabled() { return glsl_rows_mode() > 0; }\n\n'
       'static bool glsl_no_trans_lights()\n{\n    static int on = -1;\n    if (on < 0) {\n'
       '        const char *v = getenv("HALO3_GLES_NO_TRANS_LIGHTS");\n        on = v != 0 && v[0] == \'1\';\n    }\n'
       '    return on != 0;\n}\n\n'
       '// HALO3_GLES_HANDHELD_LIGHTING (which draws handheld_main lights and what they read: the backend\'s\n'
       '// gles_handheld_live_rows)\n'
       'static int glsl_handheld_lighting()\n{\n    static int mode = -1;\n    if (mode < 0) {\n'
       '        const char *v = getenv("HALO3_GLES_HANDHELD_LIGHTING");\n'
       '        mode = v != 0 ? atoi(v) : 0;\n'
       '    }\n'
       '    return mode;\n}\n\n'
       'static bool glsl_fast_vspec()\n{\n    static int on = -1;\n    if (on < 0) {\n'
       '        const char *vs = getenv("HALO3_GLES_VERTEX_SPEC");\n'
       '        const char *fb = getenv("HALO3_GLES_FAST_BINDS");\n'
       '        on = (vs != 0 && vs[0] == \'1\') && (fb != 0 && fb[0] == \'1\');\n'
       '    }\n'
       '    return on != 0;\n}\n\n'
       'static bool vk_cpu_profile()\n{\n    static int on = -1;\n    if (on < 0) {\n'
       '        const char *v = getenv("HALO3_VK_CPU_PROFILE");\n        on = v != 0 && v[0] == \'1\';\n    }\n'
       '    return on != 0;\n}\n\n'
       'static int gles_bloom_handoff()\n{\n    static int mode = -1;\n    if (mode < 0) {\n'
       '        const char *v = getenv("HALO3_GLES_BLOOM_HANDOFF");\n        mode = v != 0 ? atoi(v) : 0;\n    }\n'
       '    return mode;\n}\n\n'
       'struct s_vk_cpu_prof {\n'
       '    double tex_ms, vf_ms, idx_ms, pass_ms, pipe_ms, bind_ms, draw_ms, resolve_ms, present_ms;\n'
       '    uint64_t blk_bytes, blk_hits, blk_misses, blk_miss_b[6], draws, resolves, handoffs, restores, tex_resets;\n'
       '    uint32_t frames;\n'
       '} g_vk_cpu_prof;\n\n'
       'extern "C" void *shader_pack_module_inflate(const s_shader_pack *pack, uint32_t module_index,\n'
       '                                            size_t *out_size_bytes);\n\n'
       'void color_snapshot_sampleable(s_gpu_image *image)\n{\n'
       '    if (g_vk)\n'
       '        gpu_fp_color_snapshot_sampleable(g_vk, image);\n}\n'),
      ('    if (!target || !target->snapshot_texture)\n        return;\n'
       '    s_gpu_image *snapshot = g_textures.items[target->snapshot_texture - 1u].image;\n',
       '    if (!target || !target->snapshot_texture)\n        return;\n'
       '    if (vk_cpu_profile()) g_vk_cpu_prof.restores++;\n'
       '    s_gpu_image *snapshot = g_textures.items[target->snapshot_texture - 1u].image;\n'),
      ('static bool handoff_color_snapshot(s_target_entry *source, s_texture_entry *entry, const s_gpu_image_desc &destination)\n{\n'
       '    if (!g_vk || !(destination.usage & k_gpu_image_color_attachment) || source->depth || source->msaa ||\n'
       '        !has_logical_target(source) || !source->content || source->color_exp_bias ||\n'
       '        source->pending_clear_flags || entry->cpu_read || g_present_resolve >= 0 || resolve_dumping() ||\n'
       '        target_host_format(entry->d3d_format, 0) != source->host_format || logical_needs_sync(source))\n'
       '        return false;\n'
       '    const uint32_t texture = uint32_t(entry - g_textures.items) + 1u;\n'
       '    if (source->snapshot_texture && source->snapshot_texture != texture)\n'
       '        return false;\n'
       '    s_gpu_image_desc rt;\n'
       '    gpu_image_get_desc(g_gpu, source->image, &rt);\n'
       '    if (memcmp(&destination, &rt, sizeof(rt)) ||\n'
       '        (!source->snapshot_texture && gpu_fp_image_layout_is_undefined(source->image)))\n'
       '        return false;\n'
       '    materialize_pending_7e3_for_owner(source);\n'
       '    end_pass();\n'
       '    gpu_fp_flush_memexports(g_vk);\n'
       '    if (!source->snapshot_texture) {\n'
       '        return_color_snapshot(entry); // its old target keeps the pixels we\'re about to replace\n'
       '        exchange_resolve_images(source, entry);\n'
       '        source->snapshot_texture = texture;\n'
       '        entry->snapshot_target = uint32_t(source - g_targets.items) + 1u;\n'
       '    }\n'
       '    color_snapshot_sampleable(entry->image);\n'
       '    return true;\n}',
       'static bool handoff_color_snapshot(s_target_entry *source, s_texture_entry *entry, const s_gpu_image_desc &destination)\n{\n'
       '    const int gles_ho = !g_vk ? gles_bloom_handoff() : 0;\n'
       '    bool gles_bloom = (gles_ho == 1 || gles_ho == 2) && source->host_format == k_gpu_format_r16g16b16a16_sfloat &&\n'
       '                      source->width <= 160u && source->height <= 160u;\n'
       '    if (gles_ho == 4 && source->host_format == k_gpu_format_r16g16b16a16_sfloat &&\n'
       '        source->width <= 160u && source->height <= 160u && !entry->cpu_read) {\n'
       '        if (source->bloom_ho_frame != g_frame_serial) {\n'
       '            source->bloom_ho_frame = g_frame_serial;\n'
       '            source->bloom_ho_seq = 0;\n'
       '        }\n'
       '        const uint8_t seq = ++source->bloom_ho_seq;\n'
       '        gles_bloom = (seq == 1u) || (source->width <= 16u ? seq == 3u : seq == 4u);\n'
       '        // HALO3_GLES_BLOOM_EVERY: on a frame without the bloom nothing was drawn into its targets: no swap, the\n'
       '        // textures keep the last drawn images (the exposure\'s 1x1 ones run each frame)\n'
       '        if (gles_bloom_frozen(source->width, source->height))\n'
       '            return true;\n'
       '    }\n'
       '    const bool gles_bsource = gles_ho >= 2 &&\n'
       '                              (source->host_format == k_gpu_format_b8g8r8a8_unorm ||\n'
       '                               source->host_format == k_gpu_format_a2b10g10r10_unorm) &&\n'
       '                              source->width >= 240u && !source->back_buffer;\n'
       '    if (gles_bsource && logical_needs_sync(source) && logical_exchange()) {\n'
       '        if (s_target_entry *o = logical_active_owner(source))\n'
       '            if (o->host_format == source->host_format)\n'
       '                logical_sync(source);\n'
       '    }\n'
       '    const bool gles_ok = gles_bloom || gles_bsource;\n'
       '    const uint32_t expected_fmt =\n'
       '        gles_bsource ? entry->host_format : target_host_format(entry->d3d_format, 0);\n'
       '    if ((!g_vk && !gles_ok) || !(destination.usage & k_gpu_image_color_attachment) || source->depth || source->msaa ||\n'
       '        !has_logical_target(source) || !source->content || source->color_exp_bias ||\n'
       '        source->pending_clear_flags || entry->cpu_read || g_present_resolve >= 0 || resolve_dumping() ||\n'
       '        expected_fmt != source->host_format || logical_needs_sync(source))\n'
       '        return false;\n'
       '    const uint32_t texture = uint32_t(entry - g_textures.items) + 1u;\n'
       '    if (source->snapshot_texture && source->snapshot_texture != texture)\n'
       '        return false;\n'
       '    s_gpu_image_desc rt;\n'
       '    gpu_image_get_desc(g_gpu, source->image, &rt);\n'
       '    if (memcmp(&destination, &rt, sizeof(rt)) ||\n'
       '        (g_vk && !source->snapshot_texture && gpu_fp_image_layout_is_undefined(source->image)))\n'
       '        return false;\n'
       '    materialize_pending_7e3_for_owner(source);\n'
       '    end_pass();\n'
       '    if (g_vk)\n'
       '        gpu_fp_flush_memexports(g_vk);\n'
       '    if (!source->snapshot_texture) {\n'
       '        return_color_snapshot(entry); // its old target keeps the pixels we\'re about to replace\n'
       '        exchange_resolve_images(source, entry);\n'
       '        source->snapshot_texture = texture;\n'
       '        entry->snapshot_target = uint32_t(source - g_targets.items) + 1u;\n'
       '    }\n'
       '    if (vk_cpu_profile()) g_vk_cpu_prof.handoffs++;\n'
       '    color_snapshot_sampleable(entry->image);\n'
       '    return true;\n}'),
      ('    if (g_vk && !surface->depth && !surface->msaa_samples &&\n'
       '        (texel_layout(surface->d3d_format) == k_xenos_format_16_16_16_16_float ||\n',
       '    if ((g_vk || gles_bloom_handoff() > 0) && !surface->depth && !surface->msaa_samples &&\n'
       '        (texel_layout(surface->d3d_format) == k_xenos_format_16_16_16_16_float ||\n'),
      ('                if (g_vk && !depth && !source->back_buffer && !source->msaa && !entry->cpu_read &&\n',
       '                if ((g_vk || gles_bloom_handoff() > 0) && !depth && !source->back_buffer && !source->msaa && !entry->cpu_read &&\n'),
      ('    const uint32_t texture_set_cap = g_vk != 0 ? k_xe_texture_set_cap : 1024u;\n'
       '    if (g_xe_texture_set_epoch != epoch || g_xe_texture_sets.count >= texture_set_cap) {\n',
       '    const uint32_t texture_set_cap = g_vk != 0 ? k_xe_texture_set_cap : 4096u;\n'
       '    if (g_xe_texture_set_epoch != epoch || g_xe_texture_sets.count >= texture_set_cap) {\n'
       '        if (vk_cpu_profile()) g_vk_cpu_prof.tex_resets++;\n'),
      ('    if (!enabled || !g_vk || !t || !t->snapshot_texture || slots != 1 || g_bound_depth ||\n'
       '        (t->logical_target != 32 && t->logical_target != 36 && t->logical_target != 40) ||\n',
       '    if (!enabled || (!g_vk && gles_bloom_handoff() != 1 && gles_bloom_handoff() != 2 && gles_bloom_handoff() != 4) || !t || !t->snapshot_texture || slots != 1 || g_bound_depth ||\n'
       '        (g_vk && t->logical_target != 32 && t->logical_target != 36 && t->logical_target != 40) ||\n'
       '        (!g_vk && (t->width > 160u || t->height > 160u)) ||\n'),
      ('    if (pack != 0x337d2757 && pack != 0x84021b23 && pack != 0x9870c880)\n        return nullptr;\n',
       '    if (pack != 0x337d2757 && pack != 0x84021b23 && pack != 0x9870c880 &&\n'
       '        shader_pack_module_format(g_pack) != SHADER_PACK_MODULE_FORMAT_GLSL)\n        return nullptr;\n'),
      ('    if (g_started <= 0 || !begin_frame())\n        return;\n'
       '    resolve_state_changed(); // what resolved_entry finds changes below (slot_resolved)\n',
       '    if (g_started <= 0 || !begin_frame())\n        return;\n'
       '    struct s_resolve_prof {\n'
       '        long long t0;\n'
       '        s_resolve_prof() : t0(vk_cpu_profile() ? frame_stats_now() : 0) { if (t0) g_vk_cpu_prof.resolves++; }\n'
       '        ~s_resolve_prof() { if (t0) g_vk_cpu_prof.resolve_ms += frame_stats_ms(t0, frame_stats_now()); }\n'
       '    } resolve_prof;\n'
       '    resolve_state_changed(); // what resolved_entry finds changes below (slot_resolved)\n'),
      ('    if (g_started <= 0 || !begin_frame())\n        return;\n'
       '    checkpoint_record(3);\n',
       '    if (g_started <= 0 || !begin_frame())\n        return;\n'
       '    const long long present_prof_t0 = vk_cpu_profile() ? frame_stats_now() : 0;\n'
       '    checkpoint_record(3);\n'),
      ('    if (g_frame_stats_window != 0)\n'
       '        g_frame_stats.submit_ms += frame_stats_ms(submit_start, frame_stats_now());\n',
       '    if (g_frame_stats_window != 0)\n'
       '        g_frame_stats.submit_ms += frame_stats_ms(submit_start, frame_stats_now());\n'
       '    if (present_prof_t0 != 0) {\n'
       '        g_vk_cpu_prof.present_ms += frame_stats_ms(present_prof_t0, frame_stats_now());\n'
       '        if (++g_vk_cpu_prof.frames >= 60u) {\n'
       '            const double f = (double)g_vk_cpu_prof.frames;\n'
       '            char buf[384];\n'
       '            snprintf(buf, sizeof(buf),\n'
       '                     "vk_cpu (%u fr): draws %.0f | tex %.2f vf %.2f idx %.2f pass %.2f pipe %.2f bind %.2f "\n'
       '                     "draw %.2f res %.2f pres %.2f ms | blk %.0f KB (hit %.0f miss %.0f: %.0f/%.0f/%.0f/%.0f/%.0f/%.0f) | ho %.1f rst %.1f tr %llu\\n",\n'
       '                     g_vk_cpu_prof.frames, g_vk_cpu_prof.draws / f, g_vk_cpu_prof.tex_ms / f,\n'
       '                     g_vk_cpu_prof.vf_ms / f, g_vk_cpu_prof.idx_ms / f, g_vk_cpu_prof.pass_ms / f,\n'
       '                     g_vk_cpu_prof.pipe_ms / f, g_vk_cpu_prof.bind_ms / f, g_vk_cpu_prof.draw_ms / f,\n'
       '                     g_vk_cpu_prof.resolve_ms / f, g_vk_cpu_prof.present_ms / f,\n'
       '                     g_vk_cpu_prof.blk_bytes / (1024.0 * f), g_vk_cpu_prof.blk_hits / f,\n'
       '                     g_vk_cpu_prof.blk_misses / f, g_vk_cpu_prof.blk_miss_b[0] / f,\n'
       '                     g_vk_cpu_prof.blk_miss_b[1] / f, g_vk_cpu_prof.blk_miss_b[2] / f,\n'
       '                     g_vk_cpu_prof.blk_miss_b[3] / f, g_vk_cpu_prof.blk_miss_b[4] / f,\n'
       '                     g_vk_cpu_prof.blk_miss_b[5] / f, g_vk_cpu_prof.handoffs / f,\n'
       '                     g_vk_cpu_prof.restores / f, (unsigned long long)g_vk_cpu_prof.tex_resets);\n'
       '            port_write_error(buf);\n'
       '            g_vk_cpu_prof = {};\n'
       '        }\n'
       '    }\n'),
      ('struct s_xe_rows_memo {\n    uint32_t next; // next interned layout with the same hash, index + 1\n'
       '    uint32_t kind, vs, ps, extra;\n',
       'struct s_xe_rows_memo {\n    uint32_t next; // next interned layout with the same hash, index + 1\n'
       '    uint32_t kind, vs, ps, extra;\n'
       '    uint8_t handheld;\n'
       '    uint8_t handheld_fetch_limited;\n'
       '    uint32_t handheld_fetch_mask;\n'),
      ('struct s_xe_module_rows {\n    uint32_t module;                  // pack module index\n'
       '    s_xe_rows rows[k_xe_block_count]; // per binding of set 0 (e_xe_block)\n};\n',
       'struct s_xe_module_rows {\n    uint32_t module;                  // pack module index\n'
       '    s_xe_rows rows[k_xe_block_count]; // per binding of set 0 (e_xe_block)\n'
       '    uint32_t handheld_fetch_mask;     // live PS fetch mask when handheld_fetch_limited != 0\n'
       '    uint8_t handheld_fetch_limited;\n};\n'),
      ('const s_xe_rows *xe_module_rows(uint32_t module)\n{\n'
       '    if (module == SHADER_PACK_NOT_FOUND || shader_pack_module_format(g_pack) != SHADER_PACK_MODULE_FORMAT_SPIRV)\n'
       '        return 0;\n'
       '    uint32_t index;\n'
       '    if (map_find(&g_xe_module_rows_index, module + 1u, &index))\n'
       '        return g_xe_module_rows.items[index].rows;\n'
       '    s_xe_module_rows *entry = g_xe_module_rows.push();\n'
       '    if (entry == 0)\n'
       '        return 0;\n'
       '    entry->module = module;\n'
       '    size_t size = 0;\n'
       '    prewarm_lock(); // the prewarm workers load modules too (gpu_pack_xenos_module)\n'
       '    const uint32_t *code = shader_pack_module_code(g_pack, module, &size);\n'
       '    prewarm_unlock();\n'
       '    xe_scan_module_rows(code, code != 0 ? size / 4u : 0u, entry->rows);\n'
       '    map_set(&g_xe_module_rows_index, module + 1u, g_xe_module_rows.count - 1u);\n'
       '    return entry->rows;\n}\n',
       'static bool xe_glsl_parse_idx(const char *p, const char *end, char close_ch, uint32_t *out)\n{\n'
       '    if (p >= end || *p < \'0\' || *p > \'9\')\n        return false;\n'
       '    uint32_t v = 0;\n'
       '    while (p < end && *p >= \'0\' && *p <= \'9\') {\n'
       '        if (v > 10000u)\n            return false;\n'
       '        v = v * 10u + (uint32_t)(*p++ - \'0\');\n'
       '    }\n'
       '    if (p >= end || *p != close_ch)\n        return false;\n'
       '    *out = v;\n    return true;\n}\n\n'
       'static bool xe_glsl_ident_char(char c)\n{\n'
       '    return (c >= \'a\' && c <= \'z\') || (c >= \'A\' && c <= \'Z\') || (c >= \'0\' && c <= \'9\') || c == \'_\';\n}\n\n'
       'static bool xe_glsl_has_before(const char *code, const char *limit, const char *needle)\n{\n'
       '    const char *at = strstr(code, needle);\n'
       '    return at != 0 && at < limit;\n}\n\n'
       'void xe_scan_glsl_rows(const char *code, size_t size, s_xe_rows rows[k_xe_block_count], bool skip_ps_loops,\n'
       '                       bool fast_vspec)\n{\n'
       '    auto mark_all = [&]() {\n'
       '        for (uint32_t b = 0; b < k_xe_block_count; b++)\n            xe_rows_add(&rows[b], b, 0, ~0u);\n'
       '    };\n'
       '    if (code == 0 || size == 0) {\n        mark_all();\n        return;\n    }\n'
       '    const char *main_at = strstr(code, "\\nvoid main()");\n'
       '    if (main_at == 0) {\n        mark_all();\n        return;\n    }\n'
       '    xe_rows_add(&rows[k_xe_block_system], k_xe_block_system, 0, ~0u);\n'
       '    const bool has_tf10 = xe_glsl_has_before(code, main_at, " xe_tf10_2d_s");\n'
       '    if (has_tf10) {\n'
       '        xe_rows_add(&rows[k_xe_block_float_vs], k_xe_block_float_vs, 4u * 16u, 16u);\n'
       '        xe_rows_add(&rows[k_xe_block_float_vs], k_xe_block_float_vs, 7u * 16u, 16u);\n'
       '        xe_rows_add(&rows[k_xe_block_float_vs], k_xe_block_float_vs, 233u * 16u, 6u * 16u);\n'
       '        xe_rows_add(&rows[k_xe_block_float_ps], k_xe_block_float_ps, 0u, 16u);\n'
       '        xe_rows_add(&rows[k_xe_block_float_ps], k_xe_block_float_ps, 108u * 16u, 16u);\n'
       '        xe_rows_add(&rows[k_xe_block_bool_loop], k_xe_block_bool_loop, 16u, 16u);\n'
       '        xe_rows_add(&rows[k_xe_block_fetch], k_xe_block_fetch, (48u + 10u) * 16u, 16u);\n'
       '    }\n'
       '    // When VERTEX_SPEC+FAST_BINDS is on and a VS uses only hardware attributes (no xe_vertex_buffer_), GPU never\n'
       '    // reads XeVertexFetch UBO (gles_backend.cpp reads g_gles_block_cpu[1] directly via g_gles_vf_gen).\n'
       '    const bool skip_vf = fast_vspec && xe_glsl_has_before(code, main_at, "uniform XeVertexFetch") &&\n'
       '                         !xe_glsl_has_before(code, main_at, "xe_vertex_buffer_") &&\n'
       '                         !xe_glsl_has_before(code, main_at, "XeVertexBuffer");\n'
       '    const char *end = code + size;\n'
       '    if (end > code && end[-1] == \'\\0\')\n        end--;\n'
       '    int dead_depth = 0;\n'
       '    const char *last_xe_i_loop = 0;\n'
       '    for (const char *p = main_at; p < end; p++) {\n'
       '        const char c = *p;\n'
       '        if (dead_depth > 0) {\n'
       '            if (c == \'{\') dead_depth++;\n'
       '            else if (c == \'}\') dead_depth--;\n'
       '            continue;\n'
       '        }\n'
       '        if (skip_ps_loops) {\n'
       '            if (c == \' \' && p + 8 < end && memcmp(p, " = xe_i[", 8) == 0) {\n'
       '                const char *nl = (const char *)memchr(p, \'\\n\', (size_t)(end - p));\n'
       '                const char *lim = nl ? nl : end;\n'
       '                for (const char *q = p + 8; q + 8 <= lim; q++)\n'
       '                    if (memcmp(q, "& 0xFFu;", 8) == 0) { last_xe_i_loop = p; break; }\n'
       '            } else if (c == \'w\' && last_xe_i_loop != 0 && (p - last_xe_i_loop) < 800 &&\n'
       '                       p + 12 < end && memcmp(p, "while (true)", 12) == 0) {\n'
       '                const char *br = (const char *)memchr(p + 12, \'{\', (size_t)((end - (p + 12)) < 32 ? (end - (p + 12)) : 32));\n'
       '                if (br != 0) {\n'
       '                    const size_t look = (size_t)(end - br) < 128 ? (size_t)(end - br) : 128;\n'
       '                    bool has_break = false;\n'
       '                    for (size_t k = 1; k + 13 <= look; k++)\n'
       '                        if (memcmp(br + k, "== 0u) break;", 13) == 0) { has_break = true; break; }\n'
       '                    if (has_break) { dead_depth = 1; p = br; last_xe_i_loop = 0; continue; }\n'
       '                }\n'
       '            }\n'
       '        }\n'
       '        if (c != \'x\' && c != \'X\')\n            continue;\n'
       '        if (p > main_at && xe_glsl_ident_char(p[-1]))\n            continue;\n'
       '        const size_t rem = (size_t)(end - p);\n'
       '        uint32_t idx = 0;\n'
       '        if (c == \'x\') {\n'
       '            if (rem > 8 && memcmp(p, "xe_c_vs[", 8) == 0) {\n'
       '                if (xe_glsl_parse_idx(p + 8, end, \']\', &idx) && idx < 256u)\n'
       '                    xe_rows_add(&rows[k_xe_block_float_vs], k_xe_block_float_vs, idx * 16u, 16u);\n'
       '                else\n'
       '                    xe_rows_add(&rows[k_xe_block_float_vs], k_xe_block_float_vs, 0, ~0u);\n'
       '            } else if (rem > 8 && memcmp(p, "xe_c_ps[", 8) == 0) {\n'
       '                if (xe_glsl_parse_idx(p + 8, end, \']\', &idx) && idx < 256u)\n'
       '                    xe_rows_add(&rows[k_xe_block_float_ps], k_xe_block_float_ps, idx * 16u, 16u);\n'
       '                else\n'
       '                    xe_rows_add(&rows[k_xe_block_float_ps], k_xe_block_float_ps, 0, ~0u);\n'
       '            } else if (rem > 5 && memcmp(p, "xe_b[", 5) == 0) {\n'
       '                if (xe_glsl_parse_idx(p + 5, end, \']\', &idx) && idx < 2u)\n'
       '                    xe_rows_add(&rows[k_xe_block_bool_loop], k_xe_block_bool_loop, idx * 16u, 16u);\n'
       '                else\n'
       '                    xe_rows_add(&rows[k_xe_block_bool_loop], k_xe_block_bool_loop, 0, 32u);\n'
       '            } else if (rem > 5 && memcmp(p, "xe_i[", 5) == 0) {\n'
       '                if (xe_glsl_parse_idx(p + 5, end, \']\', &idx) && idx < 8u)\n'
       '                    xe_rows_add(&rows[k_xe_block_bool_loop], k_xe_block_bool_loop, (2u + idx) * 16u, 16u);\n'
       '                else\n'
       '                    xe_rows_add(&rows[k_xe_block_bool_loop], k_xe_block_bool_loop, 32u, 128u);\n'
       '            } else if (rem > 5 && memcmp(p, "xe_f[", 5) == 0) {\n'
       '                if (xe_glsl_parse_idx(p + 5, end, \']\', &idx) && idx < 48u)\n'
       '                    xe_rows_add(&rows[k_xe_block_fetch], k_xe_block_fetch, idx * 16u, 16u);\n'
       '                else\n'
       '                    xe_rows_add(&rows[k_xe_block_fetch], k_xe_block_fetch, 0, 48u * 16u);\n'
       '            } else if (rem > 17 && memcmp(p, "xe_fetch_derived[", 17) == 0) {\n'
       '                if (xe_glsl_parse_idx(p + 17, end, \']\', &idx) && idx < 32u)\n'
       '                    xe_rows_add(&rows[k_xe_block_fetch], k_xe_block_fetch, (48u + idx) * 16u, 16u);\n'
       '                else\n'
       '                    xe_rows_add(&rows[k_xe_block_fetch], k_xe_block_fetch, 48u * 16u, 32u * 16u);\n'
       '            } else if (!skip_vf && rem > 10 && memcmp(p, "xe_stream[", 10) == 0) {\n'
       '                xe_rows_add(&rows[k_xe_block_vertex_fetch], k_xe_block_vertex_fetch, 0, 16u * 16u);\n'
       '            } else if (!skip_vf && rem > 11 && memcmp(p, "xe_element[", 11) == 0) {\n'
       '                if (xe_glsl_parse_idx(p + 11, end, \']\', &idx) && idx < 32u) {\n'
       '                    xe_rows_add(&rows[k_xe_block_vertex_fetch], k_xe_block_vertex_fetch, 0, 16u * 16u);\n'
       '                    xe_rows_add(&rows[k_xe_block_vertex_fetch], k_xe_block_vertex_fetch, (16u + idx) * 16u, 16u);\n'
       '                    xe_rows_add(&rows[k_xe_block_vertex_fetch], k_xe_block_vertex_fetch, (48u + idx) * 16u, 16u);\n'
       '                    xe_rows_add(&rows[k_xe_block_vertex_fetch], k_xe_block_vertex_fetch, (80u + idx) * 16u, 16u);\n'
       '                } else {\n'
       '                    xe_rows_add(&rows[k_xe_block_vertex_fetch], k_xe_block_vertex_fetch, 0, ~0u);\n'
       '                }\n'
       '            } else if (!skip_vf && rem > 10 && memcmp(p, "xe_unpack[", 10) == 0) {\n'
       '                if (xe_glsl_parse_idx(p + 10, end, \']\', &idx) && idx < 32u)\n'
       '                    xe_rows_add(&rows[k_xe_block_vertex_fetch], k_xe_block_vertex_fetch, (48u + idx) * 16u, 16u);\n'
       '                else\n'
       '                    xe_rows_add(&rows[k_xe_block_vertex_fetch], k_xe_block_vertex_fetch, 48u * 16u, 32u * 16u);\n'
       '            } else if (!skip_vf && rem > 15 && memcmp(p, "xe_denominator[", 15) == 0) {\n'
       '                if (xe_glsl_parse_idx(p + 15, end, \']\', &idx) && idx < 32u)\n'
       '                    xe_rows_add(&rows[k_xe_block_vertex_fetch], k_xe_block_vertex_fetch, (80u + idx) * 16u, 16u);\n'
       '                else\n'
       '                    xe_rows_add(&rows[k_xe_block_vertex_fetch], k_xe_block_vertex_fetch, 80u * 16u, 32u * 16u);\n'
       '            }\n'
       '        } else if (!skip_vf) {\n'
       '            if (rem > 14 && memcmp(p, "XE_VE_ELEMENT(", 14) == 0) {\n'
       '                if (xe_glsl_parse_idx(p + 14, end, \')\', &idx) && idx < 32u) {\n'
       '                    xe_rows_add(&rows[k_xe_block_vertex_fetch], k_xe_block_vertex_fetch, 0, 16u * 16u);\n'
       '                    xe_rows_add(&rows[k_xe_block_vertex_fetch], k_xe_block_vertex_fetch, (16u + idx) * 16u, 16u);\n'
       '                    xe_rows_add(&rows[k_xe_block_vertex_fetch], k_xe_block_vertex_fetch, (48u + idx) * 16u, 16u);\n'
       '                    xe_rows_add(&rows[k_xe_block_vertex_fetch], k_xe_block_vertex_fetch, (80u + idx) * 16u, 16u);\n'
       '                } else {\n'
       '                    xe_rows_add(&rows[k_xe_block_vertex_fetch], k_xe_block_vertex_fetch, 0, ~0u);\n'
       '                }\n'
       '            } else if (rem > 13 && memcmp(p, "XE_VE_UNPACK(", 13) == 0) {\n'
       '                if (xe_glsl_parse_idx(p + 13, end, \')\', &idx) && idx < 32u)\n'
       '                    xe_rows_add(&rows[k_xe_block_vertex_fetch], k_xe_block_vertex_fetch, (48u + idx) * 16u, 16u);\n'
       '                else\n'
       '                    xe_rows_add(&rows[k_xe_block_vertex_fetch], k_xe_block_vertex_fetch, 48u * 16u, 32u * 16u);\n'
       '            } else if (rem > 12 && memcmp(p, "XE_VE_DENOM(", 12) == 0) {\n'
       '                if (xe_glsl_parse_idx(p + 12, end, \')\', &idx) && idx < 32u)\n'
       '                    xe_rows_add(&rows[k_xe_block_vertex_fetch], k_xe_block_vertex_fetch, (80u + idx) * 16u, 16u);\n'
       '                else\n'
       '                    xe_rows_add(&rows[k_xe_block_vertex_fetch], k_xe_block_vertex_fetch, 80u * 16u, 32u * 16u);\n'
       '            }\n'
       '        }\n'
       '    }\n'
       '}\n\n'
       'gpu_shader xe_module(uint32_t module_index);\n\n'
       'const s_xe_rows *xe_module_rows(uint32_t module, uint32_t mode = 0, uint32_t *out_hh_fetch = 0,\n'
       '                                uint8_t *out_hh_limited = 0)\n{\n'
       '    if (out_hh_fetch) *out_hh_fetch = ~0u;\n'
       '    if (out_hh_limited) *out_hh_limited = 0u;\n'
       '    const uint32_t fmt = shader_pack_module_format(g_pack);\n'
       '    const bool is_glsl = fmt == SHADER_PACK_MODULE_FORMAT_GLSL && glsl_rows_enabled();\n'
       '    if (module == SHADER_PACK_NOT_FOUND || (fmt != SHADER_PACK_MODULE_FORMAT_SPIRV && !is_glsl))\n'
       '        return 0;\n'
       '    const uint32_t key = ((module + 1u) << 4) | (is_glsl ? (mode & 15u) : 0u);\n'
       '    uint32_t index;\n'
       '    if (map_find(&g_xe_module_rows_index, key, &index)) {\n'
       '        if (out_hh_fetch) *out_hh_fetch = g_xe_module_rows.items[index].handheld_fetch_mask;\n'
       '        if (out_hh_limited) *out_hh_limited = g_xe_module_rows.items[index].handheld_fetch_limited;\n'
       '        return g_xe_module_rows.items[index].rows;\n'
       '    }\n'
       '    s_xe_module_rows *entry = g_xe_module_rows.push();\n'
       '    if (entry == 0)\n'
       '        return 0;\n'
       '    entry->module = module;\n'
       '    entry->handheld_fetch_mask = ~0u;\n'
       '    entry->handheld_fetch_limited = 0u;\n'
       '    size_t size = 0;\n'
       '    if (is_glsl) {\n'
       '        // the rows and textures the backend\'s replacement main reads: handheld_main\'s (mode 2: where it replaces\n'
       '        // the module\'s shader; one that keeps its own reads its own rows) or the albedo pass\'s (mode 8)\n'
       '        s_gles_albedo_live live = {};\n'
       '        void *buf = 0;\n'
       '        bool known = (mode & 2u) != 0 && gles_handheld_live_rows(g_gpu, xe_module(module), &live) != 0;\n'
       '        if (!known) {\n'
       '            buf = shader_pack_module_inflate(g_pack, module, &size);\n'
       '            known = (mode & 8u) != 0 && gles_albedo_live_rows(g_gpu, module, (const char *)buf, size, &live) != 0;\n'
       '        }\n'
       '        if (known) {\n'
       '            xe_rows_add(&entry->rows[k_xe_block_system], k_xe_block_system, 0, ~0u);\n'
       '            for (uint32_t w = 0; w < 4; w++) {\n'
       '                for (uint64_t m = live.ps_rows[w]; m != 0; m &= m - 1ull)\n'
       '                    xe_rows_add(&entry->rows[k_xe_block_float_ps], k_xe_block_float_ps,\n'
       '                                (w * 64u + (uint32_t)__builtin_ctzll(m)) * 16u, 16u);\n'
       '                for (uint64_t m = live.vs_rows[w]; m != 0; m &= m - 1ull)\n'
       '                    xe_rows_add(&entry->rows[k_xe_block_float_vs], k_xe_block_float_vs,\n'
       '                                (w * 64u + (uint32_t)__builtin_ctzll(m)) * 16u, 16u);\n'
       '            }\n'
       '            for (uint32_t w = 0; w < 2; w++)\n'
       '                for (uint64_t m = live.fetch_rows[w]; m != 0; m &= m - 1ull) {\n'
       '                    const uint32_t r = w * 64u + (uint32_t)__builtin_ctzll(m);\n'
       '                    if (r < 80u)\n'
       '                        xe_rows_add(&entry->rows[k_xe_block_fetch], k_xe_block_fetch, r * 16u, 16u);\n'
       '                }\n'
       '            for (uint64_t m = live.bool_rows; m != 0; m &= m - 1ull) {\n'
       '                const uint32_t r = (uint32_t)__builtin_ctzll(m);\n'
       '                if (r < 10u)\n'
       '                    xe_rows_add(&entry->rows[k_xe_block_bool_loop], k_xe_block_bool_loop, r * 16u, 16u);\n'
       '            }\n'
       '            entry->handheld_fetch_mask = live.tf_mask;\n'
       '            entry->handheld_fetch_limited = 1u;\n'
       '        } else {\n'
       '            xe_scan_glsl_rows((const char *)buf, size, entry->rows, (mode & 1u) != 0, (mode & 4u) != 0);\n'
       '        }\n'
       '        free(buf);\n'
       '    } else {\n'
       '        prewarm_lock(); // the prewarm workers load modules too (gpu_pack_xenos_module)\n'
       '        const uint32_t *code = shader_pack_module_code(g_pack, module, &size);\n'
       '        prewarm_unlock();\n'
       '        xe_scan_module_rows(code, code != 0 ? size / 4u : 0u, entry->rows);\n'
       '    }\n'
       '    map_set(&g_xe_module_rows_index, key, g_xe_module_rows.count - 1u);\n'
       '    if (out_hh_fetch) *out_hh_fetch = entry->handheld_fetch_mask;\n'
       '    if (out_hh_limited) *out_hh_limited = entry->handheld_fetch_limited;\n'
       '    return entry->rows;\n}\n'),
      ('void xe_rows_of_module(uint32_t module, s_xe_rows rows[k_xe_block_count])\n{\n'
       '    if (g_xe_abi6) {\n'
       '        if (const auto *meta = shader_pack_xenos_get_module_meta(g_pack, module))\n'
       '            xe_v6_rows_of_module(*meta, rows);\n'
       '        return;\n'
       '    }\n'
       '    const s_xe_rows *module_rows = xe_module_rows(module);\n',
       'void xe_rows_of_module(uint32_t module, s_xe_rows rows[k_xe_block_count], uint32_t mode = 0,\n'
       '                       uint32_t *out_hh_fetch = 0, uint8_t *out_hh_limited = 0)\n{\n'
       '    if (g_xe_abi6) {\n'
       '        if (const auto *meta = shader_pack_xenos_get_module_meta(g_pack, module))\n'
       '            xe_v6_rows_of_module(*meta, rows);\n'
       '        return;\n'
       '    }\n'
       '    const s_xe_rows *module_rows = xe_module_rows(module, mode, out_hh_fetch, out_hh_limited);\n'),
      ('const s_xe_rows_memo *xe_pipeline_rows(uint32_t kind, const s_shader_pack_xenos *vs, const s_shader_pack_xenos *ps,\n'
       '                                      uint32_t extra, s_shader_entry *vs_entry, s_shader_entry *ps_entry)\n{\n'
       '    // Shaders that share a module can still carry different literals, so key by shader index.\n'
       '    const uint32_t ps_index = ps != 0 ? ps->index : SHADER_PACK_NOT_FOUND;\n'
       '    uint32_t hash = (vs->index * 2654435761u) ^ (ps_index * 2246822519u) ^\n'
       '                    (kind * 3266489917u) ^ (extra * 668265263u);\n'
       '    hash = hash ? hash : 1u;\n'
       '    const s_xe_rows_memo *&hot = g_xe_rows_memo[(hash ^ (hash >> 16)) & (k_xe_rows_memo_size - 1u)];\n'
       '    auto matches = [&](const s_xe_rows_memo *layout) {\n'
       '        return layout && layout->kind == kind && layout->vs == vs->index && layout->ps == ps_index &&\n'
       '               layout->extra == extra;\n'
       '    };\n',
       'const s_xe_rows_memo *xe_pipeline_rows(uint32_t kind, const s_shader_pack_xenos *vs, const s_shader_pack_xenos *ps,\n'
       '                                      uint32_t extra, s_shader_entry *vs_entry, s_shader_entry *ps_entry,\n'
       '                                      uint8_t handheld = 0)\n{\n'
       '    // Shaders that share a module can still carry different literals, so key by shader index.\n'
       '    const uint32_t ps_index = ps != 0 ? ps->index : SHADER_PACK_NOT_FOUND;\n'
       '    uint32_t hash = (vs->index * 2654435761u) ^ (ps_index * 2246822519u) ^\n'
       '                    (kind * 3266489917u) ^ (extra * 668265263u) ^ (handheld * 374761393u);\n'
       '    hash = hash ? hash : 1u;\n'
       '    const s_xe_rows_memo *&hot = g_xe_rows_memo[(hash ^ (hash >> 16)) & (k_xe_rows_memo_size - 1u)];\n'
       '    auto matches = [&](const s_xe_rows_memo *layout) {\n'
       '        return layout && layout->kind == kind && layout->vs == vs->index && layout->ps == ps_index &&\n'
       '               layout->extra == extra && layout->handheld == handheld;\n'
       '    };\n'),
      ('    s_xe_rows_memo memo = {};\n    xe_rows_of_module(vs->module_index, memo.rows);\n'
       '    if (ps != 0)\n        xe_rows_of_module(ps->module_index, memo.rows);\n',
       '    s_xe_rows_memo memo = {};\n    memo.handheld = handheld;\n    memo.handheld_fetch_mask = ~0u;\n'
       '    const uint32_t vs_mode = (!g_vk && glsl_fast_vspec()) ? 4u : 0u;\n'
       '    xe_rows_of_module(vs->module_index, memo.rows, vs_mode);\n'
       '    if (ps != 0) {\n'
       '        const uint32_t ps_mode =\n'
       '            ((glsl_no_trans_lights() && ps->name != 0 && strncmp(ps->name, "shaders\\\\", 8) == 0) ? 1u : 0u) |\n'
       '            (handheld == 1u ? 2u : 0u) | (handheld == 2u ? 8u : 0u);\n'
       '        xe_rows_of_module(ps->module_index, memo.rows, ps_mode, &memo.handheld_fetch_mask,\n'
       '                          &memo.handheld_fetch_limited);\n'
       '    }\n'),
      ('        if (same_gen && cache.covered_rows == &rows) {\n'
       '            *out_offset = cache.offset;\n            return true;\n        }\n',
       '        if (same_gen && cache.covered_rows == &rows) {\n'
       '            if (vk_cpu_profile()) g_vk_cpu_prof.blk_hits++;\n'
       '            *out_offset = cache.offset;\n            return true;\n        }\n'),
      ('            if (missing == 0 && (same_gen || same_chunks)) {\n'
       '                cache.covered_rows = &rows;\n                *out_offset = cache.offset;\n                return true;\n            }\n',
       '            if (missing == 0 && (same_gen || same_chunks)) {\n'
       '                if (vk_cpu_profile()) g_vk_cpu_prof.blk_hits++;\n'
       '                cache.covered_rows = &rows;\n                *out_offset = cache.offset;\n                return true;\n            }\n'),
      ('        if (!carry && !literals && first != last) {\n'
       '            memcpy(cache.valid.bits, rows.bits, words * sizeof(uint32_t));\n'
       '            for (auto run = first; run != last; ++run)\n'
       '                xe_rows_copy(dst + 16u * run->first, source + 16u * run->first, run->count);\n'
       '        } else {\n'
       '            [[clang::uninitialized]] s_xe_rows plain;\n'
       '            for (uint32_t i = 0; i < words; i++) {\n'
       '                const uint32_t bits = rows.bits[i] | (carry ? cache.valid.bits[i] : 0u);\n'
       '                cache.valid.bits[i] = bits;\n'
       '                plain.bits[i] = literals != 0 ? bits & ~literals->mask.bits[i] : bits;\n'
       '            }\n'
       '            for (uint32_t r = 0, n; (n = xe_rows_next_run(plain, end, &r)) != 0; r += n)\n'
       '                xe_rows_copy(dst + 16u * r, source + 16u * r, n);\n'
       '        }\n',
       '        if (vk_cpu_profile()) { g_vk_cpu_prof.blk_misses++; if (block < 6u) g_vk_cpu_prof.blk_miss_b[block]++; }\n'
       '        if (!carry && !literals && first != last) {\n'
       '            memcpy(cache.valid.bits, rows.bits, words * sizeof(uint32_t));\n'
       '            for (auto run = first; run != last; ++run) {\n'
       '                xe_rows_copy(dst + 16u * run->first, source + 16u * run->first, run->count);\n'
       '                if (vk_cpu_profile()) g_vk_cpu_prof.blk_bytes += 16u * run->count;\n'
       '            }\n'
       '        } else {\n'
       '            [[clang::uninitialized]] s_xe_rows plain;\n'
       '            for (uint32_t i = 0; i < words; i++) {\n'
       '                const uint32_t bits = rows.bits[i] | (carry ? cache.valid.bits[i] : 0u);\n'
       '                cache.valid.bits[i] = bits;\n'
       '                plain.bits[i] = literals != 0 ? bits & ~literals->mask.bits[i] : bits;\n'
       '            }\n'
       '            for (uint32_t r = 0, n; (n = xe_rows_next_run(plain, end, &r)) != 0; r += n) {\n'
       '                xe_rows_copy(dst + 16u * r, source + 16u * r, n);\n'
       '                if (vk_cpu_profile()) g_vk_cpu_prof.blk_bytes += 16u * n;\n'
       '            }\n'
       '        }\n'),
      ('bool xe_texture_set_once(const s_port_vk_draw *draw, const s_shader_pack_xenos *const *metas, uint32_t meta_count,\n'
       '                         s_xe_draw_textures *out, uint32_t *out_linear_gamma_mask)\n{\n',
       'bool xe_texture_set_once(const s_port_vk_draw *draw, const s_shader_pack_xenos *const *metas, uint32_t meta_count,\n'
       '                         s_xe_draw_textures *out, uint32_t *out_linear_gamma_mask, uint32_t allowed_ps_fetch = ~0u)\n{\n'),
      ('    const uint32_t m0 = (meta_count > 0 && metas[0] != 0) ? metas[0]->index : SHADER_PACK_NOT_FOUND;\n'
       '    const uint32_t m1 = (meta_count > 1 && metas[1] != 0) ? metas[1]->index : SHADER_PACK_NOT_FOUND;\n',
       '    const uint32_t m0 = (meta_count > 0 && metas[0] != 0) ? metas[0]->index : SHADER_PACK_NOT_FOUND;\n'
       '    const uint32_t m1_raw = (meta_count > 1 && metas[1] != 0) ? metas[1]->index : SHADER_PACK_NOT_FOUND;\n'
       '    const uint32_t m1 = (allowed_ps_fetch != ~0u && m1_raw != SHADER_PACK_NOT_FOUND) ? (m1_raw | 0x80000000u) : m1_raw;\n'),
      ('        for (uint32_t t = 0; meta != 0 && t < meta->texture_count; t++) {\n'
       '            const s_shader_pack_file_xenos_texture &use = meta->textures[t];\n',
       '        for (uint32_t t = 0; meta != 0 && t < meta->texture_count; t++) {\n'
       '            const s_shader_pack_file_xenos_texture &use = meta->textures[t];\n'
       '            if (m == 1u && allowed_ps_fetch != ~0u && use.fetch < 32u && (allowed_ps_fetch & (1u << use.fetch)) == 0)\n'
       '                continue;\n'),
      ('bool xe_texture_set(const s_port_vk_draw *draw, const s_shader_pack_xenos *const *metas,\n'
       '                    uint32_t count, s_xe_draw_textures *out, uint32_t *linear_gamma_mask)\n{\n',
       'bool xe_texture_set(const s_port_vk_draw *draw, const s_shader_pack_xenos *const *metas,\n'
       '                    uint32_t count, s_xe_draw_textures *out, uint32_t *linear_gamma_mask,\n'
       '                    uint32_t allowed_ps_fetch = ~0u)\n{\n'),
      ('    if (xe_texture_set_once(draw, metas, count, out, linear_gamma_mask))\n        return true;\n',
       '    if (xe_texture_set_once(draw, metas, count, out, linear_gamma_mask, allowed_ps_fetch))\n        return true;\n', 2),
      ('    // Prepare/convert bound textures (e.g. convert_pwl, downscale, CPU uploads) BEFORE ensure_pass() so compute/transfer\n'
       '    // work never forces a freshly-opened 0-draw render pass to end and re-open.\n'
       '    const s_shader_pack_xenos *metas[2] = { vs, ps };\n'
       '    s_xe_draw_textures textures = {};\n'
       '    uint32_t linear_gamma_mask = 0;\n'
       '    if (!xe_texture_set(draw.packet, metas, 2, &textures, &linear_gamma_mask))\n'
       '        return;\n',
       '    const bool cp = vk_cpu_profile();\n'
       '    long long cpt = cp ? frame_stats_now() : 0;\n'
       '    if (cp) g_vk_cpu_prof.draws++;\n'
       '    uint8_t hh_mode = 0u;\n'
       '    if (!g_vk && glsl_rows_enabled() && ps != 0) {\n'
       '        if (glsl_rows_mode() >= 2 && (slots & 2u) != 0 && g_bound_color[1] != 0 &&\n'
       '            g_bound_color[1]->host_format == k_gpu_format_a2b10g10r10_unorm && g_bound_depth != 0 &&\n'
       '            touches_depth(draw->state)) {\n'
       '            hh_mode = 2u;\n'
       '        } else if (glsl_handheld_lighting() >= 2 && ps->name != 0 &&\n'
       '                   strncmp(ps->name, "shaders\\\\", 8) == 0 && (draw->state.blend_control[0] & 0x1fff1fffu) == 0x00010001u) {\n'
       '            bool pwl = false;\n'
       '            for (uint32_t i = 0; i < GPU_MAX_COLOR_ATTACHMENTS; i++)\n'
       '                if ((slots & (1u << i)) != 0 && g_bound_color[i] != 0 && g_bound_color[i]->pwl_codes)\n'
       '                    pwl = true;\n'
       '            if (!pwl)\n'
       '                hh_mode = 1u;\n'
       '        }\n'
       '    }\n'
       '    const auto *layout = xe_pipeline_rows(kind, vs, ps, extra, vs_entry, ps_entry, hh_mode);\n'
       '    if (!layout)\n        return;\n'
       '    const auto &live = *layout;\n'
       '    const uint32_t allowed_ps_fetch = live.handheld_fetch_limited ? live.handheld_fetch_mask : ~0u;\n'
       '    // Prepare/convert bound textures (e.g. convert_pwl, downscale, CPU uploads) BEFORE ensure_pass() so compute/transfer\n'
       '    // work never forces a freshly-opened 0-draw render pass to end and re-open.\n'
       '    const s_shader_pack_xenos *metas[2] = { vs, ps };\n'
       '    s_xe_draw_textures textures = {};\n'
       '    uint32_t linear_gamma_mask = 0;\n'
       '    if (!xe_texture_set(draw.packet, metas, 2, &textures, &linear_gamma_mask, allowed_ps_fetch))\n'
       '        return;\n'
       '    if (cp) { const long long now = frame_stats_now(); g_vk_cpu_prof.tex_ms += frame_stats_ms(cpt, now); cpt = now; }\n'),
      ('    const auto *layout = xe_pipeline_rows(kind, vs, ps, extra, vs_entry, ps_entry);\n'
       '    if (!layout)\n        return;\n    const auto &live = *layout;\n'
       '    static xe_vertex_fetch vertex_fetch;\n',
       '    static xe_vertex_fetch vertex_fetch;\n'),
      ('    if (!xe_vertex_fetch_fill(draw, dirty_mask, *vs, &range, live.rows[k_xe_block_vertex_fetch], &vertex_fetch, g_vk ? 0 : stream_views, &vf_ptr,\n'
       '                              &vf_gen))\n'
       '        return;\n'
       '    s_data_binding index_binding = {};\n',
       '    if (!xe_vertex_fetch_fill(draw, dirty_mask, *vs, &range, live.rows[k_xe_block_vertex_fetch], &vertex_fetch, g_vk ? 0 : stream_views, &vf_ptr,\n'
       '                              &vf_gen))\n'
       '        return;\n'
       '    if (cp) { const long long now = frame_stats_now(); g_vk_cpu_prof.vf_ms += frame_stats_ms(cpt, now); cpt = now; }\n'
       '    s_data_binding index_binding = {};\n'),
      ('    if (!ensure_pass(touches_depth(draw->state), slots, written, &slots, bloom.target))\n'
       '        return;\n'
       '    auto &graphics = xe_pipe_fast_slot(live, topology, slots, restart);\n'
       '    if (!xe_graphics_pipeline(graphics, live, draw.packet, vs, ps, topology, restart, slots))\n'
       '        return;\n',
       '    if (cp) { const long long now = frame_stats_now(); g_vk_cpu_prof.idx_ms += frame_stats_ms(cpt, now); cpt = now; }\n'
       '    if (!ensure_pass(touches_depth(draw->state), slots, written, &slots, bloom.target))\n'
       '        return;\n'
       '    if (cp) { const long long now = frame_stats_now(); g_vk_cpu_prof.pass_ms += frame_stats_ms(cpt, now); cpt = now; }\n'
       '    auto &graphics = xe_pipe_fast_slot(live, topology, slots, restart);\n'
       '    if (!xe_graphics_pipeline(graphics, live, draw.packet, vs, ps, topology, restart, slots))\n'
       '        return;\n'
       '    if (cp) { const long long now = frame_stats_now(); g_vk_cpu_prof.pipe_ms += frame_stats_ms(cpt, now); cpt = now; }\n'),
      ('    if (!xe_bind(graphics.pipeline, draw.packet, sys_ptr, vs, ps, vf_ptr, g_vk ? 0 : stream_views, textures, live, vf_gen, sys_gen,\n'
       '                 linear_gamma_mask, &graphics))\n'
       '        return;\n'
       '    set_viewport_scissor(draw.packet);\n'
       '    if (indexed || quads || fan) {\n'
       '        draw_indexed_from(index_binding, index_count, indexed ? base_vertex : 0, 1, 0);\n'
       '    } else {\n'
       '        record_draw(count, 1, start, 0);\n'
       '        if (bloom.target) {\n'
       '            unlink_color_snapshot(bloom.target);\n'
       '            logical_written(bloom.target);\n'
       '            bloom.target = nullptr;\n'
       '        }\n'
       '    }\n',
       '    if (!xe_bind(graphics.pipeline, draw.packet, sys_ptr, vs, ps, vf_ptr, g_vk ? 0 : stream_views, textures, live, vf_gen, sys_gen,\n'
       '                 linear_gamma_mask, &graphics))\n'
       '        return;\n'
       '    if (cp) { const long long now = frame_stats_now(); g_vk_cpu_prof.bind_ms += frame_stats_ms(cpt, now); cpt = now; }\n'
       '    set_viewport_scissor(draw.packet);\n'
       '    if (indexed || quads || fan) {\n'
       '        draw_indexed_from(index_binding, index_count, indexed ? base_vertex : 0, 1, 0);\n'
       '    } else {\n'
       '        record_draw(count, 1, start, 0);\n'
       '        if (bloom.target) {\n'
       '            unlink_color_snapshot(bloom.target);\n'
       '            logical_written(bloom.target);\n'
       '            bloom.target = nullptr;\n'
       '        }\n'
       '    }\n'
       '    if (cp) g_vk_cpu_prof.draw_ms += frame_stats_ms(cpt, frame_stats_now());\n'),
      ('struct s_xe_sys_cache {\n'
       '    uint32_t valid;\n'
       '    uint32_t gen;\n'
       '    uint32_t rt_epoch;\n'
       '    uint32_t res_scale;\n'
       '    uint32_t alpha_packed;\n'
       '    float point_min, point_max;\n'
       '    float viewport_w, viewport_h;\n'
       '    xe_system sys;\n'
       '};\n',
       'struct s_xe_sys_cache {\n'
       '    uint32_t valid;\n'
       '    uint32_t gen;\n'
       '    uint32_t rt_epoch;\n'
       '    uint32_t res_scale;\n'
       '    uint32_t alpha_packed;\n'
       '    float point_min, point_max;\n'
       '    float viewport_x, viewport_y, viewport_w, viewport_h, pixel_center;\n'
       '    xe_system sys;\n'
       '};\n'),
      ('    sys->point[2] = viewport_width > 0.0f ? 2.0f / viewport_width : 0.0f;\n'
       '    sys->point[3] = viewport_height > 0.0f ? 2.0f / viewport_height : 0.0f;\n',
       '    sys->point[2] = viewport_width > 0.0f ? 2.0f / viewport_width : 0.0f;\n'
       '    sys->point[3] = viewport_height > 0.0f ? 2.0f / viewport_height : 0.0f;\n'
       '    // GLES glViewport takes integer origins only (gles_backend.cpp floors x, y); fold the fractional subpixel\n'
       '    // offset (typically D3D9 pixel_center_offset = +0.5) into xe_ndc_offset so row/col 0 are never clipped.\n'
       '    if (g_gpu->caps.shader_module_format == SHADER_PACK_MODULE_FORMAT_GLSL) {\n'
       '        const float scale = (float)bound_res_scale();\n'
       '        const float center = draw->pixel_center_offset * scale;\n'
       '        const bool has_vp = draw->viewport[2] > 0.0f && draw->viewport[3] > 0.0f;\n'
       '        const float vx = has_vp ? (draw->viewport[0] * scale + center) : center;\n'
       '        const float vy = has_vp ? (draw->viewport[1] * scale + center) : center;\n'
       '        const auto floor_i = [](float v) -> int32_t { int32_t i = (int32_t)v; return (float)i > v ? i - 1 : i; };\n'
       '        const float fx = vx - (float)floor_i(vx), fy = vy - (float)floor_i(vy);\n'
       '        const float host_w = viewport_width * scale, host_h = viewport_height * scale;\n'
       '        if (host_w > 0.0f)\n'
       '            sys->ndc_offset[0] = (2.0f * fx) / host_w;\n'
       '        if (host_h > 0.0f)\n'
       '            sys->ndc_offset[1] = -(2.0f * fy) / host_h;\n'
       '    }\n'),
      ('    if (!c.valid || c.rt_epoch != g_rt_bias_epoch || c.res_scale != res_scale || c.alpha_packed != alpha_packed ||\n'
       '        c.point_min != draw->point_size_min || c.point_max != draw->point_size_max ||\n'
       '        c.viewport_w != viewport_width || c.viewport_h != viewport_height) {\n'
       '        xe_system_fill(draw, &c.sys);\n'
       '        c.valid = 1;\n'
       '        c.rt_epoch = g_rt_bias_epoch;\n'
       '        c.res_scale = res_scale;\n'
       '        c.alpha_packed = alpha_packed;\n'
       '        c.point_min = draw->point_size_min;\n'
       '        c.point_max = draw->point_size_max;\n'
       '        c.viewport_w = viewport_width;\n'
       '        c.viewport_h = viewport_height;\n',
       '    if (!c.valid || c.rt_epoch != g_rt_bias_epoch || c.res_scale != res_scale || c.alpha_packed != alpha_packed ||\n'
       '        c.point_min != draw->point_size_min || c.point_max != draw->point_size_max ||\n'
       '        c.viewport_x != draw->viewport[0] || c.viewport_y != draw->viewport[1] ||\n'
       '        c.viewport_w != viewport_width || c.viewport_h != viewport_height ||\n'
       '        c.pixel_center != draw->pixel_center_offset) {\n'
       '        xe_system_fill(draw, &c.sys);\n'
       '        c.valid = 1;\n'
       '        c.rt_epoch = g_rt_bias_epoch;\n'
       '        c.res_scale = res_scale;\n'
       '        c.alpha_packed = alpha_packed;\n'
       '        c.point_min = draw->point_size_min;\n'
       '        c.point_max = draw->point_size_max;\n'
       '        c.viewport_x = draw->viewport[0];\n'
       '        c.viewport_y = draw->viewport[1];\n'
       '        c.viewport_w = viewport_width;\n'
       '        c.viewport_h = viewport_height;\n'
       '        c.pixel_center = draw->pixel_center_offset;\n'),
      # Native 2x/Nx crisp UI & HUD (HALO3_UI_RES_SCALE): scale only _surface_display (logical_target 1, PASS 12)
      # and the back buffer so tonemap, menus, HD TrueType fonts, CHUD, and subtitles render at 640x640 / 720x720
      # while every 3D geometry, lighting, normal, depth, shadow, and bloom pass stays at 1x (320x320 / 360x360).
      ('uint32_t g_res_scale = 1;\n',
       'uint32_t g_res_scale = 1;\nuint32_t g_ui_res_scale = 1;\n'
       'uint32_t g_ui_res_scale_menu = 0;\nuint32_t g_ui_res_scale_wanted = 0;\n'),
      ('    if (surface->width == surface->height)\n        return 1u;\n',
       '    const uint32_t ui_scale = __atomic_load_n(&g_ui_res_scale, __ATOMIC_RELAXED);\n'
       '    if (ui_scale > g_res_scale && !surface->depth && surface->logical_target == 1u)\n'
       '        return ui_scale;\n'
       '    if (surface->width == surface->height)\n        return 1u;\n'),
      ('    g_back_buffer_width = back_buffer_width;\n'
       '    g_back_buffer_height = back_buffer_height;\n'
       '    g_back_buffer = gpu_render_target_create(g_gpu, back_buffer_width * g_res_scale,\n'
       '                                             back_buffer_height * g_res_scale, k_gpu_format_b8g8r8a8_unorm, 0);\n',
       '    uint32_t ui_scale = g_res_scale;\n'
       '    uint32_t ui_menu = 0u;\n'
       '    if (const char *uscale = getenv("HALO3_UI_RES_SCALE")) {\n'
       '        if (strcmp(uscale, "menu") == 0 || strcmp(uscale, "auto") == 0 || strcmp(uscale, "2m") == 0) {\n'
       '            if (2u > ui_scale && g_xenos) { ui_scale = 2u; ui_menu = 2u; }\n'
       '        } else if (strcmp(uscale, "3m") == 0) {\n'
       '            if (3u > ui_scale && g_xenos) { ui_scale = 3u; ui_menu = 3u; }\n'
       '        } else {\n'
       '            const uint32_t un = uscale[0] >= \'1\' && uscale[0] <= \'3\' && uscale[1] == \'\\0\' ? (uint32_t)(uscale[0] - \'0\') : 0u;\n'
       '            if (un > ui_scale && g_xenos)\n'
       '                ui_scale = un;\n'
       '        }\n'
       '    }\n'
       '    g_ui_res_scale_menu = ui_menu;\n'
       '    __atomic_store_n(&g_ui_res_scale_wanted, ui_scale, __ATOMIC_RELAXED);\n'
       '    __atomic_store_n(&g_ui_res_scale, ui_scale, __ATOMIC_RELAXED);\n'
       '    g_back_buffer_width = back_buffer_width;\n'
       '    g_back_buffer_height = back_buffer_height;\n'
       '    g_back_buffer = gpu_render_target_create(g_gpu, back_buffer_width * ui_scale,\n'
       '                                             back_buffer_height * ui_scale, k_gpu_format_b8g8r8a8_unorm, 0);\n'),
      ('    entry->scale = g_res_scale;\n'
       '    entry->host_width = entry->width * g_res_scale;\n'
       '    entry->host_height = entry->height * g_res_scale;\n',
       '    const uint32_t ui_scale = __atomic_load_n(&g_ui_res_scale, __ATOMIC_RELAXED);\n'
       '    entry->scale = ui_scale;\n'
       '    entry->host_width = entry->width * ui_scale;\n'
       '    entry->host_height = entry->height * ui_scale;\n'),
      ('unsigned int PORT_MS_ABI port_vk_render_resolution_scale(void)\n{\n    return __atomic_load_n(&g_res_scale, __ATOMIC_RELAXED);\n}\n',
       'unsigned int PORT_MS_ABI port_vk_render_resolution_scale(void)\n{\n    return __atomic_load_n(&g_res_scale, __ATOMIC_RELAXED);\n}\n\n'
       'unsigned int PORT_MS_ABI port_vk_ui_res_scale(void)\n{\n    return __atomic_load_n(&g_ui_res_scale, __ATOMIC_RELAXED);\n}\n\n'
       'extern "C" void PORT_MS_ABI port_vk_set_ui_menu_active(int active)\n{\n'
       '    const uint32_t menu_scale = g_ui_res_scale_menu;\n'
       '    const uint32_t base_scale = __atomic_load_n(&g_res_scale, __ATOMIC_RELAXED);\n'
       '    if (menu_scale <= base_scale)\n'
       '        return;\n'
       '    static uint32_t s_inactive_frames = 0u;\n'
       '    if (active != 0) {\n'
       '        s_inactive_frames = 0u;\n'
       '        __atomic_store_n(&g_ui_res_scale_wanted, menu_scale, __ATOMIC_RELEASE);\n'
       '    } else if (++s_inactive_frames >= 6u) {\n'
       '        s_inactive_frames = 6u;\n'
       '        __atomic_store_n(&g_ui_res_scale_wanted, base_scale, __ATOMIC_RELEASE);\n'
       '    }\n'
       '}\n\n'
       'static const void *g_particle_vb_data = 0;\n'
       'static uint32_t g_particle_vb_dirty_gen = 0;\n'
       'static uint32_t g_particle_vb_dirty_bytes = 0;\n'
       'extern "C" void PORT_MS_ABI port_vk_particle_vb_dirty(const void *vb_data, unsigned int bytes)\n{\n'
       '    __atomic_store_n(&g_particle_vb_data, vb_data, __ATOMIC_RELEASE);\n'
       '    __atomic_store_n(&g_particle_vb_dirty_bytes, bytes, __ATOMIC_RELEASE);\n'
       '    __atomic_add_fetch(&g_particle_vb_dirty_gen, 1u, __ATOMIC_ACQ_REL);\n'
       '}\n'),
      ('s_ring g_rings[GPU_FRAMES_MAX];\n',
       's_ring g_rings[GPU_FRAMES_MAX];\n'
       'static s_gpu_buffer *g_particle_gpu_buf[GPU_FRAMES_MAX] = {};\n'
       'static uint8_t *g_particle_gpu_mapped[GPU_FRAMES_MAX] = {};\n'
       'static uint32_t g_particle_gpu_addr[GPU_FRAMES_MAX][2] = {};\n'
       'static uint32_t g_particle_gpu_gen[GPU_FRAMES_MAX] = {};\n'
       'static uint32_t g_particle_gpu_size[GPU_FRAMES_MAX] = {};\n'
       'static uint32_t g_particle_gpu_prev_bytes[GPU_FRAMES_MAX] = {};\n'),
      ('        free(g_rings[i].vertices);\n'
       '        g_rings[i].vertices = nullptr;\n',
       '        free(g_rings[i].vertices);\n'
       '        g_rings[i].vertices = nullptr;\n'
       '        if (g_particle_gpu_buf[i] != 0)\n'
       '            gpu_buffer_destroy(g_gpu, g_particle_gpu_buf[i]);\n'
       '        g_particle_gpu_buf[i] = 0;\n'
       '        g_particle_gpu_mapped[i] = 0;\n'
       '        g_particle_gpu_size[i] = 0;\n'
       '        g_particle_gpu_gen[i] = 0;\n'
       '        g_particle_gpu_prev_bytes[i] = 0;\n'),
      ('    if (stream.key != 0) {\n',
       '    // HALO3_PARTICLES=2: dedicated per-frame 256 KB upload buffer for CPU-simulated particles.\n'
       '    // Must run BEFORE stream.key != 0 because D3DCOMMON_D3DCREATED sets stream.key == 0, which\n'
       '    // previously pushed particles into the 17.5 MB ring buffer past Mali-G31\'s 262 KB TBO limit!\n'
       '    if (stream.data != 0 && stream.data == __atomic_load_n(&g_particle_vb_data, __ATOMIC_ACQUIRE)) {\n'
       '        const uint32_t fi = gpu_frame_index(g_gpu);\n'
       '        const uint32_t cap_bytes = stream.size > 262144u ? 262144u : stream.size;\n'
       '        if (g_particle_gpu_buf[fi] == 0 || g_particle_gpu_size[fi] != cap_bytes) {\n'
       '            if (g_particle_gpu_buf[fi] != 0)\n'
       '                gpu_buffer_retire(g_gpu, g_particle_gpu_buf[fi]);\n'
       '            g_particle_gpu_buf[fi] = gpu_buffer_create(g_gpu, cap_bytes, k_gpu_buffer_storage, k_gpu_memory_upload);\n'
       '            g_particle_gpu_mapped[fi] = g_particle_gpu_buf[fi] ? (uint8_t *)gpu_buffer_mapped(g_gpu, g_particle_gpu_buf[fi]) : 0;\n'
       '            g_particle_gpu_size[fi] = g_particle_gpu_buf[fi] ? cap_bytes : 0u;\n'
       '            g_particle_gpu_gen[fi] = 0u;\n'
       '            g_particle_gpu_prev_bytes[fi] = 0u;\n'
       '            if (g_particle_gpu_mapped[fi] != 0)\n'
       '                memset(g_particle_gpu_mapped[fi], 0, cap_bytes);\n'
       '            if (g_particle_gpu_buf[fi] != 0 && g_xe_device_addresses)\n'
       '                gpu_buffer_device_address(g_gpu, g_particle_gpu_buf[fi], &g_particle_gpu_addr[fi][0], &g_particle_gpu_addr[fi][1]);\n'
       '        }\n'
       '        if (g_particle_gpu_buf[fi] != 0 && g_particle_gpu_mapped[fi] != 0) {\n'
       '            const uint32_t pgen = __atomic_load_n(&g_particle_vb_dirty_gen, __ATOMIC_ACQUIRE);\n'
       '            if (g_particle_gpu_gen[fi] != pgen) {\n'
       '                uint32_t dirty_bytes = __atomic_load_n(&g_particle_vb_dirty_bytes, __ATOMIC_ACQUIRE);\n'
       '                if (dirty_bytes == 0u || dirty_bytes > cap_bytes)\n'
       '                    dirty_bytes = cap_bytes;\n'
       '                const uint32_t up_bytes = dirty_bytes > g_particle_gpu_prev_bytes[fi] ? dirty_bytes : g_particle_gpu_prev_bytes[fi];\n'
       '                copy_upload_bytes(g_particle_gpu_mapped[fi], (const uint8_t *)stream.data, up_bytes);\n'
       '                g_particle_gpu_prev_bytes[fi] = dirty_bytes;\n'
       '                g_particle_gpu_gen[fi] = pgen;\n'
       '            }\n'
       '            xe_location(g_particle_gpu_addr[fi], stream.offset, &out->address_lo, &out->address_hi);\n'
       '            *out_buffer = g_particle_gpu_buf[fi];\n'
       '            out->size_bytes = cap_bytes > stream.offset ? cap_bytes - stream.offset : 0u;\n'
       '            return true;\n'
       '        }\n'
       '    }\n'
       '    if (stream.key != 0) {\n'),
      ('    __atomic_store_n(&g_res_scale, res_scale, __ATOMIC_RELAXED);\n'
       '    g_back_buffer = gpu_render_target_create(g_gpu, width * g_res_scale, height * g_res_scale,\n'
       '                                             k_gpu_format_b8g8r8a8_unorm, 0);\n',
       '    __atomic_store_n(&g_res_scale, res_scale, __ATOMIC_RELAXED);\n'
       '    uint32_t ui_scale = __atomic_load_n(&g_ui_res_scale, __ATOMIC_RELAXED);\n'
       '    if (ui_scale < res_scale)\n'
       '        ui_scale = res_scale;\n'
       '    __atomic_store_n(&g_ui_res_scale, ui_scale, __ATOMIC_RELAXED);\n'
       '    g_back_buffer = gpu_render_target_create(g_gpu, width * ui_scale, height * ui_scale,\n'
       '                                             k_gpu_format_b8g8r8a8_unorm, 0);\n'),
      ('            const uint32_t w = display ? scanout_desc.width : g_back_buffer_width * g_res_scale;\n'
       '            const uint32_t h = display ? scanout_desc.height : g_back_buffer_height * g_res_scale;\n',
       '            const uint32_t ui_scale = __atomic_load_n(&g_ui_res_scale, __ATOMIC_RELAXED);\n'
       '            const uint32_t w = display ? scanout_desc.width : g_back_buffer_width * ui_scale;\n'
       '            const uint32_t h = display ? scanout_desc.height : g_back_buffer_height * ui_scale;\n'),
      # Enable single-pass UI shell promotion on GLES too (shell_begin/end use only g_gpu calls, zero g_vk).
      # Collapses 4-strip (320x80 x 4) Campaign/Theater/MP Lobby into 1 pass -> 18-20 FPS -> 30 FPS.
      ('    if (g_vk && entry && shader_pack_get_xenos(g_pack, entry->xenos, &ps))\n'
       '        entry->shell_coordinates = shell_pixel_coordinates(*entry, ps, code, words, host != 0, dynamic_loops != 0);\n',
       '    if ((g_vk || g_gpu) && entry && shader_pack_get_xenos(g_pack, entry->xenos, &ps))\n'
       '        entry->shell_coordinates = shell_pixel_coordinates(*entry, ps, code, words, host != 0, dynamic_loops != 0);\n'),
      ('    return g_vk && g_xenos && !g_active_query && !g_export.base && g_present_resolve < 0;\n',
       '    return (g_vk || g_gpu) && g_xenos && !g_active_query && !g_export.base && g_present_resolve < 0;\n'),
      # Faster stale texture/buffer eviction on 1 GB GLES handhelds (default 300 frames ~10s vs 2700 ~90-135s)
      # so Main Menu -> Campaign frees Main Menu textures & buffers quickly instead of exhausting RAM.
      ('    const uint32_t rate = configured_frame_rate();\n'
       '    uint32_t idle_frames = (rate != 0u ? rate : 120u) * 45u;\n'
       '    if (idle_frames < 2700u)\n'
       '        idle_frames = 2700u;\n'
       '    if (idle_frames > 10800u)\n'
       '        idle_frames = 10800u;\n'
       '    const uint32_t now = g_presented;\n'
       '    if (now < idle_frames)\n'
       '        return;\n'
       '\n'
       '    constexpr uint32_t k_scan_budget = 64u;\n'
       '    constexpr uint32_t k_evict_cap = 8u;\n',
       '    const uint32_t rate = configured_frame_rate();\n'
       '    uint32_t idle_frames = (rate != 0u ? rate : 120u) * 45u;\n'
       '    if (!g_vk) {\n'
       '        static uint32_t gles_idle = 0u;\n'
       '        if (gles_idle == 0u) {\n'
       '            const char *ev = getenv("HALO3_EVICT_IDLE_FRAMES");\n'
       '            const unsigned long v = ev ? strtoul(ev, 0, 10) : 0ul;\n'
       '            gles_idle = (v >= 60ul && v <= 10800ul) ? (uint32_t)v : 300u;\n'
       '        }\n'
       '        idle_frames = gles_idle;\n'
       '    } else {\n'
       '        if (idle_frames < 2700u)\n'
       '            idle_frames = 2700u;\n'
       '        if (idle_frames > 10800u)\n'
       '            idle_frames = 10800u;\n'
       '    }\n'
       '    const uint32_t now = g_presented;\n'
       '    if (now < idle_frames)\n'
       '        return;\n'
       '\n'
       '    const uint32_t k_scan_budget = !g_vk ? 192u : 64u;\n'
       '    const uint32_t k_evict_cap = !g_vk ? 24u : 8u;\n'),
      ('    evict_stale_gpu_resources();\n'
       '    g_frame_resolve_count = 0;\n'
       '}\n',
       '    evict_stale_gpu_resources();\n'
       '    g_frame_resolve_count = 0;\n'
       '    if (g_ui_res_scale_menu > g_res_scale) {\n'
       '        const uint32_t want = __atomic_load_n(&g_ui_res_scale_wanted, __ATOMIC_ACQUIRE);\n'
       '        if (want >= g_res_scale && want != __atomic_load_n(&g_ui_res_scale, __ATOMIC_RELAXED)) {\n'
       '            char ubuf[96];\n'
       '            snprintf(ubuf, sizeof(ubuf), "ui scale -> %ux (%ux%u)\\n", want, g_back_buffer_width * want, g_back_buffer_height * want);\n'
       '            log_text(ubuf);\n'
       '            __atomic_store_n(&g_ui_res_scale, want, __ATOMIC_RELAXED);\n'
       '            port_vk_resize_back_buffer(g_back_buffer_width, g_back_buffer_height, g_res_scale);\n'
       '        }\n'
       '    }\n'
       '}\n'),
      # The resource pager's notice that it rewrote memory (port_vk_memory_streamed, on the main thread) no longer
      # waits for the recording worker to run it: a waiting mailbox request runs after every packet published before
      # it, so the game's main thread waited for the render thread's whole frame (H700 Covenant profile: 6 ms a frame,
      # 250 ms in the frames a texture burst or a compile held the render thread). The request keeps its place in the
      # packet order (the records it clears are the worker's); the worker frees it.
      ('    bool asynchronous = false;\n};\n',
       '    bool asynchronous = false;\n'
       '    bool owned = false; // record_dispatch_async\'s: the worker frees it (malloc) after running it\n'
       '};\n'),
      ('template<class F> void record_sync(const F &f)\n',
       '// A mailbox request no caller waits for (record_dispatch_async): the worker frees it after running it.\n'
       'template<class F> struct s_record_async {\n'
       '    s_record_request request;\n'
       '    F f;\n'
       '};\n'
       'template<class F> void record_sync(const F &f);\n'
       'template<class F> void record_dispatch_async(const F &f)\n'
       '{\n'
       '    static_assert(__is_trivially_copyable(F), "asynchronous closures must own trivial values");\n'
       '    if (record_owner()) return record_post(f);\n'
       '    s_record_client client;\n'
       '    if (!client.admitted) return;\n'
       '    auto *a = static_cast<s_record_async<F> *>(malloc(sizeof(s_record_async<F>)));\n'
       '    if (!a) return record_sync(f);\n'
       '    memcpy(static_cast<void *>(&a->f), &f, sizeof(F));\n'
       '    a->request = {};\n'
       '    a->request.command = record_command(a->f);\n'
       '    a->request.owned = true;\n'
       '    port_gpu_monitor_lock(g_record.monitor);\n'
       '    a->request.after = record_head();\n'
       '    record_enqueue_request(&a->request);\n'
       '    port_gpu_monitor_unlock(g_record.monitor);\n'
       '}\n'
       '\n'
       'template<class F> void record_sync(const F &f)\n'),
      ('                record_run(r->command, tail);\n'
       '                port_gpu_monitor_lock(g_record.monitor);\n'
       '                g_record.servicing_request = false;\n'
       '                r->done = true;\n',
       '                record_run(r->command, tail);\n'
       '                port_gpu_monitor_lock(g_record.monitor);\n'
       '                g_record.servicing_request = false;\n'
       '                if (r->owned)\n'
       '                    free(r); // (record_dispatch_async: nobody waits for it)\n'
       '                else\n'
       '                    r->done = true;\n'),
      ('        record_drop_export_hints();\n'
       '        return record_dispatch([=] {\n'
       '            memory_streamed(base, size);\n'
       '            record_finish_export_invalidation();\n'
       '        });\n',
       '        record_drop_export_hints();\n'
       '        return record_dispatch_async([=] {\n'
       '            memory_streamed(base, size);\n'
       '            record_finish_export_invalidation();\n'
       '        });\n'),
      # GLES with a texture size cap (HALO3_GLES_TEXTURE_MAX, g_texture_cap_hint from gles_backend.cpp): the levels
      # above the cap are never stored (op_image_upload), so they are not untiled either: the conversion starts at the
      # first level within the cap (xenos_texture_convert_from), as for a texture whose base level is not loaded. A
      # 1024 texture capped at 256 was 94% wasted untiling and copying on the recording thread.
      ('    s_pc_texture_info info;\n'
       '    uint32_t base_extent = 0, mip_extent = 0;\n',
       '    // the first level converted: 1 for a texture without base data (MinMipLevel 1), and on GLES the first within\n'
       '    // its size cap (the levels above it are never stored)\n'
       '    uint32_t first_level = texture->source.base == 0 && !as_array ? 1u : 0u;\n'
       '    if (!g_vk && !as_array && desc.dimension != k_xenos_dimension_3d) {\n'
       '        const uint32_t cap = __atomic_load_n(&g_texture_cap_hint, __ATOMIC_RELAXED);\n'
       '        while (cap != 0 && first_level + 1u < desc.levels &&\n'
       '               ((desc.width >> first_level) > cap || (desc.height >> first_level) > cap))\n'
       '            first_level++;\n'
       '    }\n'
       '    s_pc_texture_info info;\n'
       '    uint32_t base_extent = 0, mip_extent = 0;\n'),
      ('    if (!xenos_texture_convert(&convert_desc, texture->source.base, base_extent, texture->source.mip,\n',
       '    if (!xenos_texture_convert_from(&convert_desc, first_level, texture->source.base, base_extent, texture->source.mip,\n'),
      ('    const uint32_t first_level = texture->source.base == 0 && !as_array ? 1u : 0u;\n'
       '    const uint32_t levels = as_array ? 1u : info.levels;\n',
       '    const uint32_t levels = as_array ? 1u : info.levels;\n'),
      ('s_record_queue g_record;\n',
       's_record_queue g_record;\n'
       '// The GLES backend\'s texture size cap (its texture_cap(): 0 none): the texture levels above it are not converted.\n'
       'extern "C" { uint32_t g_texture_cap_hint; }\n'),
      # A texture without mips of a million texels or more (Halo 3's lightmap arrays) is evicted only after 16x the
      # idle frames (~4.5 min at 300): converting it again held the recording thread for 0.1-0.6 s on the handheld
      # (mid-fight), while it keeps ~2 MB (stored at half size, gles_backend.cpp image_shrink).
      ('static void evict_stale_gpu_resources()\n',
       'static uint32_t evict_idle_frames(const s_texture_entry *entry, uint32_t idle_frames)\n'
       '{\n'
       '    const uint64_t texels = (uint64_t)entry->width * entry->height * (entry->depth != 0 ? entry->depth : 1u);\n'
       '    return !g_vk && entry->levels <= 1u && texels >= (1u << 20) ? idle_frames * 16u : idle_frames;\n'
       '}\n'
       '\n'
       'static void evict_stale_gpu_resources()\n'),
      ('                (now - entry->last_used_frame) >= idle_frames) {\n'
       '                release_texture_image(entry);\n',
       '                (now - entry->last_used_frame) >= evict_idle_frames(entry, idle_frames)) {\n'
       '                if (evict_idle_frames(entry, idle_frames) != idle_frames) {\n'
       '                    char text[160];\n'
       '                    snprintf(text, sizeof(text), "textures: evicted idle %ux%ux%u (%u levels), unused for %u frames\\n",\n'
       '                             entry->width, entry->height, entry->depth, entry->levels, now - entry->last_used_frame);\n'
       '                    log_text(text);\n'
       '                }\n'
       '                release_texture_image(entry);\n'))
# xenos_texture_convert_from: the conversion from a given level (patch_arm64.py: vulkan_device.cpp skips the levels
# above the GLES texture size cap)
patch('port/data/texture_convert.h',
      ('int xenos_texture_convert(\n'
       '    const struct s_xenos_texture_desc *desc,\n'
       '    const void *base, size_t base_size,\n'
       '    const void *mip, size_t mip_size,\n'
       '    void *out, size_t out_size,\n'
       '    struct s_pc_texture_info *out_info);\n',
       'int xenos_texture_convert(\n'
       '    const struct s_xenos_texture_desc *desc,\n'
       '    const void *base, size_t base_size,\n'
       '    const void *mip, size_t mip_size,\n'
       '    void *out, size_t out_size,\n'
       '    struct s_pc_texture_info *out_info);\n'
       '/* The same from level `first_level` on (base may be NULL only when it is not 0): the output starts there and\n'
       ' * info->level[0] describes it. */\n'
       'int xenos_texture_convert_from(\n'
       '    const struct s_xenos_texture_desc *desc, uint32_t first_level,\n'
       '    const void *base, size_t base_size,\n'
       '    const void *mip, size_t mip_size,\n'
       '    void *out, size_t out_size,\n'
       '    struct s_pc_texture_info *out_info);\n'))
patch('port/data/texture_convert.cpp',
      ('extern "C" int xenos_texture_convert(\n'
       '    const s_xenos_texture_desc *desc,\n'
       '    const void *base, size_t base_size,\n'
       '    const void *mip, size_t mip_size,\n'
       '    void *out, size_t out_size,\n'
       '    s_pc_texture_info *out_info)\n'
       '{\n',
       'extern "C" int xenos_texture_convert(\n'
       '    const s_xenos_texture_desc *desc,\n'
       '    const void *base, size_t base_size,\n'
       '    const void *mip, size_t mip_size,\n'
       '    void *out, size_t out_size,\n'
       '    s_pc_texture_info *out_info)\n'
       '{\n'
       '    return xenos_texture_convert_from(desc, base ? 0u : 1u, base, base_size, mip, mip_size, out, out_size, out_info);\n'
       '}\n'
       '\n'
       'extern "C" int xenos_texture_convert_from(\n'
       '    const s_xenos_texture_desc *desc, uint32_t first_level,\n'
       '    const void *base, size_t base_size,\n'
       '    const void *mip, size_t mip_size,\n'
       '    void *out, size_t out_size,\n'
       '    s_pc_texture_info *out_info)\n'
       '{\n'),
      ('    const uint32_t first_level = base ? 0u : 1u;\n'
       '    if (first_level >= desc->levels) return 0;\n',
       '    if ((first_level == 0 && !base) || first_level >= desc->levels) return 0;\n'),
      ('    // output omits level 0 when the base is missing: shift the level table\n'
       '    const uint32_t skipped = info.level[first_level].offset;\n'
       '    if (first_level) {\n'
       '        for (uint32_t level = 0; level + 1 < desc->levels; ++level) {\n'
       '            info.level[level] = info.level[level + 1];\n'
       '            info.level[level].offset -= skipped;\n'
       '        }\n'
       '        memset(&info.level[desc->levels - 1], 0, sizeof(info.level[0]));\n'
       '        info.levels = desc->levels - 1;\n'
       '    }\n',
       '    // output omits the levels before first_level (level 0 when the base is missing): shift the level table\n'
       '    const uint32_t skipped = info.level[first_level].offset;\n'
       '    if (first_level) {\n'
       '        for (uint32_t level = 0; level + first_level < desc->levels; ++level) {\n'
       '            info.level[level] = info.level[level + first_level];\n'
       '            info.level[level].offset -= skipped;\n'
       '        }\n'
       '        memset(&info.level[desc->levels - first_level], 0, first_level * sizeof(info.level[0]));\n'
       '        info.levels = desc->levels - first_level;\n'
       '    }\n'))

# Headless frame timing: HALO3_FRAME_STATS with the null device (HALO3_VULKAN=0), whose frames the Vulkan renderer's
# report (vulkan_device.cpp) never sees. The H700 port's CPU gate is measured with it.
write('port/sdk/runtime/null_frame_stats.c', r'''// port/sdk/runtime/null_frame_stats.c: HALO3_FRAME_STATS=N for the null device (HALO3_VULKAN=0, the headless game),
// whose presents the Vulkan renderer's frame report (port/sdk/d3d/vulkan_device.cpp) never sees. Every N presents, one
// stderr line: the frame rate, wall time per frame (fastest-slowest), the presenting thread's CPU time per frame (its
// waits excluded), every thread's CPU time per frame (/proc, clock-tick resolution: read over the whole window; * marks
// the presenting thread) and the resident set. A frame's CPU cost without a renderer: the H700 port's CPU budget.
#ifdef __linux__
#define _GNU_SOURCE
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

typedef struct { int tid; unsigned long long ticks; } port_nfs_task;
enum { PORT_NFS_TASKS = 128 };
static int port_nfs_state; // 0: HALO3_FRAME_STATS not read yet, 1: on, -1: off
static unsigned port_nfs_window, port_nfs_frames;
static double port_nfs_wall0, port_nfs_self0, port_nfs_proc0, port_nfs_last, port_nfs_min, port_nfs_max;
static port_nfs_task port_nfs_tasks[PORT_NFS_TASKS];
static int port_nfs_task_count;
static int port_nfs_self_tid; // the presenting thread the window started on

static double port_nfs_seconds(clockid_t clock)
{
    struct timespec t;
    clock_gettime(clock, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

// utime + stime (fields 14 and 15 of /proc/self/task/<tid>/stat) of every thread
static int port_nfs_read_tasks(port_nfs_task *out)
{
    DIR *dir = opendir("/proc/self/task");
    if (!dir)
        return 0;
    int n = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != 0 && n < PORT_NFS_TASKS) {
        if (entry->d_name[0] < '0' || entry->d_name[0] > '9')
            continue;
        char path[300], text[512];
        snprintf(path, sizeof(path), "/proc/self/task/%s/stat", entry->d_name);
        FILE *file = fopen(path, "r");
        if (!file)
            continue;
        size_t length = fread(text, 1, sizeof(text) - 1, file);
        fclose(file);
        text[length] = 0;
        const char *p = strrchr(text, ')'); // the command name may hold spaces
        if (!p)
            continue;
        unsigned long long user = 0, system = 0;
        int field = 2;
        for (; *p && field < 15; p++) {
            if (*p != ' ')
                continue;
            field++;
            if (field == 14)
                user = strtoull(p + 1, 0, 10);
            else if (field == 15)
                system = strtoull(p + 1, 0, 10);
        }
        out[n].tid = atoi(entry->d_name);
        out[n].ticks = user + system;
        n++;
    }
    closedir(dir);
    return n;
}

static void port_nfs_start(double now)
{
    port_nfs_wall0 = port_nfs_last = now;
    port_nfs_self0 = port_nfs_seconds(CLOCK_THREAD_CPUTIME_ID);
    port_nfs_self_tid = (int)syscall(SYS_gettid);
    port_nfs_proc0 = port_nfs_seconds(CLOCK_PROCESS_CPUTIME_ID);
    port_nfs_task_count = port_nfs_read_tasks(port_nfs_tasks);
    port_nfs_frames = 0;
    port_nfs_min = 1e30;
    port_nfs_max = 0.0;
}

static int port_nfs_by_ms(const void *a, const void *b)
{
    const double x = ((const double *)a)[1], y = ((const double *)b)[1];
    return x < y ? 1 : x > y ? -1 : 0;
}

void PORT_MS_ABI port_null_frame_stats(void)
{
    if (port_nfs_state == 0) {
        const char *window = getenv("HALO3_FRAME_STATS");
        port_nfs_window = window ? (unsigned)strtoul(window, 0, 10) : 0u;
        port_nfs_state = port_nfs_window != 0u ? 1 : -1;
        if (port_nfs_state > 0)
            port_nfs_start(port_nfs_seconds(CLOCK_MONOTONIC));
        return;
    }
    if (port_nfs_state < 0)
        return;
    const double now = port_nfs_seconds(CLOCK_MONOTONIC);
    const double interval = (now - port_nfs_last) * 1000.0;
    port_nfs_last = now;
    if (interval < port_nfs_min)
        port_nfs_min = interval;
    if (interval > port_nfs_max)
        port_nfs_max = interval;
    if (++port_nfs_frames < port_nfs_window)
        return;
    const double frames = (double)port_nfs_frames;
    const double wall = now - port_nfs_wall0;
    const int self_tid = (int)syscall(SYS_gettid);
    // presents moved to another thread during the window (loading -> in game): its own clock says nothing here
    const double self = self_tid == port_nfs_self_tid
        ? (port_nfs_seconds(CLOCK_THREAD_CPUTIME_ID) - port_nfs_self0) * 1000.0 / frames : -1.0;
    const double all = (port_nfs_seconds(CLOCK_PROCESS_CPUTIME_ID) - port_nfs_proc0) * 1000.0 / frames;
    port_nfs_task tasks[PORT_NFS_TASKS];
    const int count = port_nfs_read_tasks(tasks);
    const double tick_ms = 1000.0 / (double)sysconf(_SC_CLK_TCK);
    double busy[PORT_NFS_TASKS][2]; // tid, ms per frame
    int shown = 0;
    for (int i = 0; i < count; i++) {
        unsigned long long before = 0;
        for (int j = 0; j < port_nfs_task_count; j++)
            if (port_nfs_tasks[j].tid == tasks[i].tid)
                before = port_nfs_tasks[j].ticks;
        const double ms = (double)(tasks[i].ticks - before) * tick_ms / frames;
        if (ms >= 0.5) {
            busy[shown][0] = (double)tasks[i].tid;
            busy[shown][1] = ms;
            shown++;
        }
    }
    qsort(busy, (size_t)shown, sizeof(busy[0]), port_nfs_by_ms);
    char list[512] = "";
    size_t used = 0;
    for (int i = 0; i < shown && i < 10 && used < sizeof(list) - 32; i++)
        used += (size_t)snprintf(list + used, sizeof(list) - used, " %d%s:%.1f", (int)busy[i][0],
                                 (int)busy[i][0] == self_tid ? "*" : "", busy[i][1]);
    long rss_pages = 0;
    FILE *statm = fopen("/proc/self/statm", "r");
    if (statm) {
        long size = 0;
        if (fscanf(statm, "%ld %ld", &size, &rss_pages) != 2)
            rss_pages = 0;
        fclose(statm);
    }
    fprintf(stderr, "port: null frames %u: %.1f fps, %.1f ms/frame (%.1f-%.1f), presenting thread %.1f ms cpu, "
            "all threads %.1f ms cpu, rss %ld MB; threads (ms cpu/frame):%s\n", port_nfs_frames, frames / wall,
            wall * 1000.0 / frames, port_nfs_min, port_nfs_max, self, all,
            rss_pages * sysconf(_SC_PAGESIZE) / (1024 * 1024), list);
    port_nfs_start(now);
}
#else
void PORT_MS_ABI port_null_frame_stats(void) {}
#endif
''')

patch('port/sdk/d3d/null_device.cpp',
      ('bool gpu() { return port_vulkan_device_active_fast() != 0; }\n',
       'bool gpu() { return port_vulkan_device_active_fast() != 0; }\n'
       '// HALO3_FRAME_STATS without the renderer (port/sdk/runtime/null_frame_stats.c): the headless frame report.\n'
       'extern "C" void port_null_frame_stats(void);\n'),
      ('    if (gpu())\n        port_vk_present(0);\n',
       '    if (gpu())\n        port_vk_present(0);\n    else\n        port_null_frame_stats();\n'),
      ('    if (gpu())\n        port_vk_present(pFrontBuffer);\n',
       '    if (gpu())\n        port_vk_present(pFrontBuffer);\n    else\n        port_null_frame_stats();\n'),
      # HALO3_MESH_CULL (mesh_cull.h): a mesh draw takes only the triangles whose boxes reach into the picture. The
      # draw's op carries the mesh's vertex type (+ 1, bits 8..): the constants that place it are known at the replay.
      ('void apply_draw(s_port_device *pd, DWORD primitive, DWORD start, DWORD count, INT base_vertex, DWORD indexed)\n{\n'
       '    if (!live(pd) || direct_tile_predicated_out(pd))\n        return;\n    refresh_placed_resources(pd);\n',
       '#include "mesh_cull.h"\n'
       '// The triangles the last indexed draw would leave out (HALO3_MESH_CULL=2: draws everything, for a check against\n'
       '// the rasterizer\'s own positions): the number of ranges kept, or ~0 for a draw that is not a mesh\'s.\n'
       '} // namespace\n'
       'extern "C" { uint32_t g_port_mesh_check[1 + 2 * k_mesh_ranges] = { ~0u }; }\n'
       'extern "C" int __cdecl port_config_mesh_cull(void); // (port_config.c)\n'
       'extern "C" float __cdecl port_config_mesh_lod(void);\nextern "C" float __cdecl port_config_part_pixels(void);\n'
       '// The pager rewrote [base, base + size) (port_vk_memory_streamed; any thread)\n'
       'extern "C" void PORT_MS_ABI port_mesh_memory_streamed(const void *base, uint32_t size)\n{\n'
       '    mesh_lock();\n'
       '    g_mesh_streamed[g_mesh_epoch % k_mesh_streamed].base = (const uint8_t *)base;\n'
       '    g_mesh_streamed[g_mesh_epoch % k_mesh_streamed].size = size;\n'
       '    __atomic_store_n(&g_mesh_epoch, g_mesh_epoch + 1u, __ATOMIC_RELEASE);\n'
       '    mesh_unlock();\n}\n'
       'namespace {\n'
       'void mesh_stats_log()\n{\n'
       '    const struct { const char *name; uint32_t value; } parts[] = {\n'
       '        { "mesh cull: draws ", g_mesh_stats.draws }, { ", hidden ", g_mesh_stats.hidden }, { ", calls ", g_mesh_stats.calls },\n'
       '        { ", K triangles ", g_mesh_stats.triangles / 1000u }, { ", K drawn ", g_mesh_stats.kept / 1000u },\n'
       '        { ", boxed ", g_mesh_stats.built }, { ", simplified ", g_mesh_stats.simplified }, { ", parts ", g_mesh_entry_count } };\n'
       '    char line[200];\n    uint32_t n = 0;\n'
       '    for (const auto &part : parts) {\n'
       '        for (const char *t = part.name; *t != 0;)\n            line[n++] = *t++;\n'
       '        uint32_t digits = 1;\n'
       '        for (uint32_t v = part.value; v >= 10u; v /= 10u)\n            digits++;\n'
       '        uint32_t v = part.value;\n'
       '        for (uint32_t d = digits; d-- != 0; v /= 10u)\n            line[n + d] = (char)(\'0\' + v % 10u);\n'
       '        n += digits;\n    }\n'
       '    line[n++] = \'\\n\';\n    line[n] = 0;\n'
       '    port_write_error(line);\n'
       '    memset(&g_mesh_stats, 0, sizeof(g_mesh_stats));\n}\n\n'
       'void apply_draw(s_port_device *pd, DWORD primitive, DWORD start, DWORD count, INT base_vertex, DWORD indexed)\n{\n'
       '    if (!live(pd) || direct_tile_predicated_out(pd))\n        return;\n    refresh_placed_resources(pd);\n'
       '    static const int mesh_cull = port_config_mesh_cull();\n'
       '    static const float mesh_lod = mesh_cull == 1 ? port_config_mesh_lod() : 0.0f;\n'
       '    static const float part_pixels = mesh_cull == 1 ? port_config_part_pixels() : 0.0f;\n'
       '    g_port_mesh_check[0] = ~0u;\n'
       '    if ((indexed >> 8) != 0 && mesh_cull != 0) {\n'
       '        s_mesh_range ranges[k_mesh_ranges];\n'
       '        const s_mesh_small *small = 0;\n'
       '        const uint32_t n = mesh_visible_ranges(pd->draw, &pd->device->m_Constants.VertexShaderF[0].x, (indexed >> 8) - 1u,\n'
       '                                               primitive, start, count, base_vertex, part_pixels, mesh_lod, &small, ranges);\n'
       '        const bool list = primitive == D3DPT_TRIANGLELIST;\n'
       '        g_mesh_stats.draws++;\n'
       '        g_mesh_stats.hidden += n == 0;\n'
       '        g_mesh_stats.calls += n;\n'
       '        g_mesh_stats.triangles += list ? count / 3u : count - 2u;\n'
       '        for (uint32_t i = 0; i < n; i++)\n'
       '            g_mesh_stats.kept += small != 0 ? small->count / 3u : ranges[i].count;\n'
       '        if (g_mesh_stats.draws == 100000u)\n'
       '            mesh_stats_log();\n'
       '        if (small != 0) { // (the key: an index buffer of its own for the renderer, kept on the GPU)\n'
       '            const s_port_vk_indices whole = pd->draw.indices;\n'
       '            pd->draw.indices = { (const void *)((size_t)small->serial * 16u + ((size_t)0x4c4full << 40)), small->indices,\n'
       '                                 small->count * 2u, 2u, 0, 0 };\n'
       '            port_vk_draw(&pd->draw, take_draw_dirty(pd) | PORT_VK_DIRTY_IB, D3DPT_TRIANGLELIST, 0, small->count, base_vertex, 1, 0);\n'
       '            pd->draw.indices = whole;\n'
       '            pd->dirty_mask |= PORT_VK_DIRTY_IB;\n'
       '            return;\n        }\n'
       '        if (mesh_cull == 1) {\n'
       '            for (uint32_t i = 0; i < n; i++)\n'
       '                port_vk_draw(&pd->draw, take_draw_dirty(pd), primitive, start + ranges[i].first * (list ? 3u : 1u),\n'
       '                             list ? ranges[i].count * 3u : ranges[i].count + 2u, base_vertex, 1, 0);\n'
       '            return;\n'
       '        }\n'
       '        g_port_mesh_check[0] = n;\n'
       '        memcpy(g_port_mesh_check + 1, ranges, n * sizeof(s_mesh_range));\n'
       '    }\n'
       '    indexed &= 0xffu;\n'),
      ('void WINAPI D3DDevice_DrawVerticesUP(D3DDevice *pDevice,',
       '// render_mesh.cpp\'s draws: D3DDevice_DrawIndexedVertices (base vertex 0) with the mesh\'s vertex type (mesh_cull.h)\n'
       'extern "C" void __cdecl port_draw_mesh(D3DDevice *device, int primitive, unsigned int start, unsigned int count, int vertex_type)\n{\n'
       '    if (!gpu())\n        return;\n'
       '    s_port_device *pd = port_of(device);\n'
       '    const DWORD indexed = 1u | (DWORD)(vertex_type + 1) << 8;\n'
       '    if (recording_command(pd)) {\n'
       '        if (DWORD *a = record(pd->recording, k_op_draw, 5)) {\n'
       '            a[0] = (DWORD)primitive;\n            a[1] = start;\n            a[2] = count;\n'
       '            a[3] = 0;\n            a[4] = indexed;\n        }\n        return;\n    }\n'
       '    apply_draw(pd, (DWORD)primitive, start, count, 0, indexed);\n}\n\n'
       'void WINAPI D3DDevice_DrawVerticesUP(D3DDevice *pDevice,'))
# (the draw of a command buffer kept for an object, the characters' most of all; it is cut to what can be seen when the
# buffer is run, so the buffer stays valid)
patch('tu/graphicslibxbox/render_method_submit.cpp',
      ('// @address 0x458438 render_method_submit_build_cached_entry\n',
       '#if !defined(_XBOX) || defined(__clang__)\n'
       'extern "C" void __cdecl port_draw_mesh(D3DDevice *device, int primitive, unsigned int start, unsigned int count, int vertex_type);\n'
       '#else\n'
       '#define port_draw_mesh(device, primitive, start, count, vertex_type) \\\n'
       '    D3DDevice_DrawIndexedVertices(device, primitive, 0, start, count)\n'
       '#endif\n'
       '// @address 0x458438 render_method_submit_build_cached_entry\n'),
      ('            D3DDevice_DrawIndexedVertices(g_command_buffer_device, primitive, 0, range->start,\n'
       '                D3DVERTEXCOUNT(primitive, count));\n',
       '            port_draw_mesh(g_command_buffer_device, primitive, range->start,\n'
       '                D3DVERTEXCOUNT(primitive, count), part->vertex_type);\n'))
patch('tu/graphicslibxbox/render_mesh.cpp',
      ('// @address 0x174580 render_mesh_part\n',
       '#if !defined(_XBOX) || defined(__clang__)\n'
       'extern "C" void __cdecl port_draw_mesh(D3DDevice *device, int primitive, unsigned int start, unsigned int count, int vertex_type);\n'
       '// c_rasterizer::draw_indexed_primitive with the mesh\'s vertex type (the H700 port draws only what can be seen)\n'
       'static void render_mesh_draw(const c_rasterizer_index_buffer *indices, const s_mesh *mesh, long start, long count)\n{\n'
       '    const bool strip = indices->get_primitive_type() == c_rasterizer_index_buffer::_primitive_type_triangle_strip;\n'
       '    if (!strip && indices->get_primitive_type() != c_rasterizer_index_buffer::_primitive_type_triangle_list) {\n'
       '        c_rasterizer::draw_indexed_primitive(indices, 0, 0, start, count);\n        return;\n    }\n'
       '    c_rasterizer::get_device()->SetIndices(indices->get_d3d_buffer());\n'
       '    port_draw_mesh(c_rasterizer::get_device(), strip ? D3DPT_TRIANGLESTRIP : D3DPT_TRIANGLELIST, start,\n'
       '                   strip ? count : count / 3 * 3, mesh->vertex_type);\n}\n'
       '#else\n'
       '#define render_mesh_draw(buffer, mesh, start, count) \\\n'
       '    c_rasterizer::draw_indexed_primitive(buffer, 0, resource->get_vertex_count(), start, count)\n'
       '#endif\n\n'
       '// @address 0x174580 render_mesh_part\n'),
      ('c_rasterizer::draw_indexed_primitive(buffer, 0, resource->get_vertex_count(), start, last - start + 1);',
       'render_mesh_draw(buffer, mesh, start, last - start + 1);'),
      ('c_rasterizer::draw_indexed_primitive(buffer, 0, resource->get_vertex_count(), start, count);',
       'render_mesh_draw(buffer, mesh, start, count);'))

# HALO3_NO_UTILITY_DRIVE=1: no utility drive, as a console without a hard drive. The game then reads every map from
# the disc (cache_files_windows_initialize: CACHE_FILES_OVERRIDE when g_utility_drive_mounted is 0) instead of copying
# maps into cache0 / cache1 behind play: on the handheld the "disc" is the same SD card, and that copy (~900 MB through
# exFAT's FUSE at ~4 MB/s) took minutes and stalled frames for seconds.
patch('port/sdk/kernel/storage.c',
      ('    (void)bytes_per_cluster; (void)file_cache_size;\n    char base[PORT_STORAGE_PATH];\n',
       '    (void)bytes_per_cluster; (void)file_cache_size;\n'
       '    // HALO3_NO_UTILITY_DRIVE=1: no hard drive (the game plays from the disc and copies no maps; see above XMountUtilityDrive)\n'
       '    const char *no_drive = getenv("HALO3_NO_UTILITY_DRIVE");\n'
       '    if (no_drive && no_drive[0] == \'1\')\n'
       '        return PORT_ERROR_PATH_NOT_FOUND;\n'
       '    char base[PORT_STORAGE_PATH];\n'))

# Cache-file headers come off disk in disc (big-endian) order, and since upstream moved the swap into the game (the
# D1-D3 hooks, cache_file_byte_swap.h; the SDK-level HALO3_AUTO_MAP_SWAP is off) every header read converts with
# cache_file_header_to_host -- except game_state_read_from_file, the read of the utility-drive copies (the cache
# scan) and of the disc's level files without a utility drive. Its header failed cache_file_header_verify ("an old
# version"), so every start copied ~900 MB of maps again, and HALO3_NO_UTILITY_DRIVE could not load a level.
patch('tu/blamlibxbox/game_state_xenon.cpp',
      ('#include "cache/cache_files.h"\n', '#include "cache/cache_files.h"\n#include "cache/cache_file_byte_swap.h"\n'),
      ('    async_block_until_done(&done, simple_yield_function, false, false, 0, 0);\n'
       '    if (bytes_read.peek() == sizeof(file->buffer) &&\n',
       '    async_block_until_done(&done, simple_yield_function, false, false, 0, 0);\n'
       '    // PC port: the header as the disc stores it (\'head\' first in disk order) to host order, as every other header\n'
       '    // read does (cache_files_windows_read_header); the buffer is the file\'s header (s_xenon_game_state_file).\n'
       '    {\n'
       '        const unsigned char *bytes = (const unsigned char *)file->buffer;\n'
       '        if (bytes_read.peek() == sizeof(file->buffer) && bytes[0] == \'h\' && bytes[1] == \'e\' && bytes[2] == \'a\' && bytes[3] == \'d\')\n'
       '            cache_file_header_to_host((s_cache_file_header *)file->buffer);\n'
       '    }\n'
       '    if (bytes_read.peek() == sizeof(file->buffer) &&\n'))

# MS-style __asm in the halt spin (clang has no MS inline assembly for ARM).
for rel in ('tu/blamlibxbox/main.cpp',):
    patch(rel, ('        for (;;)\n            __asm nop;\n',
                '        for (;;)\n#ifdef PORT_ARM64\n            __asm__ volatile("nop");\n#else\n            __asm nop;\n#endif\n'),
          # HALO3_TICK_STATS=1 (diagnostic): what a game tick (game_update_ticks) costs and what the rest of the main
          # loop does, every ~3 s on stderr.
          ('// @address 0x1a8ed8 ?main_loop_body@@YAXXZ\nvoid main_loop_body()\n{\n',
           '''#if !defined(_XBOX) || defined(__clang__)
extern "C" void port_write_error(const char *text);
static struct {
    int enabled; // -1: not read yet
    LONGLONG frequency, window_start, update, body;
    long loops, ticks, updates;
} g_tick_stats = {-1};

static LONGLONG tick_stats_now()
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

static long tick_stats_us(LONGLONG counts, long divisor)
{
    return divisor > 0 ? (long)(counts * 1000000 / g_tick_stats.frequency / divisor) : 0;
}

#endif

// @address 0x1a8ed8 ?main_loop_body@@YAXXZ
void main_loop_body()
{
#if !defined(_XBOX) || defined(__clang__)
    if (g_tick_stats.enabled < 0) {
        const char *value = getenv("HALO3_TICK_STATS");
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        g_tick_stats.frequency = frequency.QuadPart;
        g_tick_stats.window_start = tick_stats_now();
        g_tick_stats.enabled = value != 0 && value[0] == '1';
    }
    const LONGLONG tick_stats_body = g_tick_stats.enabled ? tick_stats_now() : 0;
#endif
'''),
          ('            game_update_ticks(game_ticks_elapsed, &game_seconds_elapsed);\n',
           '''#if !defined(_XBOX) || defined(__clang__)
            const LONGLONG tick_stats_update = g_tick_stats.enabled ? tick_stats_now() : 0;
#endif
            game_update_ticks(game_ticks_elapsed, &game_seconds_elapsed);
#if !defined(_XBOX) || defined(__clang__)
            if (g_tick_stats.enabled) {
                g_tick_stats.update += tick_stats_now() - tick_stats_update;
                g_tick_stats.ticks += game_ticks_elapsed;
                g_tick_stats.updates++;
            }
#endif
'''),
          ('    main_demand_update();\n    main_exception_handle_crash();\n}\n',
           '''    main_demand_update();
    main_exception_handle_crash();
#if !defined(_XBOX) || defined(__clang__)
    if (g_tick_stats.enabled) {
        const LONGLONG now = tick_stats_now();
        g_tick_stats.body += now - tick_stats_body;
        g_tick_stats.loops++;
        if (now - g_tick_stats.window_start >= 3 * g_tick_stats.frequency) {
            char text[200]; // (csnzprintf: the game's formatter; integers only)
            csnzprintf(text, sizeof(text),
                       "main: %ld loops, %ld ticks in %ld updates; %ld us a tick in game_update_ticks, "
                       "%ld us a loop in main_loop_body, %ld us a loop in all\\n",
                       g_tick_stats.loops, g_tick_stats.ticks, g_tick_stats.updates,
                       tick_stats_us(g_tick_stats.update, g_tick_stats.ticks),
                       tick_stats_us(g_tick_stats.body, g_tick_stats.loops),
                       tick_stats_us(now - g_tick_stats.window_start, g_tick_stats.loops));
            port_write_error(text);
            g_tick_stats.window_start = now;
            g_tick_stats.update = g_tick_stats.body = 0;
            g_tick_stats.loops = g_tick_stats.ticks = g_tick_stats.updates = 0;
        }
    }
#endif
}
'''))

# ---------------------------------------------------------------------------------------------------------------------
# Link tool: AArch64 stubs (stubgen elf64a).

A64_STUB = ('\t\t\t\tfmt.sbprintf(&b, "\\t.text\\n\\t.globl\\t\\"%s\\"\\n\\t.p2align\\t2\\n\\"%s\\":\\n\\tstp\\tx0, x30, [sp, #-16]!\\n'
            '\\tadrp\\tx0, .Lstub_name_%d\\n\\tadd\\tx0, x0, :lo12:.Lstub_name_%d\\n\\tmov\\tw1, #%d\\n\\tbl\\t%s\\n'
            '\\tldp\\tx0, x30, [sp], #16\\n", name, name, i, i, can_return ? 1 : 0, handler)\n'
            '\t\t\t\tfmt.sbprintf(&b, no_arg_member ? "\\tret\\n" : "\\tmov\\tx0, #0\\n\\tret\\n")\n')
patch('port/tools/stubgen/main.odin',
      ('(os.args[1] != "coff" && os.args[1] != "elf" && os.args[1] != "coff64" && os.args[1] != "elf64") {\n\t\tfmt.eprintln("usage: stubgen coff|elf|coff64|elf64 ',
       '(os.args[1] != "coff" && os.args[1] != "elf" && os.args[1] != "coff64" && os.args[1] != "elf64" && os.args[1] != "elf64a") {\n\t\tfmt.eprintln("usage: stubgen coff|elf|coff64|elf64|elf64a '),
      ('\tis64 := os.args[1] == "coff64" || os.args[1] == "elf64"\n',
       '\tis64 := os.args[1] == "coff64" || os.args[1] == "elf64" || os.args[1] == "elf64a"\n'
       '\ta64 := os.args[1] == "elf64a" // ELF64 for AArch64 (the H700 build): AArch64 stubs and relocations\n'),
      ('\t\t     "IMAGE_REL_AMD64_REL32", "R_X86_64_PLT32":\n\t\t\tcalled[sym] = true\n',
       '\t\t     "IMAGE_REL_AMD64_REL32", "R_X86_64_PLT32", "R_AARCH64_CALL26", "R_AARCH64_JUMP26":\n\t\t\tcalled[sym] = true\n'),
      ('\t\t     "R_X86_64_TPOFF32", "R_X86_64_GOTTPOFF", "R_X86_64_TLSGD", "R_X86_64_TLSLD", "R_X86_64_DTPOFF32":\n\t\t\tthread_local[sym] = true\n\t\t}\n',
       '\t\t     "R_X86_64_TPOFF32", "R_X86_64_GOTTPOFF", "R_X86_64_TLSGD", "R_X86_64_TLSLD", "R_X86_64_DTPOFF32":\n\t\t\tthread_local[sym] = true\n\t\tcase:\n'
       '\t\t\tif strings.has_prefix(fields[1], "R_AARCH64_TLS") do thread_local[sym] = true\n\t\t}\n'),
      ('\t\t\t\tif is64 {\n\t\t\t\t\tfmt.sbprintf(&b, "\\t.text\\n\\t.globl\\t\\"%s\\"\\n\\t.p2align\\t4\\n\\"%s\\":\\n\\txorl\\t%%eax, %%eax\\n\\tretq\\n", name, name)\n',
       '\t\t\t\tif a64 {\n\t\t\t\t\tfmt.sbprintf(&b, "\\t.text\\n\\t.globl\\t\\"%s\\"\\n\\t.p2align\\t2\\n\\"%s\\":\\n\\tmov\\tx0, #0\\n\\tret\\n", name, name)\n'
       '\t\t\t\t} else if is64 {\n\t\t\t\t\tfmt.sbprintf(&b, "\\t.text\\n\\t.globl\\t\\"%s\\"\\n\\t.p2align\\t4\\n\\"%s\\":\\n\\txorl\\t%%eax, %%eax\\n\\tretq\\n", name, name)\n'),
      ('\t\t\tcan_return := is64 || free_function || no_arg_member\n\t\t\tif is64 {\n',
       '\t\t\tcan_return := is64 || free_function || no_arg_member\n\t\t\tif a64 {\n' + A64_STUB + '\t\t\t} else if is64 {\n'))

# ---------------------------------------------------------------------------------------------------------------------
# The OpenGL ES 3.2 renderer (the H700's Mali has no Vulkan): the backend (the port's src/gles_*), its registry entry
# (HALO3_RENDERER=gles; auto on aarch64 tries it first), and an fbdev window for the handhelds (no X11 or Wayland).

SRC = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'src')
GLES_FILES = ('gles_backend.cpp', 'gles_gl.cpp', 'gles_gl.h', 'gles_bcn.h', 'gles_etc.h', 'mesh_cull.h')
for name in GLES_FILES:
    write('port/sdk/d3d/' + name, open(os.path.join(SRC, name), newline='').read())

patch('port/sdk/d3d/gpu_backend.h',
      ('    k_gpu_backend_d3d12 = 2,\n};\n',
       '    k_gpu_backend_d3d12 = 2,\n    k_gpu_backend_gles = 3,      /* OpenGL ES 3.2 (the H700 port: gles_backend.cpp) */\n};\n'),
      ('    k_gpu_window_system_wayland = 5,\n};\n',
       '    k_gpu_window_system_wayland = 5,\n    k_gpu_window_system_fbdev = 6,    /* a Linux framebuffer (the Mali\'s fbdev EGL) */\n};\n'),
      ('    k_gpu_renderer_d3d12 = 2,\n};\n', '    k_gpu_renderer_d3d12 = 2,\n    k_gpu_renderer_gles = 3,\n};\n'),
      ('gpu_result d3d12_gpu_backend_create(const struct s_gpu_backend_create_info *info, s_gpu_backend **out_backend);\n',
       'gpu_result d3d12_gpu_backend_create(const struct s_gpu_backend_create_info *info, s_gpu_backend **out_backend);\n'
       'gpu_result gles_gpu_backend_create(const struct s_gpu_backend_create_info *info, s_gpu_backend **out_backend);\n'
       '/* gles_backend.cpp: the XeSystem [0] and XeVertexFetch [1] blocks the Xenos frontend\'s xe_bind bound for the\n'
       '   next draw, each its ring address and its CPU source; the GLES backend reads the source (the ring is uncached) */\n'
       'extern const void *g_gles_block_ring[2], *g_gles_block_cpu[2];\n'
       'extern uint32_t g_gles_vf_gen;\n'
       'bool gles_bloom_frozen(uint32_t width, uint32_t height); /* gles_backend.cpp: HALO3_GLES_BLOOM_EVERY */\n'
       'typedef struct s_gles_albedo_live {\n'
       '    uint32_t valid, tf_mask;\n'
       '    uint64_t ps_rows[4], vs_rows[4], fetch_rows[2], bool_rows;\n'
       '} s_gles_albedo_live;\n'
       'int gles_albedo_live_rows(s_gpu_backend *gpu, uint32_t module_index, const char *code, size_t size,\n'
       '                          s_gles_albedo_live *out);\n'
       '/* gles_backend.cpp: whether handheld_main replaces a lighting-pass module\'s shader, and then the rows and\n'
       ' * textures it reads (xe_module_rows) */\n'
       'int gles_handheld_live_rows(s_gpu_backend *gpu, gpu_shader module, s_gles_albedo_live *out);\n'))

patch('port/sdk/d3d/gpu_backend.cpp',
      ('    { k_gpu_backend_d3d12, "d3d12", "pipeline_cache_d3d12.bin", "HALO3_SHADER_PACK_DXIL", 0 },\n#endif\n',
       '    { k_gpu_backend_d3d12, "d3d12", "pipeline_cache_d3d12.bin", "HALO3_SHADER_PACK_DXIL", 0 },\n#endif\n'
       '#if defined(__linux__)\n'
       '    { k_gpu_backend_gles, "gles", "program_cache_gles.bin", "HALO3_SHADER_PACK_GLSL", gles_gpu_backend_create },\n'
       '#endif\n'),
      ('uint32_t gpu_cmd_gather_depth(s_gpu_backend *gpu, s_gpu_image *source, s_gpu_image *destination,\n'
       '                              s_gpu_buffer *parameters, uint32_t offset, uint32_t width, uint32_t height)\n{\n',
       'uint32_t gpu_cmd_gather_depth(s_gpu_backend *gpu, s_gpu_image *source, s_gpu_image *destination,\n'
       '                              s_gpu_buffer *parameters, uint32_t offset, uint32_t width, uint32_t height)\n{\n'
       '    if (gpu->caps.kind != k_gpu_backend_vulkan)\n        return 0; // Vulkan\'s alone: the caller copies rectangles\n'),
      ('    if (equals_ignoring_case(text, "d3d12"))\n        return k_gpu_renderer_d3d12;\n'
       '    port_write_error("renderer: HALO3_RENDERER is not auto, vulkan or d3d12; using auto\\n");\n',
       '    if (equals_ignoring_case(text, "d3d12"))\n        return k_gpu_renderer_d3d12;\n'
       '    if (equals_ignoring_case(text, "gles"))\n        return k_gpu_renderer_gles;\n'
       '    port_write_error("renderer: HALO3_RENDERER is not auto, vulkan, d3d12 or gles; using auto\\n");\n'),
      ('    const s_backend_entry *d3d12 = backend_entry(k_gpu_backend_d3d12);\n',
       '    // gles (Linux): OpenGL ES, then Vulkan; auto on aarch64 (the H700 handhelds, whose Mali has no Vulkan) the same\n'
       '    const s_backend_entry *gles = backend_entry(k_gpu_backend_gles);\n'
       '#if defined(__aarch64__)\n'
       '    const bool gles_first = request == k_gpu_renderer_gles || request == k_gpu_renderer_auto;\n'
       '#else\n'
       '    const bool gles_first = request == k_gpu_renderer_gles;\n'
       '#endif\n'
       '    if (gles_first && gles != 0) {\n'
       '        out_kinds[0] = k_gpu_backend_gles;\n'
       '        if (!gpu_renderer_fallback_allowed())\n            return 1;\n'
       '        out_kinds[1] = k_gpu_backend_vulkan;\n        return 2;\n    }\n'
       '    const s_backend_entry *d3d12 = backend_entry(k_gpu_backend_d3d12);\n'))

patch('port/sdk/runtime/port_window.h',
      ('#define PORT_WINDOW_SYSTEM_WAYLAND 5\n',
       '#define PORT_WINDOW_SYSTEM_WAYLAND 5\n#define PORT_WINDOW_SYSTEM_FBDEV 6 /* HALO3_WINDOW_SYSTEM=fbdev: /dev/fb0, no input (the H700 port) */\n'))

FBDEV = r'''// =====================================================================================================================
// fbdev (the H700 port): HALO3_WINDOW_SYSTEM=fbdev renders to /dev/fb0 through the Mali's fbdev EGL, whose native
// window is { unsigned short width, height } (libmali's fbdev_window). No events: input comes from the gamepads.
// =====================================================================================================================

#include <linux/fb.h>
#include <sys/ioctl.h>

static struct {
    unsigned short width, height; /* the native window the EGL surface is made for: keep these first */
    int open;
} g_fb;

static int fbdev_wanted(void)
{
    const char *pref = window_system_override();
    return pref != 0 && text_eq_ci(pref, "fbdev");
}

static int fbdev_window_open(void)
{
    const char *path = getenv("HALO3_FBDEV") != 0 ? getenv("HALO3_FBDEV") : "/dev/fb0";
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct fb_var_screeninfo info;
    if (fd < 0 || ioctl(fd, FBIOGET_VSCREENINFO, &info) != 0 || info.xres == 0 || info.yres == 0) {
        port_write_error("window: cannot read the framebuffer's mode\n");
        if (fd >= 0)
            close(fd);
        return 0;
    }
    close(fd);
    g_fb.width = (unsigned short)info.xres;
    g_fb.height = (unsigned short)info.yres;
    g_fb.open = 1;
    return 1;
}

'''

patch('port/sdk/runtime/window_linux.c',
      ('// =====================================================================================================================\n'
       '// Public port_window API (dispatches to Wayland or Xlib)\n',
       FBDEV + '// =====================================================================================================================\n'
       '// Public port_window API (dispatches to Wayland or Xlib)\n'),
      ('    const char *pref = window_system_override();\n    if (pref != 0 && (text_eq_ci(pref, "x11") || text_eq_ci(pref, "xlib")))\n'
       '        return PORT_WINDOW_SYSTEM_XLIB;\n',
       '    const char *pref = window_system_override();\n    if (fbdev_wanted())\n        return PORT_WINDOW_SYSTEM_FBDEV;\n'
       '    if (pref != 0 && (text_eq_ci(pref, "x11") || text_eq_ci(pref, "xlib")))\n        return PORT_WINDOW_SYSTEM_XLIB;\n'),
      ('    port_window_input_lock();\n    if (g_wl.open || g_x.open) {\n        port_window_input_unlock();\n        return 1;\n    }\n'
       '    const char *pref = window_system_override();\n',
       '    port_window_input_lock();\n    if (g_wl.open || g_x.open || g_fb.open) {\n        port_window_input_unlock();\n        return 1;\n    }\n'
       '    if (fbdev_wanted()) {\n        const int opened = fbdev_window_open();\n'
       '        if (opened)\n            __atomic_store_n(&g_active_system, PORT_WINDOW_SYSTEM_FBDEV, __ATOMIC_RELEASE);\n'
       '        port_window_input_unlock();\n        return opened;\n    }\n'
       '    const char *pref = window_system_override();\n'),
      ('__UINTPTR_TYPE__ port_window_native_window(void)\n{\n',
       '__UINTPTR_TYPE__ port_window_native_window(void)\n{\n'
       '    if (__atomic_load_n(&g_active_system, __ATOMIC_ACQUIRE) == PORT_WINDOW_SYSTEM_FBDEV)\n'
       '        return (__UINTPTR_TYPE__)&g_fb;\n'),
      ('void port_window_extent(unsigned int *width, unsigned int *height, unsigned long *revision)\n{\n',
       'void port_window_extent(unsigned int *width, unsigned int *height, unsigned long *revision)\n{\n'
       '    if (__atomic_load_n(&g_active_system, __ATOMIC_ACQUIRE) == PORT_WINDOW_SYSTEM_FBDEV) {\n'
       '        if (width != 0)\n            *width = g_fb.width;\n        if (height != 0)\n            *height = g_fb.height;\n'
       '        if (revision != 0)\n            *revision = 0;\n        return;\n    }\n'),
      ('    port_window_input_lock();\n    int keep_open = 0;\n    if (g_wl.open) {\n',
       '    port_window_input_lock();\n    int keep_open = 0;\n    if (g_fb.open) {\n        keep_open = 1;\n    } else if (g_wl.open) {\n'),
      ('void port_window_close(void)\n{\n    port_window_input_lock();\n    if (g_wl.open) {\n',
       'void port_window_close(void)\n{\n    port_window_input_lock();\n    if (g_fb.open) {\n        g_fb.open = 0;\n'
       '        __atomic_store_n(&g_active_system, PORT_WINDOW_SYSTEM_NONE, __ATOMIC_RELEASE);\n    } else if (g_wl.open) {\n'))

# ---------------------------------------------------------------------------------------------------------------------
# Handheld detail (the Mali-G31 renders the jungle at 0.5 fps with the PC's settings). All of it is the game's own
# switches, reachable from the launch's environment:
# - HALO3_RENDER_TIER=1..4: the render tuning row the game would use for that many split-screen players (the
#   scenario's 'perf' tag, else g_game_tuning_players): 2-4 shorten decorator / instance / object fades, lower object
#   LODs, drop decals, CPU / GPU lights and dynamic shadows, as the 360 did in split screen. Default 1 (unchanged).
# - HALO3_MOTION_BLUR=0: no motion blur (g_motion_blur_enabled, the effect globals' switch; also its decorator blend).
# - HALO3_PARTICLES=0: no particle systems drawn (their GPU update needs the memexport compute shaders the Mali
#   compiler cannot build yet, HALO3_GLES_NO_COMPUTE).
# - HALO3_DRAW_DISTANCE=0.5: half the original object and decorator distances (beside 1, 2 and 4).
# - HALO3_DETAIL_SCALE=0.1..1: the tuning row's decorator, instance and object fade and LOD distances scaled (on top
#   of the draw distance, which scales decorator and object fades and LOD thresholds where they are used).
# - Custom resolutions from 320x180 (the handheld renders below 640x360 and the backend scales to the screen).
patch('port/sdk/runtime/port_config.c',
      ('#define CONFIG_RESOLUTION_MIN_WIDTH 640ul\n#define CONFIG_RESOLUTION_MIN_HEIGHT 360ul\n',
       '#define CONFIG_RESOLUTION_MIN_WIDTH 320ul\n#define CONFIG_RESOLUTION_MIN_HEIGHT 180ul\n'),
      ('" is not native or an even WxH from 640x360 to 7680x4320', '" is not native or an even WxH from 320x180 to 7680x4320'),
      ('static const char *const k_draw_distances[] = { "1", "2", "4", 0 };',
       'static const char *const k_draw_distances[] = { "0.5", "1", "2", "4", 0 };'),
      ('"object and decorator draw distance: 1 (original), 2 (high), or 4 (ultra)"',
       '"object and decorator draw distance: 0.5 (handheld), 1 (original), 2 (high), or 4 (ultra)"'),
      ('    return same(value, "1") ? 1.0f : same(value, "4") ? 4.0f : 2.0f;\n}\n',
       '    return same(value, "0.5") ? 0.5f : same(value, "1") ? 1.0f : same(value, "4") ? 4.0f : 2.0f;\n}\n\n'
       '// Handheld detail switches (patch_arm64.py): the launch environment\'s, read once; a value they cannot take\n'
       '// (a number out of range, a flag that is not one) leaves the default.\n'
       'static unsigned long handheld_value(const char *name, unsigned long fallback, unsigned long low, unsigned long high,\n'
       '                                    int (*parse)(const char *, config_size, unsigned long *))\n{\n'
       '    const char *v = port_config_host_getenv(name);\n    unsigned long n;\n'
       '    return v != 0 && parse(v, length_of(v), &n) && n >= low && n <= high ? n : fallback;\n}\n'
       'static int handheld_flag_of(const char *text, config_size length, unsigned long *out)\n{\n'
       '    const int on = flag_of(text, length);\n    *out = (unsigned long)on;\n    return on >= 0;\n}\n'
       '#define HANDHELD_SETTING(type, function, value)                                                     \\\n'
       '    PORT_MS_ABI type function(void)                                                                 \\\n'
       '    {                                                                                               \\\n'
       '        static type cached;                                                                         \\\n'
       '        static volatile int read;                                                                   \\\n'
       '        if (!read) {                                                                                \\\n'
       '            cached = (value);                                                                       \\\n'
       '            read = 1;                                                                               \\\n'
       '        }                                                                                           \\\n'
       '        return cached;                                                                              \\\n'
       '    }\n'
       'HANDHELD_SETTING(int, port_config_render_tier, (int)handheld_value("HALO3_RENDER_TIER", 1, 1, 4, number_of))\n'
       'HANDHELD_SETTING(int, port_config_motion_blur, (int)handheld_value("HALO3_MOTION_BLUR", 1, 0, 1, handheld_flag_of))\n'
       '// HALO3_OBJECT_PIXELS: objects at least this wide in a picture of 360 lines stay, whatever the scales above say (up to\n'
       '// the game\'s own distance; 0: off). HALO3_CINEMATIC_PIXELS: the same in cutscenes. Crates, weapons, equipment and\n'
       '// other small things, of which there are many, stay from three times the width.\n'
       'HANDHELD_SETTING(int, port_config_play_pixels, (int)handheld_value("HALO3_OBJECT_PIXELS", 12, 0, 200, number_of))\n'
       'HANDHELD_SETTING(int, port_config_cinematic_pixels, (int)handheld_value("HALO3_CINEMATIC_PIXELS", 8, 0, 200, number_of))\n'
       '// HALO3_OBJECT_TYPES: the object types that rule is for, a bit each (1 characters, 2 vehicles, 64 scenery, 128\n'
       '// machines, 1024 crates, 4096 giants ...; 65536: also those without a distance of their own)\n'
       'HANDHELD_SETTING(int, port_config_object_types, (int)handheld_value("HALO3_OBJECT_TYPES", 131071, 0, 131071, number_of))\n'
       'PORT_MS_ABI float port_config_object_pixels(int cinematic, int object_type, int has_distance)\n{\n'
       '    if ((unsigned)object_type >= 16u || (port_config_object_types() & (1 << object_type)) == 0 ||\n'
       '        (!has_distance && (port_config_object_types() & 65536) == 0))\n'
       '        return 0.0f;\n'
       '    // characters, vehicles, scenery, machines and giants; (the projected sizes are in lines of 720)\n'
       '    const int large = object_type == 0 || object_type == 1 || object_type == 6 || object_type == 7 || object_type == 12;\n'
       '    return (float)(cinematic ? port_config_cinematic_pixels() : port_config_play_pixels()) * (large ? 2.0f : 6.0f);\n}\n'
       '// HALO3_MESH_CULL (1: mesh draws take only the triangles that can reach the picture; 0: all; 2: all, and the choice\n'
       '// is only recorded): mesh_cull.h\n'
       'HANDHELD_SETTING(int, port_config_mesh_cull, (int)handheld_value("HALO3_MESH_CULL", 1, 0, 2, number_of))\n'
       '// HALO3_MESH_LOD (hundredths of a pixel, 100 = one pixel; 0: off): the detail a small mesh keeps (mesh_cull.h)\n'
       'HANDHELD_SETTING(float, port_config_mesh_lod, (float)handheld_value("HALO3_MESH_LOD", 100, 0, 400, number_of) / 100.0f)\n'
       '// HALO3_PART_PIXELS (0: off, the default: no gain measured in the Covenant\'s opening, batch99): a part of a model\n'
       '// whose box diagonal is smaller than this many pixels on the screen is not drawn (mesh_cull.h)\n'
       'HANDHELD_SETTING(float, port_config_part_pixels, (float)handheld_value("HALO3_PART_PIXELS", 0, 0, 5000, decimal_of) / 100.0f)\n'
       'HANDHELD_SETTING(int, port_config_particles, (int)handheld_value("HALO3_PARTICLES", 1, 0, 2, number_of))\n'
       'HANDHELD_SETTING(int, port_config_particle_budget, (int)handheld_value("HALO3_PARTICLE_BUDGET", 320, 32, 4096, number_of))\n'
       '// HALO3_FP_PARTICLE_SPEED=0..1: the speed of first-person additive particles in the CPU simulation (the muzzle\n'
       '// flash; 1: as authored, the flash reaching out of the barrel)\n'
       'HANDHELD_SETTING(float, port_config_fp_particle_speed,\n'
       '                 (float)handheld_value("HALO3_FP_PARTICLE_SPEED", 100, 0, 100, decimal_of) / 100.0f)\n'
       '// HALO3_PARTICLE_LOG=1: each particle definition the CPU simulation meets, logged once (billboard style, flags,\n'
       '// center offset, motion blur scales: what the handheld billboard shader has to honour)\n'
       'HANDHELD_SETTING(int, port_config_particle_log, (int)handheld_value("HALO3_PARTICLE_LOG", 0, 0, 1, handheld_flag_of))\n'
       '// HALO3_PARTICLE_STREAK=0..400: how much of its travel this frame a parallel-to-direction sprite streaks back\n'
       '// over in the CPU simulation (percent; 100: all, the GPU path\'s motion blur)\n'
       'HANDHELD_SETTING(float, port_config_particle_streak,\n'
       '                 (float)handheld_value("HALO3_PARTICLE_STREAK", 100, 0, 400, decimal_of) / 100.0f)\n'
       '// HALO3_CONTRAILS=0: no contrails spawned (diagnostics: what the CPU particle path, which has none, lacks)\n'
       'HANDHELD_SETTING(int, port_config_contrails, (int)handheld_value("HALO3_CONTRAILS", 1, 0, 1, handheld_flag_of))\n'
       'HANDHELD_SETTING(int, port_config_optional_resources,\n'
       '                 (int)handheld_value("HALO3_OPTIONAL_RESOURCES", 1, 0, 1, handheld_flag_of))\n'
       'HANDHELD_SETTING(float, port_config_detail_scale,\n'
       '                 (float)handheld_value("HALO3_DETAIL_SCALE", 100, 10, 100, decimal_of) / 100.0f)\n'
       '// The detail scale\'s parts (0.05..1, default: the detail scale): HALO3_LOD_SCALE the LOD switch distances alone\n'
       '// (fades keep theirs); HALO3_DECORATOR_SCALE / INSTANCE_SCALE / OBJECT_SCALE one of its fades alone: decorators\n'
       '// (grass), instanced geometry (the jungle\'s ferns, the Covenant\'s pines), objects\n'
       'static float detail_part_of(const char *name)\n'
       '{\n'
       '    return (float)handheld_value(name, (unsigned long)(port_config_detail_scale() * 100.0f + 0.5f), 5, 100,\n'
       '                                 decimal_of) / 100.0f;\n'
       '}\n'
       'HANDHELD_SETTING(float, port_config_lod_scale, detail_part_of("HALO3_LOD_SCALE"))\n'
       'HANDHELD_SETTING(float, port_config_decorator_scale, detail_part_of("HALO3_DECORATOR_SCALE"))\n'
       'HANDHELD_SETTING(float, port_config_instance_scale, detail_part_of("HALO3_INSTANCE_SCALE"))\n'
       'HANDHELD_SETTING(float, port_config_object_scale, detail_part_of("HALO3_OBJECT_SCALE"))\n'
       '// HALO3_INSTANCE_NEAR (world units, 0: off): instanced geometry this near keeps its full fade range\n'
       'HANDHELD_SETTING(float, port_config_instance_near,\n'
       '                 (float)handheld_value("HALO3_INSTANCE_NEAR", 0, 0, 100000, decimal_of) / 100.0f)\n'
       '// HALO3_FOV_SCALE (0: auto diagonal-FOV match for narrow/1:1 displays; 1.0: vanilla; e.g. 1.35..1.50)\n'
       'HANDHELD_SETTING(float, port_config_fov_scale,\n'
       '                 (float)handheld_value("HALO3_FOV_SCALE", 0, 0, 200, decimal_of) / 100.0f)\n'
       '// HALO3_HUD_FULL_HEIGHT (1: anchor HUD to full vertical safe bounds on square/narrow displays without stretching icons)\n'
       'HANDHELD_SETTING(int, port_config_hud_full_height,\n'
       '                 (int)handheld_value("HALO3_HUD_FULL_HEIGHT", 1, 0, 1, handheld_flag_of))\n'
       '// HALO3_ACTOR_SCALE (0.45: draw distance scale for bipeds, vehicles, and giants — 5x farther than Stage 36 0.09 without drawing hidden actors 200m away)\n'
       'HANDHELD_SETTING(float, port_config_actor_scale,\n'
       '                 (float)handheld_value("HALO3_ACTOR_SCALE", 45, 5, 100, decimal_of) / 100.0f)\n'
       '// HALO3_MENU_4X3 (1: use Halo 3 640x480 4:3 menu layouts on narrow/1:1 displays instead of 1152x640 widescreen)\n'
       'HANDHELD_SETTING(int, port_config_menu_4x3,\n'
       '                 (int)handheld_value("HALO3_MENU_4X3", 1, 0, 1, handheld_flag_of))\n'
       '// HALO3_SHADOW_DISTANCE_SCALE (1.0: vanilla; >1.0 e.g. 2.0: smoothly fade dynamic shadows nearer to save heavy-combat GPU)\n'
       'HANDHELD_SETTING(float, port_config_shadow_distance_scale,\n'
       '                 (float)handheld_value("HALO3_SHADOW_DISTANCE_SCALE", 100, 50, 500, decimal_of) / 100.0f)\n'))
# 1:1 / narrow display menu readability + native 2x HD font rasterization + 44 MB HD atlas RAM savings:
# - Use Bungie's 640x480 (4:3) menu layout on square/narrow displays (HALO3_MENU_4X3=1) so menus aren't shrunk by 1152px width.
# - Rasterize TrueType HD font glyphs at HALO3_UI_RES_SCALE (2x = 640x640 / 720x720) in port_hd_place_glyph.
# - Shrink g_hd_atlas from 2048x2048 (16 MB CPU + 16 MB GPU) to 1024x512 (2 MB CPU + 2 MB GPU) and keep g_sdf_atlas
#   lazy instead of reserving 16 MB unused at boot -> instant 44 MB RAM+VRAM savings on 972 MB H700.
patch('tu/interfacelibxbox/interface_constants.cpp',
      ('#include "interface/user_interface_shared_globals.h"\n',
       '#include "interface/user_interface_shared_globals.h"\n#if !defined(_XBOX) || defined(__clang__)\n'
       'extern "C" int __cdecl port_config_menu_4x3(void); // HALO3_MENU_4X3 (patch_arm64.py)\n#endif\n'),
      ('    if (rasterizer_main_get_video_mode()->fIsWideScreen != 0)\n        return result;\n',
       '    if (rasterizer_main_get_video_mode()->fIsWideScreen != 0) {\n'
       '        if (port_config_menu_4x3() != 0 &&\n'
       '            c_rasterizer::render_globals.width > 0 && c_rasterizer::render_globals.height > 0 &&\n'
       '            c_rasterizer::render_globals.width * 10 < c_rasterizer::render_globals.height * 14)\n'
       '            return _authored_ui_aspect_ratio_sixteen_by_nine; // k_authored_ui_dimensions[1] = {640, 480}\n'
       '        return result;\n'
       '    }\n'))
patch('tu/interfacelibxbox/user_interface_window_manager.cpp',
      ('#include "tag_files/string_ids.h"\n',
       '#include "tag_files/string_ids.h"\n#if !defined(_XBOX) || defined(__clang__)\n'
       'extern "C" void __cdecl port_vk_set_ui_menu_active(int active); // HALO3_UI_RES_SCALE=menu (patch_arm64.py)\n#endif\n'),
      ('        window_manager_update_sound_fade(fade_state, current_milliseconds);\n',
       '#if !defined(_XBOX) || defined(__clang__)\n'
       '        {\n'
       '            bool hi_ui = window_game_is_ui_shell();\n'
       '            if (!hi_ui) {\n'
       '                for (long wi = 0; wi < k_number_of_windows && !hi_ui; wi++) {\n'
       '                    for (long si = 0; si < screenCount(screen_stacks, (e_window_index)wi); si++) {\n'
       '                        if (screen_stacks->m_screens[wi][si]->should_render(0)) {\n'
       '                            hi_ui = true;\n'
       '                            break;\n'
       '                        }\n'
       '                    }\n'
       '                }\n'
       '            }\n'
       '            port_vk_set_ui_menu_active(hi_ui ? 1 : 0);\n'
       '        }\n'
       '#endif\n'
       '        window_manager_update_sound_fade(fade_state, current_milliseconds);\n'))
patch('tu/graphicslibxbox/rasterizer_text.cpp',
      ('D3DTexture *port_hd_place_glyph(int slot, float screen_scale, real_rectangle2d *position,\n',
       'extern "C" unsigned int port_vk_ui_res_scale(void);\n'
       'D3DTexture *port_hd_place_glyph(int slot, float screen_scale, real_rectangle2d *position,\n'),
      ('    const float px = retail.strike_size * screen_scale;\n',
       '    const unsigned int ui_scale = port_vk_ui_res_scale();\n'
       '    const float px = retail.strike_size * screen_scale * (ui_scale > 1u ? (float)ui_scale : 1.0f);\n'))
patch('port/probe/extra/guide_ingame_ui.cpp',
      ('const int k_hd_atlas_width = 2048;\nconst int k_hd_atlas_height = 2048;\n',
       'const int k_hd_atlas_width = 1024;\nconst int k_hd_atlas_height = 512;\n'),
      ('void port_ui_hd_text_reserve_atlases()\n{\n    // At shell start, before maps fill the memory below 4 GB; drawing packs glyphs in later.\n    create_hd_atlas_texture(g_hd_atlas, "HD");\n    create_hd_atlas_texture(g_sdf_atlas, "SDF");\n}\n',
       'void port_ui_hd_text_reserve_atlases()\n{\n    // At shell start, before maps fill the memory below 4 GB; SDF stays lazy to save 16 MB on 1 GB handhelds.\n    create_hd_atlas_texture(g_hd_atlas, "HD");\n}\n'))
# 1:1 / narrow display polish (e.g. RG CubeXX 720x720 at 360x360):
# - Diagonal-FOV match against 16:9 so square screens avoid 42.5-deg tunnel vision (giving ~58.6 deg H x V) while
#   keeping frustum culling, shadows, zoom scopes, and first-person weapon scaling consistent.
# - Anchor the in-game HUD to the full vertical safe area while scaling virtual height proportionally so icons,
#   reticles, and the motion tracker keep exact 1:1 pixel aspect ratio without floating 25% inward.
patch('tu/graphicslibxbox/render_view.cpp',
      ('#include <ppcintrinsics.h>\n',
       '#include <ppcintrinsics.h>\n#if !defined(_XBOX) || defined(__clang__)\n'
       'extern "C" float __cdecl port_config_fov_scale(void); // HALO3_FOV_SCALE (patch_arm64.py)\n'
       'extern "C" double __cdecl sqrt(double);\n#endif\n'),
      ('        camera->vertical_field_of_view *= field_of_view_scale;\n'
       '        camera->field_of_view_scale *= field_of_view_scale;\n',
       '        camera->vertical_field_of_view *= field_of_view_scale;\n'
       '        camera->field_of_view_scale *= field_of_view_scale;\n'
       '#if !defined(_XBOX) || defined(__clang__)\n'
       '        {\n'
       '            const float disp_w = (float)c_rasterizer::render_globals.width;\n'
       '            const float disp_h = (float)c_rasterizer::render_globals.height;\n'
       '            const float disp_aspect = (disp_h > 0.0f) ? (disp_w / disp_h) : (16.0f / 9.0f);\n'
       '            const float fov_scale = port_config_fov_scale();\n'
       '            const float mult = fov_scale > 0.0f ? fov_scale\n'
       '                : (disp_aspect > 0.1f && disp_aspect < 1.5f\n'
       '                   ? 2.040229f / (float)sqrt((double)(disp_aspect * disp_aspect + 1.0f)) : 1.0f);\n'
       '            if (mult != 1.0f) {\n'
       '                float v = 2.0f * arctangent(render_view_tangent(0.5f * camera->vertical_field_of_view) * mult, 1.0f);\n'
       '                if (v > 2.2f)\n'
       '                    v = 2.2f;\n'
       '                camera->vertical_field_of_view = v;\n'
       '            }\n'
       '        }\n'
       '#endif\n'))
patch('tu/interfacelibxbox/chud.cpp',
      ('#include "../../port/sdk/runtime/port_config.h"\n',
       '#include "../../port/sdk/runtime/port_config.h"\n#if !defined(_XBOX) || defined(__clang__)\n'
       'extern "C" int __cdecl port_config_hud_full_height(void); // HALO3_HUD_FULL_HEIGHT (patch_arm64.py)\n#endif\n'),
      ('    g_chud_draw_globals.pixel_bounds = rasterizer_camera->window_title_safe_pixel_bounds;\n',
       '    g_chud_draw_globals.pixel_bounds = rasterizer_camera->window_title_safe_pixel_bounds;\n'
       '#if !defined(_XBOX) || defined(__clang__)\n'
       '    if (port_config_hud_full_height() != 0 && view->window_count <= 1) {\n'
       '        const short win_w = rasterizer_camera->window_pixel_bounds.x1 - rasterizer_camera->window_pixel_bounds.x0;\n'
       '        const short win_h = rasterizer_camera->window_pixel_bounds.y1 - rasterizer_camera->window_pixel_bounds.y0;\n'
       '        if (win_w > 0 && win_h > 0 && (float)win_w < (float)win_h * 1.5f) {\n'
       '            const short pad_x = g_chud_draw_globals.pixel_bounds.x0 - rasterizer_camera->window_pixel_bounds.x0;\n'
       '            const short pad_y = pad_x > 0 ? pad_x : (short)(win_h / 20);\n'
       '            g_chud_draw_globals.pixel_bounds.y0 = rasterizer_camera->window_pixel_bounds.y0 + pad_y;\n'
       '            g_chud_draw_globals.pixel_bounds.y1 = rasterizer_camera->window_pixel_bounds.y1 - pad_y;\n'
       '        }\n'
       '    }\n'
       '#endif\n'),
      ('    g_chud_draw_globals.curvature_amount = curved_hud ? 0.0f : persistent_user_data->curvature_amount;\n',
       '#if !defined(_XBOX) || defined(__clang__)\n'
       '    if (port_config_hud_full_height() != 0 && view->window_count <= 1) {\n'
       '        const float pb_w = (float)(g_chud_draw_globals.pixel_bounds.x1 - g_chud_draw_globals.pixel_bounds.x0);\n'
       '        const float pb_h = (float)(g_chud_draw_globals.pixel_bounds.y1 - g_chud_draw_globals.pixel_bounds.y0);\n'
       '        if (pb_w > 0.0f && pb_h > 0.0f && pb_w < pb_h * 1.5f) {\n'
       '            const float authored_height = g_chud_draw_globals.height;\n'
       '            g_chud_draw_globals.height = g_chud_draw_globals.width * (pb_h / pb_w);\n'
       '            // The motion sensor draws its blips around the layout\'s origin, a fixed point in the authored\n'
       '            // virtual height, while its widget hangs from the bottom edge (bottom-left anchor): move the origin\n'
       '            // down with that edge, or the blips float above the tracker.\n'
       '            if (g_chud_draw_globals.origin.y > authored_height * 0.5f)\n'
       '                g_chud_draw_globals.origin.y += g_chud_draw_globals.height - authored_height;\n'
       '        }\n'
       '    }\n'
       '#endif\n'
       '    g_chud_draw_globals.curvature_amount = curved_hud ? 0.0f : persistent_user_data->curvature_amount;\n'))
patch('tu/graphicslibxbox/render_cameras.cpp',
      ('#include "../../port/sdk/runtime/port_config.h"\n',
       '#include "../../port/sdk/runtime/port_config.h"\n#if !defined(_XBOX) || defined(__clang__)\n'
       'extern "C" int __cdecl port_config_hud_full_height(void); // HALO3_HUD_FULL_HEIGHT (patch_arm64.py)\n#endif\n'),
      ('        m_aspect_ratio = g_chud_draw_globals.curvature_info->aspect_ratio;\n',
       '        m_aspect_ratio = g_chud_draw_globals.curvature_info->aspect_ratio;\n'
       '#if !defined(_XBOX) || defined(__clang__)\n'
       '        if (port_config_hud_full_height() != 0) {\n'
       '            const float pb_w = (float)(g_chud_draw_globals.pixel_bounds.x1 - g_chud_draw_globals.pixel_bounds.x0);\n'
       '            const float pb_h = (float)(g_chud_draw_globals.pixel_bounds.y1 - g_chud_draw_globals.pixel_bounds.y0);\n'
       '            if (pb_w > 0.0f && pb_h > 0.0f && pb_w < pb_h * 1.5f)\n'
       '                m_aspect_ratio = pb_w / pb_h;\n'
       '        }\n'
       '#endif\n'))
patch('tu/graphicslibxbox/render_objects_static_lighting.cpp',
      ('    if (parameters.fade_start_distance > 0.0f && parameters.disappear_distance - parameters.fade_start_distance >\n'
       '        0.0001f) {\n',
       '#if !defined(_XBOX) || defined(__clang__)\n    const float whole_distance = parameters.disappear_distance;\n#endif\n'
       '    if (parameters.fade_start_distance > 0.0f && parameters.disappear_distance - parameters.fade_start_distance >\n'
       '        0.0001f) {\n'),
      ('#include "render/render_static_lighting_storage.h"\n',
       '#include "render/render_static_lighting_storage.h"\n#if !defined(_XBOX) || defined(__clang__)\n'
       'extern "C" float __cdecl port_config_object_pixels(int cinematic, int object_type, int has_distance); // HALO3_OBJECT_PIXELS / HALO3_CINEMATIC_PIXELS\n'
       'extern "C" float __cdecl port_config_actor_scale(void); // HALO3_ACTOR_SCALE (patch_arm64.py)\n'
       'extern "C" float __cdecl port_config_shadow_distance_scale(void); // HALO3_SHADOW_DISTANCE_SCALE (patch_arm64.py)\n#endif\n'),
      ('        } else {\n'
       '            scale = PIN(g_player_render_tuning.distance_scale, 0.001f, 1.0f);\n'
       '        }\n'
       '        parameters.disappear_distance *= scale;\n'
       '        parameters.fade_start_distance *= scale;\n'
       '        parameters.lod_distance *= scale;\n',
       '        } else {\n'
       '            scale = PIN(g_player_render_tuning.distance_scale, 0.001f, 1.0f);\n'
       '        }\n'
       '#if !defined(_XBOX) || defined(__clang__)\n'
       '        const float lod_scale = scale;\n'
       '        if (object_type == 0 || object_type == 1 || object_type == 12) {\n'
       '            const float actor_scale = port_config_actor_scale();\n'
       '            if (actor_scale > scale)\n'
       '                scale = actor_scale;\n'
       '        }\n'
       '#endif\n'
       '        parameters.disappear_distance *= scale;\n'
       '        parameters.fade_start_distance *= scale;\n'
       '#if !defined(_XBOX) || defined(__clang__)\n'
       '        parameters.lod_distance *= lod_scale;\n'
       '#else\n'
       '        parameters.lod_distance *= scale;\n'
       '#endif\n'),
      ('    float shadow_distance = g_shadow_fade_distance_scale * distance;\n',
       '#if !defined(_XBOX) || defined(__clang__)\n'
       '    float shadow_distance = g_shadow_fade_distance_scale * port_config_shadow_distance_scale() * distance;\n'
       '#else\n'
       '    float shadow_distance = g_shadow_fade_distance_scale * distance;\n'
       '#endif\n'),
      ('    // Extend the object fades after computing the shadow alpha at the real distance.\n'
       '    const float draw_distance_scale = port_config_draw_distance();\n'
       '    distance /= draw_distance_scale;\n',
       '    // Extend the object fades after computing the shadow alpha at the real distance.\n'
       '    float draw_distance_scale = port_config_draw_distance();\n'
       '    if (draw_distance_scale < 1.0f && (object_type == 0 || object_type == 1 || object_type == 12))\n'
       '        draw_distance_scale = 1.0f;\n'
       '    distance /= draw_distance_scale;\n'
       '    // The shortened distances may not take what is still large in the picture (a Pelican, a wall of crates): an object\n'
       '    // goes only where it is that many pixels wide, or at its own distance.\n'
       '    const float least_pixels = port_config_object_pixels(\n'
       '        render_objects_static_lighting_fade_cinematic(), (int)object_type, fade_end > 0.0f);\n'
       '    if (least_pixels > 0.0f && fade_end > 0.0f) {\n'
       '        const float reach = MIN(distance * render_camera_compute_projected_diameter(\n'
       '            &c_player_view::get_current()->render_projection_state, &object->bounding_center, bounding_radius) /\n'
       '            least_pixels, whole_distance / draw_distance_scale);\n'
       '        if (reach > fade_end) {\n'
       '            fade_start *= reach / fade_end;\n'
       '            fade_end = reach;\n'
       '        }\n'
       '    }\n'
       '    if (least_pixels > 0.0f) // (those without a distance fade at 30 pixels)\n'
       '        draw_distance_scale = MAX(draw_distance_scale, MIN(30.0f / least_pixels, 1.0f));\n'))
# Smooth decorator (grass/ground foliage) fade when HALO3_DECORATOR_SCALE or HALO3_DRAW_DISTANCE shrinks draw distance:
# widen the vertex-shader fade ramp (fade_start <= 0.35 * fade_end) and disable early_cull_fraction so whole decorator
# patches never pop in or out abruptly before every grass blade fades smoothly into the ground.
patch('tu/graphicslibxbox/render_structure.cpp',
      ('            const float fade_start = set->fade_start * pixel_scale;\n'
       '            const float fade_end = set->fade_end * pixel_scale;\n'
       '            const float radius = group.instance_shader_parameters.l;\n'
       '            if (distance3d(&group.bounding_center, &camera_position) > (1.0f - set->early_cull_fraction) * (radius + fade_end))\n'
       '                continue;\n',
       '            const float fade_end = set->fade_end * pixel_scale;\n'
       '            float fade_start = set->fade_start * pixel_scale;\n'
       '            const float radius = group.instance_shader_parameters.l;\n'
       '            const float cull_dist = pixel_scale < 0.99f ? (radius + fade_end)\n'
       '                : (1.0f - set->early_cull_fraction) * (radius + fade_end);\n'
       '            if (pixel_scale < 0.99f && fade_start > fade_end * 0.35f)\n'
       '                fade_start = fade_end * 0.35f;\n'
       '            if (distance3d(&group.bounding_center, &camera_position) > cull_dist)\n'
       '                continue;\n'))
# HALO3_INSTANCE_SCALE fades instances by screen size; replace the abrupt step at HALO3_INSTANCE_NEAR with a smooth
# cubic transition from 1.0 (full foliage within near_units) down to scale over (near_units*2 + 8) world units so
# ferns, bushes, and trees fade smoothly via Halo 3's alpha fade instead of popping abruptly in front of the player.
patch('tu/blamlibxbox/visibility_collection_structure.cpp',
      ('#include <ppcintrinsics.h>\n',
       '#include <ppcintrinsics.h>\n#if !defined(_XBOX) || defined(__clang__)\n'
       'extern "C" float __cdecl port_config_instance_near(void); // HALO3_INSTANCE_NEAR (patch_arm64.py)\n'
       'extern "C" double __cdecl sqrt(double);\n#endif\n'),
      ('   diameter=(long)((float)diameter*scale);\n',
       '#if !defined(_XBOX) || defined(__clang__)\n'
       '   const float near_units=port_config_instance_near();\n'
       '   float eff_scale=scale;\n'
       '   if(near_units>0.0f){\n'
       '    const real_point3d *eye=&view->render_camera_state.position;\n'
       '    const float dx=geometry->world_bounding_sphere_center.x-eye->x,dy=geometry->world_bounding_sphere_center.y-eye->y,\n'
       '                dz=geometry->world_bounding_sphere_center.z-eye->z;\n'
       '    const float dist2=dx*dx+dy*dy+dz*dz,reach=near_units+geometry->world_bounding_sphere_radius;\n'
       '    if(dist2<=reach*reach){\n'
       '     eff_scale=1.0f;\n'
       '    }else{\n'
       '     const float blend=near_units*2.0f+8.0f,far_r=reach+blend;\n'
       '     if(dist2<far_r*far_r){\n'
       '      float t=((float)sqrt((double)dist2)-reach)/blend;\n'
       '      t=t*t*(3.0f-2.0f*t);\n'
       '      eff_scale=1.0f+(scale-1.0f)*t;\n'
       '     }\n'
       '    }\n'
       '   }\n'
       '   diameter=(long)((float)diameter*eff_scale);\n'
       '#else\n'
       '   diameter=(long)((float)diameter*scale);\n'
       '#endif\n'))
patch('tu/blamlibxbox/main_render.cpp',
      ('extern "C" int __cdecl port_config_splitscreen_full_quality(void);\n#endif\n',
       'extern "C" int __cdecl port_config_splitscreen_full_quality(void);\n'
       'extern "C" int __cdecl port_config_render_tier(void); // HALO3_RENDER_TIER (patch_arm64.py, handheld detail)\n'
       'extern "C" float __cdecl port_config_detail_scale(void); // HALO3_DETAIL_SCALE (ditto)\n'
       'extern "C" float __cdecl port_config_lod_scale(void); // HALO3_LOD_SCALE (ditto)\n'
       'extern "C" float __cdecl port_config_decorator_scale(void); // HALO3_DECORATOR_SCALE (ditto)\n'
       'extern "C" float __cdecl port_config_instance_scale(void); // HALO3_INSTANCE_SCALE (ditto)\n'
       'extern "C" float __cdecl port_config_object_scale(void); // HALO3_OBJECT_SCALE (ditto)\n'
       'extern "C" int __cdecl port_config_particles(void); // HALO3_PARTICLES (ditto)\n#endif\n'),
      # HALO3_PARTICLES=0: skip GPU particles completely. HALO3_PARTICLES=2: Halo CE-style CPU particles (zero compute
      # shaders; c_contrail_gpu::spawn_all + particle_block_frame_advance_all run on CPU, contrail/light_volume stay off).
      ('    c_particle_emitter_gpu::spawn_all();\n    c_particle_emitter_gpu::frame_advance_all(elapsed);\n',
       '#if !defined(_XBOX) || defined(__clang__)\n    if (port_config_particles() == 1) {\n#endif\n'
       '    c_particle_emitter_gpu::spawn_all();\n    c_particle_emitter_gpu::frame_advance_all(elapsed);\n'
       '#if !defined(_XBOX) || defined(__clang__)\n    }\n#endif\n'),
      ('    c_contrail_gpu::spawn_all();\n    particle_block_frame_advance_all(elapsed);\n',
       '#if !defined(_XBOX) || defined(__clang__)\n    if (port_config_particles() != 0) {\n#endif\n'
       '    c_contrail_gpu::spawn_all();\n    particle_block_frame_advance_all(elapsed);\n'
       '#if !defined(_XBOX) || defined(__clang__)\n    }\n#endif\n'),
      ('    const s_player_tuning *tuning = &g_game_tuning_players[player_count - 1];\n',
       '#if !defined(_XBOX) || defined(__clang__)\n    if (port_config_render_tier() > player_count)\n'
       '        player_count = port_config_render_tier();\n#endif\n'
       '    const s_player_tuning *tuning = &g_game_tuning_players[player_count - 1];\n'),
      ('    memcpy(&main_render_timing_settings(), tuning, sizeof(*tuning));\n}\n',
       '    memcpy(&main_render_timing_settings(), tuning, sizeof(*tuning));\n'
       '#if !defined(_XBOX) || defined(__clang__)\n'
       '    // HALO3_DETAIL_SCALE (patch_arm64.py, handheld detail): fades and LOD switches nearer\n'
       '    // HALO3_LOD_SCALE: the LOD switches alone (models drop detail sooner, nothing fades out sooner);\n'
       '    // HALO3_DECORATOR_SCALE / INSTANCE_SCALE / OBJECT_SCALE: one fade alone\n'
       '    const float lod = port_config_lod_scale(), decorators = port_config_decorator_scale(),\n'
       '                instances = port_config_instance_scale(), objects = port_config_object_scale();\n'
       '    if (lod < 1.0f || decorators < 1.0f || instances < 1.0f || objects < 1.0f) {\n'
       '        s_player_tuning &settings = *(s_player_tuning *)&main_render_timing_settings();\n'
       '        settings.decorator_distance_scale *= decorators;\n'
       '        settings.instance_fade_scale *= instances;\n'
       '        settings.distance_scale *= objects;\n'
       '        settings.lod_distance_scale *= lod;\n'
       '    }\n#endif\n}\n'))
patch('tu/graphicslibxbox/render_lightmap_shadows.cpp',
      ('bool g_motion_blur_enabled = true;\n',
       'bool g_motion_blur_enabled = true;\n#if !defined(_XBOX) || defined(__clang__)\n'
       'extern "C" int __cdecl port_config_motion_blur(void); // HALO3_MOTION_BLUR (patch_arm64.py, handheld detail)\n#endif\n'),
      ('    g_motion_blur_enabled = g_effect_render_globals->render_unknown0;\n',
       '#if !defined(_XBOX) || defined(__clang__)\n'
       '    g_motion_blur_enabled = g_effect_render_globals->render_unknown0 && port_config_motion_blur() != 0;\n'
       '#else\n    g_motion_blur_enabled = g_effect_render_globals->render_unknown0;\n#endif\n'))
patch('tu/blamlibxbox/particle_system.cpp',
      ('__forceinline void c_particle_emitter_gpu::initialize_for_map() {\n'
       '    initialize_shaders();\n'
       '    g_particle_block_queue_system.current->count = 0;\n'
       '    g_particle_block_queue_system.next->count = 0;\n'
       '    data_make_valid(g_particle_gpu_block_data);\n'
       '    data_make_valid((s_data_array *)g_particle_emitter_gpu_data);\n',
       '#if !defined(_XBOX) || defined(__clang__)\n'
       'extern "C" int __cdecl port_config_particles(void); // HALO3_PARTICLES (patch_arm64.py, handheld detail)\n#endif\n'
       '__forceinline void c_particle_emitter_gpu::initialize_for_map() {\n'
       '    initialize_shaders();\n'
       '    g_particle_block_queue_system.current->count = 0;\n'
       '    g_particle_block_queue_system.next->count = 0;\n'
       '    data_make_valid(g_particle_gpu_block_data);\n'
       '#if !defined(_XBOX) || defined(__clang__)\n'
       '    // Mali-G31 GL_MAX_TEXTURE_BUFFER_SIZE is 65536 R32UI texels (262144 bytes = 3276 particles @ 80B).\n'
       '    // Cap GPU particle row pool at 200 rows (3200 slots = 256000 bytes < 262144) so slots never wrap out of view.\n'
       '    if (port_config_particles() == 2 && ((s_data_array *)g_particle_emitter_gpu_data)->maximum_count > 200)\n'
       '        ((s_data_array *)g_particle_emitter_gpu_data)->maximum_count = 200;\n#endif\n'
       '    data_make_valid((s_data_array *)g_particle_emitter_gpu_data);\n'),
      ('extern "C" void particle_system_render(c_particle_system *system, long user_index, bool first_person, long pass)\n{\n',
       'extern "C" void particle_system_render(c_particle_system *system, long user_index, bool first_person, long pass)\n{\n'
       '#if !defined(_XBOX) || defined(__clang__)\n    if (port_config_particles() == 0 || (port_config_particles() == 2 && pass == 2))\n        return;\n#endif\n'))
# Halo CE-style CPU particle simulator (HALO3_PARTICLES=2, zero compute shaders):
# Replaces Xbox 360's 7,497-line particle_update & 1,722-line particle_spawn memexport compute shaders with native CPU
# simulation (~0.05 ms/frame on Cortex-A53) driving Bungie's real particle textures & blend states through a 55-line
# billboard VS (handheld_particle_vs_main in gles_backend.cpp).
patch('include/effects/editable_property.h',
      ('    __forceinline bool is_constant_over_time() const { return (m_flags & 0x80) != 0; }\n',
       '    __forceinline bool is_constant_over_time() const { return (m_flags & 0x80) != 0; }\n'
       '    template<class T> __forceinline void evaluate_color(const T *states, real_rgb_color *out) const\n'
       '    {\n'
       '        if (m_function.m_data.size > 0 && m_function.m_data.address != 0) {\n'
       '            m_function.evaluate_color(states->get_state_value(m_input), states->get_state_value(m_range), out);\n'
       '        } else {\n'
       '            out->red = 1.0f; out->green = 1.0f; out->blue = 1.0f;\n'
       '        }\n'
       '    }\n'))
patch('include/effects/particle_emitter_definitions.h',
      ('    __forceinline unsigned long get_used_particle_states() const { return m_used_particle_states; }\n',
       '    __forceinline unsigned long get_used_particle_states() const { return m_used_particle_states; }\n'
       '    __forceinline const c_editable_property<c_particle_state_list> &get_particle_size() const { return m_particle_size; }\n'
       '    __forceinline const c_editable_property<c_particle_state_list> &get_particle_scale() const { return m_particle_scale; }\n'
       '    __forceinline const c_editable_property<c_particle_state_list> &get_particle_tint() const { return m_particle_tint; }\n'
       '    __forceinline const c_editable_property<c_particle_state_list> &get_particle_alpha() const { return m_particle_alpha; }\n'
       '    __forceinline const c_editable_property<c_particle_state_list> &get_particle_alpha_black_point() const { return m_particle_alpha_black_point; }\n'
       '    __forceinline const c_editable_property<c_particle_state_list> &get_particle_rotation() const { return m_particle_rotation; }\n'))
patch('tu/graphicslibxbox/contrail_gpu.cpp',
      ('void c_contrail_gpu::spawn_all()\n{\n    particle_block_queue_system &frames = g_particle_block_queue_system;\n',
       '#if !defined(_XBOX) || defined(__clang__)\n'
       'extern "C" int __cdecl port_config_particles(void);\n'
       'extern "C" int __cdecl port_config_contrails(void);\n#endif\n'
       'void c_contrail_gpu::spawn_all()\n{\n    particle_block_queue_system &frames = g_particle_block_queue_system;\n'
       '#if !defined(_XBOX) || defined(__clang__)\n'
       '    if (port_config_particles() == 2 || port_config_contrails() == 0) { frames.next->count = 0; frames.current->count = 0; return; }\n#endif\n'))
patch('tu/graphicslibxbox/particle_block.cpp',
      ('extern "C" void particle_block_frame_advance_all(float dt)\n{\n',
       '#if !defined(_XBOX) || defined(__clang__)\n'
       'extern "C" int __cdecl port_config_particles(void);\n'
       'extern "C" int __cdecl port_config_particle_budget(void);\n'
       'extern "C" float __cdecl port_config_fp_particle_speed(void);\n'
       'extern "C" int __cdecl port_config_particle_log(void);\n'
       'extern "C" float __cdecl port_config_particle_streak(void);\n'
       'extern "C" void port_write_error(const char *text);\n'
       'extern "C" void __cdecl port_vk_particle_vb_dirty(const void *vb_data, unsigned int bytes);\n'
       'static void particle_cpu_frame_advance_all(float dt);\n'
       '#endif\n'
       'extern "C" void particle_block_frame_advance_all(float dt)\n{\n'
       '#if !defined(_XBOX) || defined(__clang__)\n'
       '    if (port_config_particles() == 2) { particle_cpu_frame_advance_all(dt); return; }\n#endif\n'),
      ('    if (flag_test_mask(particle->flags2, 10))\n'
       '        particle_block_restore_atmosphere_constants();\n',
       '#if !defined(_XBOX) || defined(__clang__)\n'
       '    if (flag_test_mask(particle->flags2, 10) && port_config_particles() != 2)\n'
       '#else\n'
       '    if (flag_test_mask(particle->flags2, 10))\n'
       '#endif\n'
       '        particle_block_restore_atmosphere_constants();\n'),
      ('    if (flag_test_mask(particle->flags2, 11)) {\n',
       '#if !defined(_XBOX) || defined(__clang__)\n'
       '    if (flag_test_mask(particle->flags2, 11) && port_config_particles() != 2) {\n'
       '#else\n'
       '    if (flag_test_mask(particle->flags2, 11)) {\n'
       '#endif\n'),
      ('    DWORD cull_mode;\n'
       '    if (flag_test_mask(particle->flags2, 9)) {\n'
       '        c_rasterizer::get_device()->GetRenderState(D3DRS_CULLMODE, &cull_mode);\n'
       '        c_rasterizer::get_device()->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);\n'
       '    }\n\n'
       '    s_gpu_variant_data *variant;\n'
       '    if (flag_test_mask(particle->flags2, 15)) {\n',
       '#if !defined(_XBOX) || defined(__clang__)\n'
       '    const bool cpu_particles = port_config_particles() == 2;\n'
       '    if (cpu_particles && flag_test_mask(particle->flags2, 15))\n'
       '        return;\n'
       '#endif\n'
       '    DWORD cull_mode;\n'
       '#if !defined(_XBOX) || defined(__clang__)\n'
       '    const bool force_nocull = cpu_particles || flag_test_mask(particle->flags2, 9);\n'
       '    if (force_nocull) {\n'
       '#else\n'
       '    if (flag_test_mask(particle->flags2, 9)) {\n'
       '#endif\n'
       '        c_rasterizer::get_device()->GetRenderState(D3DRS_CULLMODE, &cull_mode);\n'
       '        c_rasterizer::get_device()->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);\n'
       '    }\n\n'
       '    s_gpu_variant_data *variant;\n'
       '    if (flag_test_mask(particle->flags2, 15)) {\n'),
      ('    if (flag_test_mask(particle->flags2, 9))\n'
       '        c_rasterizer::get_device()->SetRenderState(D3DRS_CULLMODE, cull_mode);\n',
       '#if !defined(_XBOX) || defined(__clang__)\n'
       '    if (force_nocull)\n'
       '#else\n'
       '    if (flag_test_mask(particle->flags2, 9))\n'
       '#endif\n'
       '        c_rasterizer::get_device()->SetRenderState(D3DRS_CULLMODE, cull_mode);\n'),
      ('extern "C" unsigned long particle_block_queue_gpu_particle(\n',
       '#if !defined(_XBOX) || defined(__clang__)\n'
       'struct s_cpu_particle_slot {\n'
       '    float px, py, pz, vx, vy, vz;\n'
       '    float ax, ay, az;\n'
       '    float age, inv_life, rot, rot_vel, anim_frame, anim_rate;\n'
       '    float corr1, rand_off;\n'
       '    float cr, cg, cb, ca;\n'
       '    unsigned short random_seed[8];\n'
       '    unsigned char alive, just_spawned;\n'
       '};\n'
       'static s_cpu_particle_slot g_cpu_particles[7168];\n'
       'static void *g_cpu_particles_storage = 0;\n'
       'static inline float cpu_clampf(float v, float lo, float hi) { return !(v == v) ? lo : (v < lo ? lo : (v > hi ? hi : v)); }\n'
       'static inline float cpu_finitef(float v, float def) { return (v == v && v > -1.0e12f && v < 1.0e12f) ? v : def; }\n'
       'static inline void cpu_sincos(float a, float *s, float *c) {\n'
       '    if (!(a == a) || a < -1.0e6f || a > 1.0e6f) { *s = 0.0f; *c = 1.0f; return; }\n'
       '    const float k_pi = 3.14159265f, k_2pi = 6.28318530f;\n'
       '    long long k = (long long)(a * 0.15915494309f);\n'
       '    a -= k_2pi * (float)k;\n'
       '    while (a > k_pi) a -= k_2pi;\n'
       '    while (a < -k_pi) a += k_2pi;\n'
       '    const float b = 1.27323954f, q = -0.40528473f;\n'
       '    float y = b * a + q * a * (a < 0.0f ? -a : a);\n'
       '    float sv = 0.225f * (y * (y < 0.0f ? -y : y) - y) + y;\n'
       '    float a2 = a + 1.57079632f;\n'
       '    if (a2 > k_pi) a2 -= k_2pi;\n'
       '    float yc = b * a2 + q * a2 * (a2 < 0.0f ? -a2 : a2);\n'
       '    float cv = 0.225f * (yc * (yc < 0.0f ? -yc : yc) - yc) + yc;\n'
       '    *s = cpu_clampf(sv, -1.0f, 1.0f);\n'
       '    *c = cpu_clampf(cv, -1.0f, 1.0f);\n'
       '}\n'
       'static inline unsigned short cpu_f32_to_f16(float f) {\n'
       '    if (!(f == f)) return 0u;\n'
       '    union { float f; unsigned int u; } x; x.f = f;\n'
       '    unsigned int s = (x.u >> 16) & 0x8000u;\n'
       '    int e = (int)((x.u >> 23) & 0xFFu) - 112;\n'
       '    unsigned int m = x.u & 0x7FFFFFu;\n'
       '    if (e <= 0) return (unsigned short)s;\n'
       '    if (e >= 31) return (unsigned short)(s | 0x7BFFu);\n'
       '    return (unsigned short)(s | ((unsigned int)e << 10) | (m >> 13));\n'
       '}\n'
       'static inline unsigned __int64 cpu_pack_half4(float a, float b, float c, float d) {\n'
       '    return (unsigned __int64)cpu_f32_to_f16(a) |\n'
       '           ((unsigned __int64)cpu_f32_to_f16(b) << 16) |\n'
       '           ((unsigned __int64)cpu_f32_to_f16(c) << 32) |\n'
       '           ((unsigned __int64)cpu_f32_to_f16(d) << 48);\n'
       '}\n'
       'static inline unsigned __int64 cpu_pack_ushort4n(float a, float b, float c, float d) {\n'
       '    unsigned int u0 = (unsigned int)(cpu_clampf(a, 0.0f, 1.0f) * 65535.0f + 0.5f);\n'
       '    unsigned int u1 = (unsigned int)(cpu_clampf(b, 0.0f, 1.0f) * 65535.0f + 0.5f);\n'
       '    unsigned int u2 = (unsigned int)(cpu_clampf(c, 0.0f, 1.0f) * 65535.0f + 0.5f);\n'
       '    unsigned int u3 = (unsigned int)(cpu_clampf(d, 0.0f, 1.0f) * 65535.0f + 0.5f);\n'
       '    return (unsigned __int64)u0 | ((unsigned __int64)u1 << 16) |\n'
       '           ((unsigned __int64)u2 << 32) | ((unsigned __int64)u3 << 48);\n'
       '}\n'
       'static inline unsigned int cpu_pack_rgba8(float r, float g, float b, float a) {\n'
       '    unsigned int c0 = (unsigned int)(cpu_clampf(r, 0.0f, 1.0f) * 255.0f + 0.5f);\n'
       '    unsigned int c1 = (unsigned int)(cpu_clampf(g, 0.0f, 1.0f) * 255.0f + 0.5f);\n'
       '    unsigned int c2 = (unsigned int)(cpu_clampf(b, 0.0f, 1.0f) * 255.0f + 0.5f);\n'
       '    unsigned int c3 = (unsigned int)(cpu_clampf(a, 0.0f, 1.0f) * 255.0f + 0.5f);\n'
       '    return c0 | (c1 << 8) | (c2 << 16) | (c3 << 24);\n'
       '}\n'
       'static inline void cpu_write_dead_particle(unsigned long idx) {\n'
       '    unsigned int stride = (unsigned int)g_particle_gpu_vertex_buffer.get_vertex_stride();\n'
       '    if (stride == 0u) stride = 80u;\n'
       '    float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };\n'
       '    memcpy((unsigned char *)g_particle_gpu_vertex_buffer.address + idx * stride, zero, 16);\n'
       '}\n'
       'static void particle_cpu_frame_advance_all(float dt)\n'
       '{\n'
       '    if (g_particle_gpu_block_data == 0 || g_particle_gpu_block_data->first_unallocated <= 0 ||\n'
       '        g_particle_gpu_vertex_buffer.address == 0)\n'
       '        return;\n'
       '    if (g_cpu_particles_storage != g_particle_gpu_vertex_buffer.address) {\n'
       '        memset(g_cpu_particles, 0, sizeof(g_cpu_particles));\n'
       '        g_cpu_particles_storage = g_particle_gpu_vertex_buffer.address;\n'
       '    }\n'
       '    const int budget = port_config_particle_budget();\n'
       '    const float fp_speed = port_config_fp_particle_speed();\n'
       '    const float streak = port_config_particle_streak();\n'
       '    const bool log_definitions = port_config_particle_log() != 0;\n'
       '    unsigned int stride = (unsigned int)g_particle_gpu_vertex_buffer.get_vertex_stride();\n'
       '    if (stride == 0u) stride = 80u;\n'
       '    int total_live = 0;\n'
       '    long max_dirty = -1;\n'
       '    c_particle_state_list states;\n'
       '    c_data_iterator<s_particle_emitter_gpu_block> iterator;\n'
       '    iterator.begin(g_particle_gpu_block_data);\n'
       '    while (iterator.next()) {\n'
       '        s_particle_emitter_gpu_block *object = iterator.get_datum();\n'
       '        if (object->block_index == -1)\n'
       '            continue;\n'
       '        c_particle_emitter *emitter = emitter_get(object->emitter_index);\n'
       '        if (emitter == 0 || !flag_test_mask(emitter->m_flags, 3))\n'
       '            continue;\n'
       '        c_particle_system *system = system_get(object->source);\n'
       '        if (system == 0)\n'
       '            continue;\n'
       '        const c_particle_system_definition *sys_def = get_system_definition(system);\n'
       '        const c_particle_emitter_definition *emit_def = sys_def->get_emitter(object->unit_index);\n'
       '        const long definition_index = get_particle_definition_index(system);\n'
       '        const c_particle_definition *part_def = TAG_GET(\'prt3\', const c_particle_definition, definition_index);\n'
       '        const bool skip_model = part_def->get_particle_is_particle_model();\n'
       '        // (the billboard VS: the definition\'s billboard style, its \'count\' field, word 15, and center offset, half2\n'
       '        // word 14; parallel to direction (2): long streaks)\n'
       '        const float v_style = (float)part_def->count;\n'
       '        const bool directional = part_def->count == 2;\n'
       '        const unsigned int v_center =\n'
       '            (unsigned int)cpu_pack_half4(part_def->m_center_offset.x, part_def->m_center_offset.y, 0.0f, 0.0f);\n'
       '        int blend_mode = 0;\n'
       '        if (part_def->render_method.index != -1) {\n'
       '            const c_render_method *rm = c_render_method::get(part_def->render_method.index);\n'
       '            if (rm != 0 && rm->get_postprocess_definition() != 0)\n'
       '                blend_mode = rm->get_postprocess_definition()->alpha_blend_mode;\n'
       '        }\n'
       '        const bool is_additive = (blend_mode >= 2 && blend_mode <= 5);\n'
       '        states.set_null_particle();\n'
       '        states.set_particle_system(system);\n'
       '        states.set_particle_location(get_location(emitter));\n'
       '        float gravity = 0.0f, drag = 1.0f;\n'
       '        const c_particle_movement_definition *mov = emit_def->get_particle_movement();\n'
       '        if (mov != 0 && (mov->m_flags & 1)) {\n'
       '            const c_editable_property<c_particle_state_list> *p0 = mov->get_property_by_index(0, 0);\n'
       '            gravity = g_physics_constants->gravity * (p0 ? p0->evaluate(&states) : 1.0f);\n'
       '            const c_editable_property<c_particle_state_list> *p1 = mov->get_property_by_index(0, 1);\n'
       '            if (p1) drag = p1->evaluate(&states);\n'
       '        }\n'
       '        const float drag_mul = (drag > 0.01f && drag < 0.999f) ? cpu_clampf(1.0f - (1.0f - drag) * dt * 30.0f, 0.1f, 1.0f) : 1.0f;\n'
       '        long element_index = object->block_index;\n'
       '        s_particle_block_element *element;\n'
       '        while ((element = particle_block_element_try_get(element_index)) != 0) {\n'
       '            const unsigned long row_start = (unsigned long)(((element->index + 1) << 4) - element->state);\n'
       '            const unsigned long row_count = (unsigned long)element->state;\n'
       '            float lifetime = element->value;\n'
       '            if (lifetime < 0.0f) {\n'
       '                for (unsigned long k = 0; k < row_count; k++) {\n'
       '                    const unsigned long slot = row_start + k;\n'
       '                    if (slot < 7168u) {\n'
       '                        g_cpu_particles[slot].alive = 0;\n'
       '                        cpu_write_dead_particle(slot);\n'
       '                        if ((long)slot > max_dirty) max_dirty = (long)slot;\n'
       '                    }\n'
       '                }\n'
       '                object->count -= element->state;\n'
       '                if (element_index == object->block_index)\n'
       '                    object->block_index = element->next_index;\n'
       '                long next_index = element->next_index;\n'
       '                particle_block_delete_element(element_index, false);\n'
       '                element_index = next_index;\n'
       '                continue;\n'
       '            }\n'
       '            element->value = lifetime - dt;\n'
       '            if (!skip_model) {\n'
       '                const bool is_fp = get_first_person(get_location(emitter));\n'
       '                for (unsigned long k = 0; k < row_count; k++) {\n'
       '                    const unsigned long slot = row_start + k;\n'
       '                    if (slot >= 7168u) continue;\n'
       '                    if ((long)slot > max_dirty) max_dirty = (long)slot;\n'
       '                    s_cpu_particle_slot &s = g_cpu_particles[slot];\n'
       '                    if (!s.alive) { cpu_write_dead_particle(slot); continue; }\n'
       '                    float travel[3] = { 0.0f, 0.0f, 0.0f }; // (this frame\'s, in the particle space)\n'
       '                    if (s.just_spawned) {\n'
       '                        s.just_spawned = 0;\n'
       '                    } else {\n'
       '                        s.age += dt * s.inv_life;\n'
       '                        s.vx = (s.vx + s.ax * dt) * drag_mul;\n'
       '                        s.vy = (s.vy + s.ay * dt) * drag_mul;\n'
       '                        s.vz = (s.vz + (s.az - gravity) * dt) * drag_mul;\n'
       '                        const float vmul = (is_fp && is_additive) ? fp_speed : 1.0f;\n'
       '                        travel[0] = s.vx * dt * vmul; travel[1] = s.vy * dt * vmul; travel[2] = s.vz * dt * vmul;\n'
       '                        s.px += travel[0]; s.py += travel[1]; s.pz += travel[2];\n'
       '                        s.rot += s.rot_vel * dt;\n'
       '                        s.anim_frame += s.anim_rate * dt;\n'
       '                    }\n'
       '                    if (s.age >= 1.0f || s.age < 0.0f) {\n'
       '                        s.alive = 0; cpu_write_dead_particle(slot); continue;\n'
       '                    }\n'
       '                    total_live++;\n'
       '                    c_particle tmp;\n'
       '                    memset(&tmp, 0, sizeof(tmp));\n'
       '                    tmp.m_age = s.age;\n'
       '                    tmp.m_inverse_lifespan = s.inv_life;\n'
       '                    tmp.m_correlation_1 = s.corr1;\n'
       '                    tmp.m_random_offset = s.rand_off;\n'
       '                    memcpy(tmp.m_random_seed, s.random_seed, sizeof(tmp.m_random_seed));\n'
       '                    particle_state_list_set_particle(&states, &tmp);\n'
       '                    float sz = emit_def->get_particle_size().evaluate(&states) * emit_def->get_particle_scale().evaluate(&states);\n'
       '                    if (!(sz > 0.0005f)) { cpu_write_dead_particle(slot); continue; }\n'
       '                    float inten = cpu_clampf(part_def->m_intensity.evaluate(&states), 0.1f, 6.0f);\n'
       '                    const bool is_bright_fx = is_additive || is_fp || inten > 1.25f;\n'
       '                    if (!is_bright_fx && total_live > budget && ((slot & 1u) != 0u || s.age > 0.65f)) {\n'
       '                        cpu_write_dead_particle(slot); continue;\n'
       '                    }\n'
       '                    const float max_sz = is_bright_fx ? 2.2f : 1.5f;\n'
       '                    if (sz > max_sz) sz = max_sz;\n'
       '                    const float aspect = part_def->m_aspect_ratio.evaluate(&states);\n'
       '                    const float asp = directional ? cpu_clampf(aspect, 0.05f, 16.0f) : cpu_clampf(aspect, 0.15f, 4.0f);\n'
       '                    if (log_definitions) {\n'
       '                        static long s_logged[256];\n'
       '                        static long s_logged_count = 0;\n'
       '                        bool seen = false;\n'
       '                        for (long i = 0; i < s_logged_count; i++)\n'
       '                            seen = seen || s_logged[i] == definition_index;\n'
       '                        if (!seen && s_logged_count < 256) {\n'
       '                            s_logged[s_logged_count++] = definition_index;\n'
       '                            char text[320]; // (csnzprintf: integers only; x1000 for the reals)\n'
       '                            csnzprintf(text, sizeof(text), "particles: definition %lx first person %ld model %ld style %ld "\n'
       '                                "flags %lx %lx %lx blend %ld center %ld %ld curvature %ld angle fade %ld %ld motion blur %ld %ld %ld size %ld aspect %ld speed %ld\\n",\n'
       '                                (long)definition_index, (long)is_fp, (long)skip_model,\n'
       '                                (long)part_def->count, (long)part_def->flags, (long)part_def->flags2, (long)part_def->flags3,\n'
       '                                (long)blend_mode, (long)(part_def->m_center_offset.x * 1000.0f),\n'
       '                                (long)(part_def->m_center_offset.y * 1000.0f), (long)(part_def->scalar * 1000.0f),\n'
       '                                (long)(part_def->angle * 1000.0f), (long)(part_def->near_fade * 1000.0f),\n'
       '                                (long)(part_def->forward_scale * 1000.0f), (long)(part_def->up_scale * 1000.0f),\n'
       '                                (long)(part_def->depth_scale * 1000.0f), (long)(sz * 1000.0f), (long)(asp * 1000.0f),\n'
       '                            (long)(sqrtf(s.vx * s.vx + s.vy * s.vy + s.vz * s.vz) * 1000.0f));\n'
       '                            port_write_error(text);\n'
       '                        }\n'
       '                    }\n'
       '                    float alp = cpu_clampf(part_def->m_alpha.evaluate(&states) * emit_def->get_particle_alpha().evaluate(&states), 0.0f, 1.0f);\n'
       '                    if (alp <= 0.004f) { cpu_write_dead_particle(slot); continue; }\n'
       '                    real_rgb_color c_base, c_tint;\n'
       '                    part_def->m_color.evaluate_color(&states, &c_base);\n'
       '                    emit_def->get_particle_tint().evaluate_color(&states, &c_tint);\n'
       '                    float bp = cpu_clampf(emit_def->get_particle_alpha_black_point().evaluate(&states), 0.0f, 0.95f);\n'
       '                    float r_ang = s.rot + emit_def->get_particle_rotation().evaluate(&states) * 6.2831853f;\n'
       '                    float sr = 0.0f, cr = 1.0f;\n'
       '                    cpu_sincos(r_ang, &sr, &cr);\n'
       '                    float u0 = 0.0f, v0 = 0.0f, u1 = 0.9999f, v1 = 0.9999f;\n'
       '                    if (part_def->m_sprite_count > 0 && part_def->m_frames_data != 0) {\n'
       '                        float fe = part_def->m_frame_index.evaluate(&states) + s.anim_frame;\n'
       '                        int fi = (int)fe;\n'
       '                        if (fi < 0) fi = 0;\n'
       '                        fi %= (int)part_def->m_sprite_count;\n'
       '                        const float *fd = (const float *)part_def->m_frames_data + fi * 4;\n'
       '                        if ((fd[2] > 1e-4f || fd[2] < -1e-4f) && (fd[3] > 1e-4f || fd[3] < -1e-4f)) {\n'
       '                            u0 = cpu_clampf(fd[0], 0.0f, 0.9999f);\n'
       '                            v0 = cpu_clampf(fd[1], 0.0f, 0.9999f);\n'
       '                            u1 = cpu_clampf(fd[0] + fd[2], 0.0f, 0.9999f);\n'
       '                            v1 = cpu_clampf(fd[1] + fd[3], 0.0f, 0.9999f);\n'
       '                        }\n'
       '                    }\n'
       '                    unsigned char *dst = (unsigned char *)g_particle_gpu_vertex_buffer.address + slot * stride;\n'
       '                    float pos_sz[4] = { s.px, s.py, s.pz, sz * 0.5f };\n'
       '                    unsigned __int64 v_vel = cpu_pack_half4(s.age, 0.0f, 0.0f, asp);\n'
       '                    unsigned __int64 v_uv  = cpu_pack_ushort4n(u0, v0, u1, v1);\n'
       '                    unsigned __int64 v_rot = cpu_pack_half4(cr, sr, inten, bp);\n'
       '                    unsigned int v_col = cpu_pack_rgba8(c_base.red * c_tint.red * s.cr,\n'
       '                        c_base.green * c_tint.green * s.cg, c_base.blue * c_tint.blue * s.cb, alp);\n'
       '                    memcpy(dst + 0x00, pos_sz, 16);\n'
       '                    memcpy(dst + 0x10, &v_vel, 8);\n'
       '                    memcpy(dst + 0x28, &v_uv,  8);\n'
       '                    memcpy(dst + 0x30, &v_rot, 8);\n'
       '                    memcpy(dst + 0x44, &v_col, 4);\n'
       '                    // (the billboard VS: this frame\'s travel, words 6..8)\n'
       '                    travel[0] *= streak; travel[1] *= streak; travel[2] *= streak;\n'
       '                    memcpy(dst + 0x18, travel, 12);\n'
       '                    memcpy(dst + 0x38, &v_center, 4);\n'
       '                    memcpy(dst + 0x3C, &v_style, 4);\n'
       '                }\n'
       '            }\n'
       '            element_index = element->next_index;\n'
       '        }\n'
       '    }\n'
       '    if (max_dirty >= 0)\n'
       '        port_vk_particle_vb_dirty(g_particle_gpu_vertex_buffer.address, (unsigned int)(max_dirty + 1) * stride);\n'
       '}\n'
       '#endif\n'
       'extern "C" unsigned long particle_block_queue_gpu_particle(\n'),
      ('    g_particle_queue_alloc_success[allocation] = true;\n'
       '    real_vector4d position;\n',
       '    g_particle_queue_alloc_success[allocation] = true;\n'
       '#if !defined(_XBOX) || defined(__clang__)\n'
       '    if (port_config_particles() == 2) {\n'
       '        if (g_cpu_particles_storage != g_particle_gpu_vertex_buffer.address) {\n'
       '            memset(g_cpu_particles, 0, sizeof(g_cpu_particles));\n'
       '            g_cpu_particles_storage = g_particle_gpu_vertex_buffer.address;\n'
       '        }\n'
       '        if (particle_address < 7168u) {\n'
       '            s_cpu_particle_slot &s = g_cpu_particles[particle_address];\n'
       '            const float px = particle->m_position.x, py = particle->m_position.y, pz = particle->m_position.z;\n'
       '            if (!(px == px && py == py && pz == pz && px > -1.0e6f && px < 1.0e6f && py > -1.0e6f && py < 1.0e6f && pz > -1.0e6f && pz < 1.0e6f)) {\n'
       '                s.alive = 0; cpu_write_dead_particle(particle_address); return particle_address;\n'
       '            }\n'
       '            s.px = px; s.py = py; s.pz = pz;\n'
       '            s.vx = cpu_finitef(particle->m_velocity.i, 0.0f); s.vy = cpu_finitef(particle->m_velocity.j, 0.0f); s.vz = cpu_finitef(particle->m_velocity.k, 0.0f);\n'
       '            s.ax = cpu_finitef(particle->m_property_values.m_self_acceleration.i, 0.0f);\n'
       '            s.ay = cpu_finitef(particle->m_property_values.m_self_acceleration.j, 0.0f);\n'
       '            s.az = cpu_finitef(particle->m_property_values.m_self_acceleration.k, 0.0f);\n'
       '            s.age = cpu_clampf(particle->m_age, 0.0f, 0.999f);\n'
       '            s.inv_life = temporary ? 1.0e10f : cpu_clampf(particle->m_inverse_lifespan, 0.01f, 1.0e6f);\n'
       '            s.rot = cpu_finitef(particle->m_property_values.m_manual_rotation, 0.0f);\n'
       '            s.rot_vel = cpu_finitef(particle->m_rotational_velocity, 0.0f);\n'
       '            s.anim_frame = 0.0f;\n'
       '            s.anim_rate = cpu_finitef(particle->m_property_values.m_animation_rate, 0.0f);\n'
       '            s.corr1 = cpu_clampf(particle->m_correlation_1, 0.0f, 1.0f);\n'
       '            s.rand_off = cpu_clampf(particle->m_random_offset, 0.0f, 1.0f);\n'
       '            s.cr = cpu_clampf(particle->m_color.rgb.red, 0.0f, 4.0f); s.cg = cpu_clampf(particle->m_color.rgb.green, 0.0f, 4.0f);\n'
       '            s.cb = cpu_clampf(particle->m_color.rgb.blue, 0.0f, 4.0f); s.ca = cpu_clampf(particle->m_color.alpha, 0.0f, 1.0f);\n'
       '            memcpy(s.random_seed, particle->m_random_seed, sizeof(s.random_seed));\n'
       '            s.alive = 1; s.just_spawned = 1;\n'
       '        }\n'
       '        return particle_address;\n'
       '    }\n'
       '#endif\n'
       '    real_vector4d position;\n'))
# - HALO3_OPTIONAL_RESOURCES=0: the resource cache never loads optional resource data (the pageable part: mostly the
#   finest mip levels of large bitmaps, which the GLES backend's texture cap drops anyway), as when the map's buffer
#   is too small for it: guest memory for the 1 GB handhelds.
patch('tu/blamlibxbox/cache_file_tag_resource_runtime.cpp',
      ('#include "saved_games/game_state_xenon_externs.h"\n',
       '#include "saved_games/game_state_xenon_externs.h"\n#if !defined(_XBOX) || defined(__clang__)\n'
       'extern "C" int __cdecl port_config_optional_resources(void); // HALO3_OPTIONAL_RESOURCES (patch_arm64.py)\n'
       '#endif\n'),
      ('    if (manager->m_buffer.m_size >= gestalt->optional_resource_size)\n',
       '#if !defined(_XBOX) || defined(__clang__)\n'
       '    if (manager->m_buffer.m_size >= gestalt->optional_resource_size && port_config_optional_resources() != 0)\n'
       '#else\n    if (manager->m_buffer.m_size >= gestalt->optional_resource_size)\n#endif\n'))
# - ARM64 ABI fixes for extern "C" definitions whose parameter types disagreed with their header declarations. On
#   x86_64 Windows ABI, integer and float parameters share slots 0..3 so an unused int-vs-float mismatch never shifts
#   later arguments; on ARM64 integer (x0..x7) and FP (v0..v7) registers are independent banks, so the mismatch shifts
#   the output pointer into the wrong register (NULL -> SIGSEGV when any AI biped jumps).
patch('tu/ailibxbox/actor_moving.cpp',
      ('extern "C" int actor_moving_compute_jump_velocity(long actor_index, long object_index, unsigned char flag, long, real_vector3d *out_vector)\n',
       'extern "C" int actor_moving_compute_jump_velocity(long actor_index, long object_index, unsigned char flag, float, real_vector3d *out_vector)\n'))
patch('tu/blamlibxbox/campaign_metagame.cpp',
      ('extern "C" void campaign_metagame_handle_kill(\n'
       '    long object_index, long player_index, long damage_owner_index, long, unsigned char damage_flags, long, long)\n',
       'extern "C" void campaign_metagame_handle_kill(\n'
       '    long object_index, long player_index, long damage_owner_index, long, unsigned char damage_flags, float, bool)\n'))
# - Anbernic H700 XX handhelds (RG CubeXX, RG40XX, RG35XX-H/Pro, etc.): their built-in gpio_keys joystick driver
#   reports sticks on ABS_Z/RX/RY/RZ (no ABS_X/Y) and sequential buttons 304..316 (BTN_C=306 West, BTN_WEST=308 L1,
#   BTN_Z=309 R1, BTN_TL/TR Select/Start, BTN_TL2/TR2 Menu/L3, BTN_SELECT/START/MODE L2/R2/R3). Map them to physical
#   Xbox 360 positions automatically while leaving standard gamepads untouched.
# The XMA decoder's FFT (the IMDCT's, 32..256 points) with NEON: four butterflies at once in the stages of 4 or more
# (twiddles of each stage copied contiguous at build time), multiply and add as the scalar code (no fused
# multiply-add), so the output is the same bit for bit. H700 combat: fft_inverse was 5.6 ms of the audio thread a frame.
patch('port/sdk/audio/xma_decoder.c',
      ('#include <stdint.h>\n', '#include <stdint.h>\n#if defined(__aarch64__) || defined(_M_ARM64)\n#include <arm_neon.h>\n#endif\n'),
      ('    uint16_t bit_reverse[1024 / 4];\n} mdct_table;',
       '    uint16_t bit_reverse[1024 / 4];\n'
       '    float stage_re[1024 / 4], stage_im[1024 / 4]; // the FFT stage of half h: its twiddles at [h, 2 h)\n'
       '} mdct_table;'),
      ('''        m->twiddle_im[k] = (float)xma_sin(angle);
    }
''', '''        m->twiddle_im[k] = (float)xma_sin(angle);
    }
    for (int half = 1; half < n4; half <<= 1)
        for (int k = 0; k < half; k++) {
            m->stage_re[half + k] = m->twiddle_re[k * (n4 / (2 * half))];
            m->stage_im[half + k] = m->twiddle_im[k * (n4 / (2 * half))];
        }
'''),
      ('''        int half = size >> 1, stride = n / size;
        for (int start = 0; start < n; start += size) {''', '''        int half = size >> 1, stride = n / size;
#if defined(__aarch64__) || defined(_M_ARM64)
        if (half >= 4) {
            const float *wre = m->stage_re + half, *wim = m->stage_im + half;
            for (int start = 0; start < n; start += size) {
                float *za = z + 2 * start, *zb = za + 2 * half;
                for (int k = 0; k < half; k += 4) {
                    float32x4x2_t a = vld2q_f32(za + 2 * k), b = vld2q_f32(zb + 2 * k);
                    float32x4_t wr = vld1q_f32(wre + k), wi = vld1q_f32(wim + k);
                    float32x4_t br = vsubq_f32(vmulq_f32(b.val[0], wr), vmulq_f32(b.val[1], wi));
                    float32x4_t bi = vaddq_f32(vmulq_f32(b.val[0], wi), vmulq_f32(b.val[1], wr));
                    float32x4x2_t sum = {{vaddq_f32(a.val[0], br), vaddq_f32(a.val[1], bi)}};
                    float32x4x2_t difference = {{vsubq_f32(a.val[0], br), vsubq_f32(a.val[1], bi)}};
                    vst2q_f32(za + 2 * k, sum);
                    vst2q_f32(zb + 2 * k, difference);
                }
            }
            continue;
        }
#endif
        for (int start = 0; start < n; start += size) {'''))

# The audio threads' priority (the engine's, and the ALSA drain thread's when the sink is not exact): HALO3_AUDIO_NICE
# (default 0, as the game's threads; the port boosted them to -10).
# On the H700 the engine takes ~75% of a core in combat next to the game and GL recording threads (~95% each), and a
# boosted engine preempts them whenever the four cores are busy: hunt autopilot, 200 s Citadel combat, mean frame
# 56.5/56.9 ms at nice 0 vs 63.3/58.5 at -10 (59.7 at +5), no ALSA underruns in any ("audio: ALSA underrun" lines).
# The audio threads are named h3-audio (top -H, /proc/PID/task/*/comm). Pinning them to CPU 3 and every other thread to
# 0-2 (as18's HALO3_AUDIO_CPUS=3, batch71 ca18) was 5 ms a frame worse than the scheduler's own placement: the game,
# GL and driver threads (~2.3 cores) contend more on three cores than they lose to the audio on four.
patch('port/sdk/audio/audio_linux.c',
      ('''void * PORT_MS_ABI port_audio_thread_boost(void)
{
''', '''void * PORT_MS_ABI port_audio_thread_boost(void)
{
    pthread_setname_np(pthread_self(), "h3-audio");
'''),
      ('''    if (setpriority(PRIO_PROCESS, 0, -10) != 0) {''', '''    const char *nice_text = getenv("HALO3_AUDIO_NICE");
    const int nice_value = nice_text != 0 ? atoi(nice_text) : 0;
    if (setpriority(PRIO_PROCESS, 0, nice_value) != 0) {'''),
      ('''        if (n < 0) {
            if (g_alsa.pcm_recover(g_alsa.pcm, (int)n, 1) < 0)''', '''        if (n < 0) {
            static unsigned underruns;
            if (n == -EPIPE && ++underruns <= 200) {
                char text[64];
                snprintf(text, sizeof(text), "audio: ALSA underrun %u\\n", underruns);
                port_write_error(text);
            }
            if (g_alsa.pcm_recover(g_alsa.pcm, (int)n, 1) < 0)'''))
# The XAudio engine's frame no longer holds the API lock across every voice (H700 combat profile: the main thread
# waited ~3.6 ms a frame for it while the engine thread decoded and mixed): a game thread waiting for the lock gets it
# between two voices (api_window); a voice released meanwhile is freed after the frame.
patch('port/sdk/audio/xaudio_engine.cpp',
      ('#include "xma_decoder.h"\n', '#include "xma_decoder.h"\n#include <stdarg.h>\n#include <stdio.h>\n'),
      ('float g_output[k_frame_samples * k_master_channels];\n',
       'float g_output[k_frame_samples * k_master_channels];\n'
       '// The game threads waiting for the API lock (enter_api_lock), which process_frame lets in between voices\n'
       '// (api_window), and the frame\'s own list of voices: a voice released in a window is only marked (magic 0), and\n'
       '// freed when the frame ends.\n'
       'volatile LONG g_api_waiting;\n'
       'bool g_frame_active;\n'
       's_voice *g_released;\n'
       's_voice **g_frame_voices;\n'
       'DWORD g_frame_capacity;\n'),
      ('struct s_api_lock {\n    s_api_lock() { ensure_initialized(); EnterCriticalSection(&g_api_lock); }\n',
       '''// HALO3_AUDIO_LOCK_STATS=1: every ~3 s, the API lock's takes and waits by the code that took it (the return
// address into the XAudio API function, as an offset from enter_api_lock: llvm-addr2line on the unstripped build at
// enter_api_lock's address + offset), "audio lock:" lines.
struct s_lock_site {
    uintptr_t at;
    DWORD calls, waits;   // waits: takes that waited over 20 us
    LONGLONG wait_ticks;
};
s_lock_site g_lock_sites[64];
bool g_lock_stats; // (read with the engine's other flags in ensure_initialized)
LARGE_INTEGER g_lock_stats_start, g_lock_stats_frequency;

LONGLONG lock_stats_now()
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

void enter_api_lock()
{
    LONGLONG waited = 0;
    if (!TryEnterCriticalSection(&g_api_lock)) {
        // blocked: counted, so the engine's frame lets go between voices (api_window)
        const LONGLONG t0 = g_lock_stats ? lock_stats_now() : 0;
        InterlockedIncrement(&g_api_waiting);
        EnterCriticalSection(&g_api_lock);
        InterlockedDecrement(&g_api_waiting);
        if (g_lock_stats)
            waited = lock_stats_now() - t0;
    }
    if (g_lock_stats) { // (the table is the lock's)
        const uintptr_t at = (uintptr_t)__builtin_return_address(0);
        for (DWORD i = 0; i < 64; i++) {
            s_lock_site &site = g_lock_sites[(at / 4u + i) % 64u];
            if (site.at != at && site.at != 0)
                continue;
            site.at = at;
            site.calls++;
            site.wait_ticks += waited;
            if (waited * 50000 > g_lock_stats_frequency.QuadPart)
                site.waits++;
            break;
        }
    }
}

// (vsprintf: the port's, for the game's calling convention; sprintf would be the host's)
void lock_stats_log(const char *format, ...)
{
    char line[200];
    va_list arguments;
    va_start(arguments, format);
    vsprintf(line, format, arguments);
    va_end(arguments);
    port_audio_log(line);
}

// (engine thread, under the API lock)
void lock_stats_report()
{
    if (!g_lock_stats)
        return;
    const LARGE_INTEGER frequency = g_lock_stats_frequency;
    LARGE_INTEGER now;
    now.QuadPart = lock_stats_now();
    if (g_lock_stats_start.QuadPart == 0)
        g_lock_stats_start = now;
    const double seconds = (double)(now.QuadPart - g_lock_stats_start.QuadPart) / (double)frequency.QuadPart;
    if (seconds < 3.0)
        return;
    for (int shown = 0; shown < 8; shown++) {
        s_lock_site *top = 0;
        for (DWORD i = 0; i < 64; i++)
            if (g_lock_sites[i].calls != 0 && (top == 0 || g_lock_sites[i].wait_ticks > top->wait_ticks))
                top = &g_lock_sites[i];
        if (top == 0)
            break;
        const uintptr_t base = (uintptr_t)&enter_api_lock;
        lock_stats_log("audio lock: enter_api_lock %s 0x%llx: %.0f takes/s, %.0f waited/s, %.2f ms/s waiting\\n",
                       top->at >= base ? "+" : "-",
                       (unsigned long long)(top->at >= base ? top->at - base : base - top->at), top->calls / seconds,
                       top->waits / seconds, 1000.0 * (double)top->wait_ticks / (double)frequency.QuadPart / seconds);
        top->calls = 0; // (shown: out of the next pick)
    }
    memset(g_lock_sites, 0, sizeof(g_lock_sites));
    g_lock_stats_start = now;
}

'''
       'struct s_api_lock {\n    s_api_lock() { ensure_initialized(); enter_api_lock(); }\n'),
      ('        g_trace = port_audio_getenv("HALO3_AUDIO_TRACE", trace, sizeof(trace)) && trace[0] == \'1\';\n',
       '        g_trace = port_audio_getenv("HALO3_AUDIO_TRACE", trace, sizeof(trace)) && trace[0] == \'1\';\n'
       '        g_lock_stats = port_audio_getenv("HALO3_AUDIO_LOCK_STATS", trace, sizeof(trace)) && trace[0] == \'1\';\n'
       '        QueryPerformanceFrequency(&g_lock_stats_frequency);\n'),
      ('        EnterCriticalSection(&g_api_lock);\n        process_frame();\n        LeaveCriticalSection(&g_api_lock);\n',
       '        EnterCriticalSection(&g_api_lock);\n        process_frame();\n        lock_stats_report();\n'
       '        LeaveCriticalSection(&g_api_lock);\n'),
      # render_source's cubic interpolation in vectors of four for mono and stereo voices (H700 combat: 6.7 ms of the audio
      # thread a frame): four output samples at a time, positions, indices and fractions computed as the scalar loop
      # does, then its arithmetic lane by lane without fused multiply-add, so the output is the same bit for bit.
      ('''// Under the API lock: one frame of a started source voice into voice->mix, resampled to 48 kHz.
void render_source(''', '''#if defined(PORT_ARM64)
// Four floats at any alignment in a vector register (the game's flags build without compiler headers, so the
// compiler's vector extension rather than arm_neon.h).
typedef float v4f __attribute__((vector_size(16), aligned(4)));

// render_source's interpolation for one or two channels, four output samples at a time (a float operand applies to
// every lane). Returns the position after the frame.
double cubic_frame_vector(s_voice *voice, double position, double step, DWORD need, float volume_from, float volume_to,
                          float fade)
{
    const DWORD channels = voice->channels;
    const float *const fifo = voice->fifo; // (locals: the stores through v4f would reload the voice's fields)
    float *const mix = voice->mix;
    // / 256 as * (1 / 256): exact for a power of two, as the scalar division
    const float per_frame = 1.0f / (float)k_frame_samples, change = volume_to - volume_from;
    v4f index = {0.0f, 1.0f, 2.0f, 3.0f}; // (each lane's j: small integers, exact)
    for (DWORD j = 0; j < k_frame_samples; j += 4, index += 4.0f) {
        v4f t;
        const float *x[4];
        for (DWORD l = 0; l < 4; l++, position += step) {
            DWORD i = (DWORD)position;
            if (i + 2 >= need)
                i = need - 3;
            t[l] = (float)(position - (double)i);
            x[l] = fifo + (i - 1) * channels;
        }
        v4f gain = volume_from + change * (index + 1.0f) * per_frame;
        if (!(fade < 0.0f))
            gain = gain * (fade * (1.0f - index * per_frame));
        // per output sample, its four input frames (of each channel)
        v4f rows[2][4];
        for (int l = 0; l < 4; l++) {
            const v4f low = *(const v4f *)x[l];
            if (channels == 1) {
                rows[0][l] = low;
            } else {
                const v4f high = *(const v4f *)(x[l] + 4);
                rows[0][l] = __builtin_shufflevector(low, high, 0, 2, 4, 6);
                rows[1][l] = __builtin_shufflevector(low, high, 1, 3, 5, 7);
            }
        }
        for (DWORD c = 0; c < channels; c++) {
            // transposed: per input frame, the four output samples
            const v4f *r = rows[c];
            const v4f t01 = __builtin_shufflevector(r[0], r[1], 0, 4, 1, 5), t23 = __builtin_shufflevector(r[2], r[3], 0, 4, 1, 5);
            const v4f u01 = __builtin_shufflevector(r[0], r[1], 2, 6, 3, 7), u23 = __builtin_shufflevector(r[2], r[3], 2, 6, 3, 7);
            const v4f xm1 = __builtin_shufflevector(t01, t23, 0, 1, 4, 5), x0 = __builtin_shufflevector(t01, t23, 2, 3, 6, 7);
            const v4f x1 = __builtin_shufflevector(u01, u23, 0, 1, 4, 5), x2 = __builtin_shufflevector(u01, u23, 2, 3, 6, 7);
            // the scalar loop's expressions, lane by lane
            const v4f c1 = 0.5f * (x1 - xm1);
            const v4f c2 = xm1 - 2.5f * x0 + 2.0f * x1 - 0.5f * x2;
            const v4f c3 = 0.5f * (x2 - xm1) + 1.5f * (x0 - x1);
            *(v4f *)(mix + c * k_frame_samples + j) = (((c3 * t + c2) * t + c1) * t + x0) * gain;
        }
    }
    return position;
}
#endif

// Under the API lock: one frame of a started source voice into voice->mix, resampled to 48 kHz.
void render_source('''),
      ('''    float volume_from = voice->applied_volume, volume_to = voice->volume;
    for (DWORD j = 0; j < k_frame_samples; j++, position += step) {''', '''    float volume_from = voice->applied_volume, volume_to = voice->volume;
#if defined(PORT_ARM64)
    if (channels <= 2)
        position = cubic_frame_vector(voice, position, step, need, volume_from, volume_to, fade);
    else
#endif
    for (DWORD j = 0; j < k_frame_samples; j++, position += step) {'''),
      # The hot per-voice calls without the API lock (HALO3_AUDIO_LOCK_STATS, H700 combat: SetVolume, SetPitch,
      # GetPitch, GetVoiceState and SetVoiceOutputVolume, ~1400 calls a second each, waited ~165 ms a second for the
      # lock the engine holds while it mixes): each reads or writes a voice's own values, which the engine reads once
      # a voice a frame (a change lands a frame sooner or later); a voice is only freed after the game released it.
      ('''    s_api_lock lock;
    s_voice *voice = source_of(pVoice);
    if (voice == 0)
        return E_INVALIDARG;
    BYTE state = voice->state;
    if (voice->packet_count < voice->max_packets)
''', '''    s_voice *voice = source_of(pVoice); // (no API lock: a voice's own values)
    if (voice == 0)
        return E_INVALIDARG;
    BYTE state = __atomic_load_n(&voice->state, __ATOMIC_RELAXED);
    if (__atomic_load_n(&voice->packet_count, __ATOMIC_RELAXED) < voice->max_packets)
'''),
      ('''    s_api_lock lock;
    s_voice *voice = voice_of(pVoice);
    if (voice == 0)
        return E_INVALIDARG;
    voice->start_hold_frames = 0;
    for (DWORD i = 0; i < pVolume->EntryCount; i++) {''', '''    s_voice *voice = voice_of(pVoice); // (no API lock: a voice's own values)
    if (voice == 0)
        return E_INVALIDARG;
    __atomic_store_n(&voice->start_hold_frames, (BYTE)0, __ATOMIC_RELAXED);
    for (DWORD i = 0; i < pVolume->EntryCount; i++) {'''),
      ('''            if (volume.EntryIndex < route.count)
                route.entries[volume.EntryIndex].volume = volume.Volume;''', '''            float value = volume.Volume;
            if (volume.EntryIndex < route.count)
                __atomic_store(&route.entries[volume.EntryIndex].volume, &value, __ATOMIC_RELAXED);'''),
      ('''    s_api_lock lock;
    s_voice *voice = source_of(pVoice);
    if (voice == 0 || pPitch == 0)
        return E_INVALIDARG;
    *pPitch = voice->pitch;''', '''    s_voice *voice = source_of(pVoice); // (no API lock: a voice's own values)
    if (voice == 0 || pPitch == 0)
        return E_INVALIDARG;
    __atomic_load(&voice->pitch, pPitch, __ATOMIC_RELAXED);'''),
      ('''    s_api_lock lock;
    s_voice *voice = source_of(pVoice);
    if (voice == 0)
        return E_INVALIDARG;
    XAUDIOPITCH clamped = Pitch > voice->max_pitch ? voice->max_pitch : Pitch;
    if (voice->pitch != clamped) {
        voice->pitch = clamped;
        voice->pitch_scale = pow(2.0, (double)clamped);
    }''', '''    s_voice *voice = source_of(pVoice); // (no API lock: a voice's own values)
    if (voice == 0)
        return E_INVALIDARG;
    XAUDIOPITCH clamped = Pitch > voice->max_pitch ? voice->max_pitch : Pitch;
    XAUDIOPITCH current;
    __atomic_load(&voice->pitch, &current, __ATOMIC_RELAXED);
    if (current != clamped) {
        double scale = pow(2.0, (double)clamped);
        __atomic_store(&voice->pitch_scale, &scale, __ATOMIC_RELAXED);
        __atomic_store(&voice->pitch, &clamped, __ATOMIC_RELAXED);
    }'''),
      ('''    s_api_lock lock;
    s_voice *voice = source_of(pVoice);
    if (voice == 0)
        return E_INVALIDARG;
    voice->volume = Volume;''', '''    s_voice *voice = source_of(pVoice); // (no API lock: a voice's own values)
    if (voice == 0)
        return E_INVALIDARG;
    __atomic_store(&voice->volume, &Volume, __ATOMIC_RELAXED);'''),
      ('''    DWORD last_stage = 0;
    for (s_voice *voice = g_voices; voice != 0; voice = voice->next) {
        if (voice->type != k_voice_source) {
            memset(voice->mix, 0, voice->channels * k_frame_samples * sizeof(float));
            if (voice->type == k_voice_submix && voice->stage > last_stage)
                last_stage = voice->stage;
        }
    }
    for (s_voice *voice = g_voices; voice != 0; voice = voice->next) {
        if (voice->type != k_voice_source)
            continue;
        call_process_callback(voice);
        process_source(voice);
    }
    for (DWORD stage = 0; stage <= last_stage; stage++) {
        for (s_voice *voice = g_voices; voice != 0; voice = voice->next) {
            if (voice->type != k_voice_submix || voice->stage != stage)
                continue;
            call_process_callback(voice);
            run_effects(voice);
            if (g_trace)
                trace_frame(voice);
            route(voice);
        }
    }
''', '''    DWORD last_stage = 0, count = 0;
    for (s_voice *voice = g_voices; voice != 0; voice = voice->next) {
        count++;
        if (voice->type != k_voice_source) {
            memset(voice->mix, 0, voice->channels * k_frame_samples * sizeof(float));
            if (voice->type == k_voice_submix && voice->stage > last_stage)
                last_stage = voice->stage;
        }
    }
    // the frame's voices as they are now (a window may change the list): without room for them, no windows
    if (count > g_frame_capacity) {
        DWORD capacity = g_frame_capacity != 0 ? g_frame_capacity : 64;
        while (capacity < count)
            capacity *= 2;
        s_voice **voices = (s_voice **)allocate(capacity * (DWORD)sizeof(s_voice *));
        if (voices != 0) {
            release(g_frame_voices);
            g_frame_voices = voices;
            g_frame_capacity = capacity;
        }
    }
    if (count > g_frame_capacity) {
        for (s_voice *voice = g_voices; voice != 0; voice = voice->next) {
            if (voice->type != k_voice_source)
                continue;
            call_process_callback(voice);
            process_source(voice);
        }
        for (DWORD stage = 0; stage <= last_stage; stage++) {
            for (s_voice *voice = g_voices; voice != 0; voice = voice->next) {
                if (voice->type != k_voice_submix || voice->stage != stage)
                    continue;
                call_process_callback(voice);
                run_effects(voice);
                if (g_trace)
                    trace_frame(voice);
                route(voice);
            }
        }
    } else {
        DWORD n = 0;
        for (s_voice *voice = g_voices; voice != 0; voice = voice->next)
            g_frame_voices[n++] = voice;
        g_frame_active = true;
        for (DWORD i = 0; i < n; i++) {
            s_voice *voice = g_frame_voices[i];
            if (voice->type != k_voice_source)
                continue;
            api_window();
            if (voice->magic != k_voice_magic)
                continue;
            call_process_callback(voice);
            if (voice->magic == k_voice_magic)
                process_source(voice);
        }
        for (DWORD stage = 0; stage <= last_stage; stage++) {
            for (DWORD i = 0; i < n; i++) {
                s_voice *voice = g_frame_voices[i];
                if (voice->type != k_voice_submix || voice->stage != stage)
                    continue;
                api_window();
                if (voice->magic != k_voice_magic)
                    continue;
                call_process_callback(voice);
                if (voice->magic != k_voice_magic)
                    continue;
                run_effects(voice);
                if (g_trace)
                    trace_frame(voice);
                route(voice);
            }
        }
    }
'''),
      ('''    run_engine_callbacks(XAUDIOENGINECALLBACKTYPE_FRAMEEND);
}
''', '''    run_engine_callbacks(XAUDIOENGINECALLBACKTYPE_FRAMEEND);
    g_frame_active = false;
    while (g_released != 0) {
        s_voice *next = g_released->next;
        free_voice(g_released);
        g_released = next;
    }
}
'''),
      ('// Under the API lock: one XAudio frame, into g_output (6 channels, interleaved).\nvoid process_frame()\n',
       '// Between two voices of a frame: a game thread waiting for the API lock takes it (process_frame holds it otherwise,\n'
       '// from engine_thread). Waits for one of them to get in, a fraction of a millisecond at most.\n'
       'void api_window()\n{\n'
       '    const LONG waiting = g_api_waiting;\n'
       '    if (waiting <= 0)\n        return;\n'
       '    LeaveCriticalSection(&g_api_lock);\n'
       '    for (int i = 0; i < 256 && g_api_waiting >= waiting; i++)\n        SwitchToThread();\n'
       '    EnterCriticalSection(&g_api_lock);\n}\n\n'
       'void free_voice(s_voice *voice);\n\n'
       '// Under the API lock: one XAudio frame, into g_output (6 channels, interleaved).\nvoid process_frame()\n'),
      ('''    free_voice(voice);
    return 0;
}
''', '''    if (g_frame_active) {
        // the engine's frame may still hold it (a window): marked here, freed when the frame ends
        voice->magic = 0;
        voice->next = g_released;
        g_released = voice;
    } else {
        free_voice(voice);
    }
    return 0;
}
'''),
      ('    case XAUDIOLOCKTYPE_LOCK:\n        EnterCriticalSection(lock);\n',
       '    case XAUDIOLOCKTYPE_LOCK:\n        if (lock == &g_api_lock)\n            enter_api_lock();\n'
       '        else\n            EnterCriticalSection(lock);\n'),
      ('    free_voice(g_master);\n    g_master = 0;\n',
       '    free_voice(g_master);\n    g_master = 0;\n    release(g_frame_voices);\n    g_frame_voices = 0;\n'
       '    g_frame_capacity = 0;\n'))

# The sound engine as Gemini rewrote it (2026-12-20, NEON decoder / mixer / reverb; the port's src/audio/): it was
# written from this script's own output for these files, so it carries every sound patch above and replaces their
# result. Handheld, first measurement: 0.91 ms per 256-sample block against 2.52, output within 2.9e-06 of the original
# in its test scenes; the merged engine (with the freeze fix) stays within 7.2e-06 across the sound bench's scenes. A
# voice stopped mid-frame no longer stays STOPPING (that froze checkpoint reloads; the sound bench's freeze test passes
# 672 of 672 threaded trials). Edit src/audio/, not the patches above.
for name in ('xaudio_engine.cpp', 'xma_decoder.c', 'waves_bypass.c', 'xaudio_dsp.c', 'xaudio_dsp.h'):
    write('port/sdk/audio/' + name, open(os.path.join(SRC, 'audio', name), newline='').read())

patch('port/sdk/runtime/input_linux.c',
      ('static int text_starts_with(const char *s, const char *prefix)\n'
       '{\n'
       '    for (; *prefix != 0; s++, prefix++)\n'
       '        if (*s != *prefix)\n'
       '            return 0;\n'
       '    return 1;\n'
       '}\n',
       'static int text_starts_with(const char *s, const char *prefix)\n'
       '{\n'
       '    for (; *prefix != 0; s++, prefix++)\n'
       '        if (*s != *prefix)\n'
       '            return 0;\n'
       '    return 1;\n'
       '}\n'
       '\n'
       'static int is_anbernic_h700_pad(const char *name, const unsigned char *axis_codes, unsigned axis_count,\n'
       '                                const unsigned short *button_codes, unsigned button_count)\n'
       '{\n'
       '    int has_xy = 0, has_z = 0, has_c = 0, has_z_btn = 0;\n'
       '    for (unsigned i = 0; i < axis_count && i < ABS_CNT; i++) {\n'
       '        if (axis_codes[i] == ABS_X || axis_codes[i] == ABS_Y)\n'
       '            has_xy = 1;\n'
       '        else if (axis_codes[i] == ABS_Z)\n'
       '            has_z = 1;\n'
       '    }\n'
       '    for (unsigned i = 0; i < button_count && i < PORT_JS_BUTTON_MAX; i++) {\n'
       '        if (button_codes[i] == BTN_C)\n'
       '            has_c = 1;\n'
       '        else if (button_codes[i] == BTN_Z)\n'
       '            has_z_btn = 1;\n'
       '    }\n'
       '    if (!has_c || !has_z_btn)\n'
       '        return 0;\n'
       '    return (!has_xy && has_z) || text_starts_with(name, "Anbernic RG");\n'
       '}\n'
       '\n'
       'static unsigned int anbernic_h700_button_bit(unsigned short code)\n'
       '{\n'
       '    switch (code) {\n'
       '    case BTN_EAST:   return PORT_XINPUT_A;              // 305: physical bottom (B) -> Xbox A\n'
       '    case BTN_SOUTH:  return PORT_XINPUT_B;              // 304: physical right  (A) -> Xbox B\n'
       '    case BTN_C:      return PORT_XINPUT_X;              // 306: physical left   (Y) -> Xbox X\n'
       '    case BTN_NORTH:  return PORT_XINPUT_Y;              // 307: physical top    (X) -> Xbox Y\n'
       '    case BTN_WEST:   return PORT_XINPUT_LEFT_SHOULDER;  // 308: L1 -> LB\n'
       '    case BTN_Z:      return PORT_XINPUT_RIGHT_SHOULDER; // 309: R1 -> RB\n'
       '    case BTN_TL:     return PORT_XINPUT_BACK;           // 310: SELECT -> Back\n'
       '    case BTN_TR:     return PORT_XINPUT_START;          // 311: START -> Start\n'
       '    case BTN_TL2:    return PORT_XINPUT_GUIDE;          // 312: MENU -> Xbox Guide\n'
       '    case BTN_TR2:    return PORT_XINPUT_LEFT_THUMB;     // 313: L3 -> LS\n'
       '    case BTN_SELECT: return PORT_JS_DIGITAL_LT;         // 314: L2 -> LT\n'
       '    case BTN_START:  return PORT_JS_DIGITAL_RT;         // 315: R2 -> RT\n'
       '    case BTN_MODE:   return PORT_XINPUT_RIGHT_THUMB;    // 316: R3 -> RS\n'
       '    default: return 0;\n'
       '    }\n'
       '}\n'
       '\n'
       'static signed char anbernic_h700_axis_role(unsigned char code)\n'
       '{\n'
       '    switch (code) {\n'
       '    case ABS_Z:     return k_axis_lx;\n'
       '    case ABS_RX:    return k_axis_ly;\n'
       '    case ABS_RY:    return k_axis_rx;\n'
       '    case ABS_RZ:    return k_axis_ry;\n'
       '    case ABS_HAT0X: return k_axis_hat_x;\n'
       '    case ABS_HAT0Y: return k_axis_hat_y;\n'
       '    default: return k_axis_none;\n'
       '    }\n'
       '}\n'),
      ('static int classify_gamepad(int fd, int js_index)\n'
       '{\n'
       '    unsigned char axis_count = 0, button_count = 0;\n'
       '    unsigned char axis_codes[ABS_CNT];\n'
       '    unsigned short button_codes[KEY_MAX - BTN_MISC + 1];\n'
       '    if (ioctl(fd, JSIOCGAXES, &axis_count) >= 0 && ioctl(fd, JSIOCGBUTTONS, &button_count) >= 0 &&\n'
       '        ioctl(fd, JSIOCGAXMAP, axis_codes) >= 0 && ioctl(fd, JSIOCGBTNMAP, button_codes) >= 0) {\n'
       '        int has_pedals = 0;\n'
       '        for (unsigned i = 0; i < axis_count && i < ABS_CNT; i++)\n'
       '            has_pedals |= axis_codes[i] == ABS_GAS || axis_codes[i] == ABS_BRAKE;\n'
       '        unsigned mapped_buttons = 0, stick_axes = 0;\n'
       '        for (unsigned i = 0; i < button_count && i < PORT_JS_BUTTON_MAX; i++) {\n'
       '            const unsigned int bit = button_bit(button_codes[i]);\n'
       '            if (bit != 0 && bit != PORT_JS_DIGITAL_LT && bit != PORT_JS_DIGITAL_RT)\n'
       '                mapped_buttons++;\n'
       '        }\n'
       '        for (unsigned i = 0; i < axis_count && i < ABS_CNT; i++) {\n'
       '            const signed char role = axis_role(axis_codes[i], has_pedals);\n'
       '            if (role == k_axis_lx || role == k_axis_ly || role == k_axis_rx || role == k_axis_ry ||\n'
       '                role == k_axis_hat_x || role == k_axis_hat_y)\n'
       '                stick_axes++;\n'
       '        }\n'
       '        if (mapped_buttons < 2 || stick_axes < 2)\n'
       '            return 0;\n'
       '    }\n'
       '    char vendor[16] = "", product[16] = "";\n'
       '    if (read_sysfs_id(js_index, "vendor", vendor, sizeof(vendor)) &&\n'
       '        read_sysfs_id(js_index, "product", product, sizeof(product)) &&\n'
       '        text_starts_with(vendor, "28de") && text_starts_with(product, "11ff"))\n'
       '        return 1;\n'
       '    char name[128] = "";\n'
       '    if (ioctl(fd, JSIOCGNAME(sizeof(name)), name) >= 0) {\n'
       '        name[sizeof(name) - 1] = 0;\n'
       '        if (text_starts_with(name, "Microsoft X-Box 360 pad "))\n'
       '            return 1;\n'
       '    }\n'
       '    return 2;\n'
       '}\n',
       'static int classify_gamepad(int fd, int js_index)\n'
       '{\n'
       '    char name[128] = "";\n'
       '    if (ioctl(fd, JSIOCGNAME(sizeof(name)), name) >= 0)\n'
       '        name[sizeof(name) - 1] = 0;\n'
       '    unsigned char axis_count = 0, button_count = 0;\n'
       '    unsigned char axis_codes[ABS_CNT];\n'
       '    unsigned short button_codes[KEY_MAX - BTN_MISC + 1];\n'
       '    if (ioctl(fd, JSIOCGAXES, &axis_count) >= 0 && ioctl(fd, JSIOCGBUTTONS, &button_count) >= 0 &&\n'
       '        ioctl(fd, JSIOCGAXMAP, axis_codes) >= 0 && ioctl(fd, JSIOCGBTNMAP, button_codes) >= 0) {\n'
       '        const int h700 = is_anbernic_h700_pad(name, axis_codes, axis_count, button_codes, button_count);\n'
       '        int has_pedals = 0;\n'
       '        for (unsigned i = 0; i < axis_count && i < ABS_CNT; i++)\n'
       '            has_pedals |= axis_codes[i] == ABS_GAS || axis_codes[i] == ABS_BRAKE;\n'
       '        unsigned mapped_buttons = 0, stick_axes = 0;\n'
       '        for (unsigned i = 0; i < button_count && i < PORT_JS_BUTTON_MAX; i++) {\n'
       '            const unsigned int bit = h700 ? anbernic_h700_button_bit(button_codes[i]) : button_bit(button_codes[i]);\n'
       '            if (bit != 0 && bit != PORT_JS_DIGITAL_LT && bit != PORT_JS_DIGITAL_RT)\n'
       '                mapped_buttons++;\n'
       '        }\n'
       '        for (unsigned i = 0; i < axis_count && i < ABS_CNT; i++) {\n'
       '            const signed char role = h700 ? anbernic_h700_axis_role(axis_codes[i]) : axis_role(axis_codes[i], has_pedals);\n'
       '            if (role == k_axis_lx || role == k_axis_ly || role == k_axis_rx || role == k_axis_ry ||\n'
       '                role == k_axis_hat_x || role == k_axis_hat_y)\n'
       '                stick_axes++;\n'
       '        }\n'
       '        if (mapped_buttons < 2 || stick_axes < 2)\n'
       '            return 0;\n'
       '    }\n'
       '    char vendor[16] = "", product[16] = "";\n'
       '    if (read_sysfs_id(js_index, "vendor", vendor, sizeof(vendor)) &&\n'
       '        read_sysfs_id(js_index, "product", product, sizeof(product)) &&\n'
       '        text_starts_with(vendor, "28de") && text_starts_with(product, "11ff"))\n'
       '        return 1;\n'
       '    if (text_starts_with(name, "Microsoft X-Box 360 pad "))\n'
       '        return 1;\n'
       '    return 2;\n'
       '}\n'),
      ('    int has_pedals = 0;\n'
       '    for (unsigned i = 0; i < axis_count && i < ABS_CNT; i++)\n'
       '        has_pedals |= axis_codes[i] == ABS_GAS || axis_codes[i] == ABS_BRAKE;\n'
       '    for (unsigned i = 0; i < ABS_CNT; i++)\n'
       '        g_pads[user].axis_roles[i] = i < axis_count ? axis_role(axis_codes[i], has_pedals) : k_axis_none;\n'
       '    for (unsigned i = 0; i < PORT_JS_BUTTON_MAX; i++)\n'
       '        g_pads[user].button_bits[i] = i < button_count ? button_bit(button_codes[i]) : 0;\n'
       '    char name[128] = "";\n'
       '    ioctl(fd, JSIOCGNAME(sizeof(name)), name);\n'
       '    name[sizeof(name) - 1] = 0;\n'
       '    char line[224] = "port: input: controller ";\n'
       '    append_uint(line, sizeof(line), (unsigned)user);\n'
       '    append(line, sizeof(line), " (/dev/input/js");\n'
       '    append_uint(line, sizeof(line), (unsigned)g_pads[user].js_index);\n'
       '    append(line, sizeof(line), "): ");\n'
       '    append(line, sizeof(line), name);\n'
       '    append(line, sizeof(line), "\\n");\n',
       '    char name[128] = "";\n'
       '    ioctl(fd, JSIOCGNAME(sizeof(name)), name);\n'
       '    name[sizeof(name) - 1] = 0;\n'
       '    const int h700 = is_anbernic_h700_pad(name, axis_codes, axis_count, button_codes, button_count);\n'
       '    int has_pedals = 0;\n'
       '    for (unsigned i = 0; i < axis_count && i < ABS_CNT; i++)\n'
       '        has_pedals |= axis_codes[i] == ABS_GAS || axis_codes[i] == ABS_BRAKE;\n'
       '    for (unsigned i = 0; i < ABS_CNT; i++)\n'
       '        g_pads[user].axis_roles[i] = i < axis_count\n'
       '            ? (h700 ? anbernic_h700_axis_role(axis_codes[i]) : axis_role(axis_codes[i], has_pedals))\n'
       '            : k_axis_none;\n'
       '    for (unsigned i = 0; i < PORT_JS_BUTTON_MAX; i++)\n'
       '        g_pads[user].button_bits[i] = i < button_count\n'
       '            ? (h700 ? anbernic_h700_button_bit(button_codes[i]) : button_bit(button_codes[i]))\n'
       '            : 0;\n'
       '    char line[224] = "port: input: controller ";\n'
       '    append_uint(line, sizeof(line), (unsigned)user);\n'
       '    append(line, sizeof(line), " (/dev/input/js");\n'
       '    append_uint(line, sizeof(line), (unsigned)g_pads[user].js_index);\n'
       '    append(line, sizeof(line), "): ");\n'
       '    append(line, sizeof(line), name);\n'
       '    if (h700)\n'
       '        append(line, sizeof(line), " [Anbernic H700 Xbox layout]");\n'
       '    append(line, sizeof(line), "\\n");\n'))
# Test runs: HALO3_AUTOPILOT steers controller 0's sticks from the player's own position and aim (src/input_autopilot.inc:
# "hunt" fights the nearest enemy AI, or waypoints / a patrol; the timed scripts alone walked into water and rocks on
# the handheld); HALO3_AUTOPILOT_LOG=N logs where the player is every N gamepad updates. Its line tests run in the game
# tick (the ai.cpp hook below).
patch('tu/blamlibxbox/input_xinput.cpp',
      ('#include <string.h>\nstruct debug_gamepad_data;\n',
       '#include <string.h>\n'
       '#include <math.h>\n'
       '#include <stdarg.h>\n'
       '#include <stdio.h>\n'
       '#include <stdlib.h>\n'
       '#include "game/players.h"\n'
       '#include "game/player_access.h"\n'
       '#include "game/player_types.h"\n'
       '#include "game/game_state_accessors.h"\n'
       '#include "game/game_allegiance.h"\n'
       '#include "memory/tls_globals.h"\n'
       '#include "objects/object_header.h"\n'
       '#include "objects/objects.h"\n'
       '#include "objects/object_datum.h"\n'
       '#include "objects/object_iterator.h"\n'
       '#include "units/unit_types.h"\n'
       '#include "ai/ai.h"\n'
       'struct debug_gamepad_data;\n'
       'extern "C" void port_write_error(const char *text); // (port_runtime.h: stderr)\n'
       '\n' + open(os.path.join(SRC, 'input_autopilot.inc'), newline='').read()),
      ('    unsigned long status = XInputGetState(user_index, &input);\n'
       '    if (status == 0) {\n',
       '    unsigned long status = XInputGetState(user_index, &input);\n'
       '    if (status == 0 && user_index == 0)\n'
       '        autopilot_update(&input);\n'
       '    if (status == 0) {\n'))
# (the autopilot's line tests: after the AI's, in the game tick)
patch('tu/ailibxbox/ai.cpp',
      ('void ai_update(void)\n{\n',
       'extern "C" void autopilot_ai_tick(void); // (input_xinput.cpp: HALO3_AUTOPILOT)\n'
       'void ai_update(void)\n{\n'),
      ('            flocks_update();\n            ai_globals->initialized = true;\n',
       '            flocks_update();\n            ai_globals->initialized = true;\n            autopilot_ai_tick();\n'))
# Files earlier rounds changed that the port no longer needs: back to upstream.
for rel in ('include/physics/havok_tag_unpack_64.h', 'port/sdk/xam/guide.h',
            # (handheld experiments measured and dropped: single pass, no normal target, selective albedo pass)
            'tu/graphicslibxbox/render_objects.cpp', 'tu/graphicslibxbox/render_player_view.cpp',
            'tu/graphicslibxbox/render_method_submit.cpp',
            'tu/graphicslibxbox/rasterizer_implicit_geometry.cpp'):
    write(rel, head(rel))
stale = os.path.join(REPO, 'port/probe/probe_a64.sh')
if os.path.exists(stale):
    subprocess.run(['git', '-C', REPO, 'rm', '-q', '--cached', '--ignore-unmatch', 'port/probe/probe_a64.sh'], check=True)
    os.remove(stale)
    print('removed port/probe/probe_a64.sh')
# The main thread's CPU work (Codex, 2026-12-20, codex-cpu 925645a..49a61a0 with the fixes from an independent review): a diff against this
# script's own output, applied last. Mirror copies in 64 KiB chunks claimed by the caller and helpers alike, cheaper
# slot / BSP / path / resource lookups, inlined VMX loads, shuffles and sweeps, temporary arrays no longer cleared
# before they are filled. Same results bit for bit in its focused PC checks; one pair of handheld hunts against as35:
# 62.0 / 59.5 -> 41.9 / 44.4 ms a frame. Edit the diff's files through src/game_cpu.diff. Files it touches that this
# script did not write go back to HEAD (or away, if new) first, so a second run does not apply it twice: run it on an
# upstream checkout you do not edit by hand.
def apply_diff(path):
    text = open(path, newline='').read()
    for rel in re.findall(r'^diff --git a/(\S+) b/', text, re.M):
        if rel in WRITTEN:  # already its patched form from this run
            continue
        known = subprocess.run(['git', '-C', REPO, 'cat-file', '-e', 'HEAD:' + rel], capture_output=True).returncode == 0
        full = os.path.join(REPO, rel)
        if known:
            write(rel, head(rel))
        elif os.path.exists(full):
            os.remove(full)
    subprocess.run(['git', '-C', REPO, 'apply', '--whitespace=nowarn', path], check=True)
    print('applied', os.path.basename(path))


apply_diff(os.path.join(SRC, 'game_cpu.diff'))
# New files enter `git diff` as intent-to-add.
subprocess.run(['git', '-C', REPO, 'add', '-N', 'port/build/toolchains/aarch64-linux-gnu.cmake', 'port/build/ms-libc-map.sh',
                'port/sdk/runtime/ms_libc_direct_a64.txt', 'port/sdk/runtime/null_frame_stats.c',
                'include/cseries/port_optimization.h']
               + ['port/sdk/d3d/' + name for name in GLES_FILES], check=True)
print('patch_arm64: done')
