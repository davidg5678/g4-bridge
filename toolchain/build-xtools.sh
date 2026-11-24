#!/bin/sh
# Builds Iain Sandoe's darwin-xtools (cctools + ld64-253.9 with PPC support)
# natively on an Apple Silicon Mac, installing into toolchain/prefix.
set -e
T=$(cd "$(dirname "$0")" && pwd)
SRC=$T/src/darwin-xtools
[ -d "$SRC" ] || git clone --branch darwin-xtools-1-1-0 --depth 1 https://github.com/iains/darwin-xtools.git "$SRC"
git -C "$SRC" checkout -q darwin-xtools-1-1-0
git -C "$SRC" apply --check "$T/patches/darwin-xtools-1-1-0-arm64-host.patch" 2>/dev/null \
  && git -C "$SRC" apply "$T/patches/darwin-xtools-1-1-0-arm64-host.patch"
mkdir -p "$T/build/xtools" && cd "$T/build/xtools"
cmake -G "Unix Makefiles" -DCMAKE_INSTALL_PREFIX="$T/prefix" -DCMAKE_BUILD_TYPE=MinSizeRel \
  -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
  -DCMAKE_C_FLAGS="-Wno-error=implicit-function-declaration -Wno-error=int-conversion -Wno-error=incompatible-function-pointer-types" \
  "$SRC"
# ld_classic (cctools/ld) doesn't build on arm64 and isn't needed for ppc user space.
make -k -j"$(sysctl -n hw.ncpu)" || true
for t in ld as ar ranlib nm otool lipo strip libtool install_name_tool; do
  [ -x bin/$t ] || { echo "missing $t"; exit 1; }
done
touch bin/ld_classic   # placeholder so cmake --install proceeds
cmake --install . || true
rm -f "$T/prefix/bin/ld_classic"
echo "xtools installed in $T/prefix/bin"
