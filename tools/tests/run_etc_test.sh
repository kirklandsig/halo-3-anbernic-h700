#!/usr/bin/env bash
# WSL: builds and runs etc_test.cpp on Mesa's llvmpipe (software: never the PC's GPU).
set -euo pipefail
cd "$(dirname "$0")"
export PATH=/usr/lib/llvm-22/bin:$PATH
clang++ -O2 -I../../src etc_test.cpp ../../src/gles_gl.cpp -ldl -o ~/h700/h3tools/etc_test
LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe EGL_PLATFORM=surfaceless ~/h700/h3tools/etc_test
