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


def write(rel, text, mode=None):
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
       '    pack->module_code[module_index] = NULL;\n}\n'))

patch('port/sdk/d3d/vulkan_device.cpp',
      ('#include "vulkan_device.h"\n', '#include "vulkan_device.h"\n#if defined(__aarch64__)\n#include <arm_neon.h>\n#endif\n'),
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
       '            gpu_buffer_destroy(g_gpu, g_textures.items[i].readback_older);\n'))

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
       '    if (gpu())\n        port_vk_present(pFrontBuffer);\n    else\n        port_null_frame_stats();\n'))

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
                '        for (;;)\n#ifdef PORT_ARM64\n            __asm__ volatile("nop");\n#else\n            __asm nop;\n#endif\n'))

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
GLES_FILES = ('gles_backend.cpp', 'gles_gl.cpp', 'gles_gl.h', 'gles_bcn.h', 'gles_etc.h')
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
       'extern const void *g_gles_block_ring[2], *g_gles_block_cpu[2];\n'))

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
       'HANDHELD_SETTING(int, port_config_particles, (int)handheld_value("HALO3_PARTICLES", 1, 0, 1, handheld_flag_of))\n'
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
       '                 (float)handheld_value("HALO3_INSTANCE_NEAR", 0, 0, 100000, decimal_of) / 100.0f)\n'))
# HALO3_INSTANCE_SCALE fades instances by screen size, so a fern two metres away went with the distant pines: within
# HALO3_INSTANCE_NEAR world units of the camera an instance keeps its full fade range
patch('tu/blamlibxbox/visibility_collection_structure.cpp',
      ('#include <ppcintrinsics.h>\n',
       '#include <ppcintrinsics.h>\n#if !defined(_XBOX) || defined(__clang__)\n'
       'extern "C" float __cdecl port_config_instance_near(void); // HALO3_INSTANCE_NEAR (patch_arm64.py)\n#endif\n'),
      ('   diameter=(long)((float)diameter*scale);\n',
       '#if !defined(_XBOX) || defined(__clang__)\n'
       '   const float near_units=port_config_instance_near();\n'
       '   const real_point3d *eye=&view->render_camera_state.position;\n'
       '   const float dx=geometry->world_bounding_sphere_center.x-eye->x,dy=geometry->world_bounding_sphere_center.y-eye->y,\n'
       '               dz=geometry->world_bounding_sphere_center.z-eye->z,reach=near_units+geometry->world_bounding_sphere_radius;\n'
       '   if(!(near_units>0.0f && dx*dx+dy*dy+dz*dz<reach*reach))\n'
       '#endif\n'
       '   diameter=(long)((float)diameter*scale);\n'))
patch('tu/blamlibxbox/main_render.cpp',
      ('extern "C" int __cdecl port_config_splitscreen_full_quality(void);\n#endif\n',
       'extern "C" int __cdecl port_config_splitscreen_full_quality(void);\n'
       'extern "C" int __cdecl port_config_render_tier(void); // HALO3_RENDER_TIER (patch_arm64.py, handheld detail)\n'
       'extern "C" float __cdecl port_config_detail_scale(void); // HALO3_DETAIL_SCALE (ditto)\n'
       'extern "C" float __cdecl port_config_lod_scale(void); // HALO3_LOD_SCALE (ditto)\n'
       'extern "C" float __cdecl port_config_decorator_scale(void); // HALO3_DECORATOR_SCALE (ditto)\n'
       'extern "C" float __cdecl port_config_instance_scale(void); // HALO3_INSTANCE_SCALE (ditto)\n'
       'extern "C" float __cdecl port_config_object_scale(void); // HALO3_OBJECT_SCALE (ditto)\n#endif\n'),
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
      ('extern "C" void particle_system_render(c_particle_system *system, long user_index, bool first_person, long pass)\n{\n',
       '#if !defined(_XBOX) || defined(__clang__)\n'
       'extern "C" int __cdecl port_config_particles(void); // HALO3_PARTICLES (patch_arm64.py, handheld detail)\n#endif\n'
       'extern "C" void particle_system_render(c_particle_system *system, long user_index, bool first_person, long pass)\n{\n'
       '#if !defined(_XBOX) || defined(__clang__)\n    if (port_config_particles() == 0)\n        return;\n#endif\n'))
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
# Files earlier rounds changed that the port no longer needs: back to upstream.
for rel in ('include/physics/havok_tag_unpack_64.h', 'port/sdk/xam/guide.h',
            # (handheld experiments measured and dropped: single pass, no normal target, selective albedo pass)
            'tu/graphicslibxbox/render_objects.cpp', 'tu/graphicslibxbox/render_player_view.cpp',
            'tu/graphicslibxbox/render_structure.cpp', 'tu/graphicslibxbox/render_method_submit.cpp',
            'tu/graphicslibxbox/rasterizer_implicit_geometry.cpp'):
    write(rel, head(rel))
stale = os.path.join(REPO, 'port/probe/probe_a64.sh')
if os.path.exists(stale):
    subprocess.run(['git', '-C', REPO, 'rm', '-q', '--cached', '--ignore-unmatch', 'port/probe/probe_a64.sh'], check=True)
    os.remove(stale)
    print('removed port/probe/probe_a64.sh')
# New files enter `git diff` as intent-to-add.
subprocess.run(['git', '-C', REPO, 'add', '-N', 'port/build/toolchains/aarch64-linux-gnu.cmake', 'port/build/ms-libc-map.sh',
                'port/sdk/runtime/ms_libc_direct_a64.txt', 'port/sdk/runtime/null_frame_stats.c']
               + ['port/sdk/d3d/' + name for name in GLES_FILES], check=True)
print('patch_arm64: done')
