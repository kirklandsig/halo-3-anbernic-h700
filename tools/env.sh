# Source from WSL: the toolchain for the H700 Halo 3 build.
export H3=~/h700/halo3
export H3B=$H3/build-pc/a64
export HALO3_SYSROOT=~/halo/deps/bullseye-arm64/sysroot
# Debian 11's arm64 FreeType headers (libfreetype-dev 2.10.4+dfsg-1+deb11u1, sha256-checked against the Packages index):
# upstream requires them at configure time; the game dlopens the device's libfreetype.so.6.
export H3_FREETYPE_INCLUDE=~/h700/deps/freetype-arm64/root/usr/include/freetype2
export PATH=/usr/lib/llvm-22/bin:$HOME/h700/deps/odin:$PATH
