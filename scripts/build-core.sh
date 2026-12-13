#!/usr/bin/env bash
# Cross-compiles the C++ core and drops libomegacore.so into the app.
# OMEGA_ARCH: arm (TV, default), x86 (TV 7-9 emulators) or x86_64 (TV 10 emulator).
set -euo pipefail
cd "$(dirname "$0")/.."

ARCH="${OMEGA_ARCH:-arm}"
case "$ARCH" in
  arm) TOOLCHAIN=tizen-armel; STRIP=arm-linux-gnueabi-strip ;;
  x86) TOOLCHAIN=tizen-x86; STRIP=i686-linux-gnu-strip ;;
  x86_64) TOOLCHAIN=tizen-x86_64; STRIP=strip ;;
  *) echo "unknown OMEGA_ARCH=$ARCH (arm, x86, x86_64)" >&2; exit 1 ;;
esac
OUT="build/core-$ARCH"

mkdir -p build/cargo-home
docker build -q -t forgetube-toolchain toolchain/ >/dev/null
docker run --rm -u "$(id -u):$(id -g)" -e CARGO_HOME=/src/build/cargo-home -v "$PWD:/src" -w /src forgetube-toolchain sh -c "
  cmake -S core -B $OUT -DCMAKE_TOOLCHAIN_FILE=/src/toolchain/$TOOLCHAIN.cmake -DCMAKE_BUILD_TYPE=Release >/dev/null &&
  cmake --build $OUT -- -j\"\$(nproc)\" &&
  $STRIP $OUT/libomegacore.so &&
  file $OUT/libomegacore.so"

[ -s "$OUT/libomegacore.so" ] || { echo "error: $OUT/libomegacore.so was not produced" >&2; exit 1; }

# Ensure libomegacore.so does not pull in glibc symbols newer than the toolchain baseline (bookworm = 2.36).
MAX_GLIBC="${OMEGA_MAX_GLIBC:-2.36}"
NEWER=$(readelf --dyn-syms -W "$OUT/libomegacore.so" | grep -oE '@GLIBC_[0-9.]+' | sort -u | sed 's/@GLIBC_//' |
  while read -r v; do [ "$(printf '%s\n%s\n' "$v" "$MAX_GLIBC" | sort -V | tail -n1)" != "$MAX_GLIBC" ] && echo "$v"; done || true)
if [ -n "$NEWER" ]; then
  echo "libomegacore.so needs glibc newer than $MAX_GLIBC (target TVs cannot load it):" >&2
  readelf --dyn-syms -W "$OUT/libomegacore.so" | grep -E "@GLIBC_($(echo $NEWER | tr ' ' '|' | sed 's/\./\\./g'))" >&2
  exit 1
fi

mkdir -p app/ForgeTube/lib
cp "$OUT/libomegacore.so" app/ForgeTube/lib/
echo "-> app/ForgeTube/lib/libomegacore.so ($ARCH)"
