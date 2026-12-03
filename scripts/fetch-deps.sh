#!/usr/bin/env bash
# Downloads pinned third-party sources into build/deps (not committed).
set -euo pipefail
cd "$(dirname "$0")/.."

MBEDTLS_VERSION=4.1.2
JSON_VERSION=3.12.0
QUICKJS_VERSION=0.18.0
EJS_VERSION=0.8.0
ZLIB_VERSION=1.4
YYJSON_VERSION=0.12.0
OPUS_VERSION=1.6.1
FAAD2_VERSION=2.11.4
DEPS=build/deps
mkdir -p "$DEPS"

fetch() {
  curl -fsSL --retry 4 --retry-delay 2 --retry-connrefused "$@"
}

extract_tar() {
  local url="$1" tar_flag="$2" target="$3"
  if [ -d "$target" ]; then
    return 0
  fi
  local tmp name
  tmp=$(mktemp -d "$DEPS/.tmp.XXXXXX")
  name=$(basename "$target")
  if ! fetch "$url" | tar "$tar_flag" -C "$tmp" || [ ! -d "$tmp/$name" ]; then
    rm -rf "$tmp"
    echo "error: failed to fetch/extract $url -> $target" >&2
    return 1
  fi
  mv "$tmp/$name" "$target"
  rm -rf "$tmp"
}

fetch_file() {
  local url="$1" target="$2"
  if [ -s "$target" ]; then
    return 0
  fi
  mkdir -p "$(dirname "$target")"
  local tmp="${target}.tmp"
  if ! fetch -o "$tmp" "$url" || [ ! -s "$tmp" ]; then
    rm -f "$tmp"
    echo "error: failed to fetch $url -> $target" >&2
    return 1
  fi
  mv "$tmp" "$target"
}

extract_tar \
  "https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-$MBEDTLS_VERSION/mbedtls-$MBEDTLS_VERSION.tar.bz2" \
  "-xj" \
  "$DEPS/mbedtls-$MBEDTLS_VERSION"

fetch_file \
  "https://github.com/nlohmann/json/releases/download/v$JSON_VERSION/json.hpp" \
  "$DEPS/nlohmann/json.hpp"

# QuickJS-ng (MIT): runs YouTube's player JS to decipher stream URLs of the fallback client.
extract_tar \
  "https://github.com/quickjs-ng/quickjs/archive/refs/tags/v$QUICKJS_VERSION.tar.gz" \
  "-xz" \
  "$DEPS/quickjs-$QUICKJS_VERSION"

# zlib (zlib license): gzip decompression for InnerTube / config HTTP responses.
extract_tar \
  "https://github.com/madler/zlib/releases/download/v$ZLIB_VERSION/zlib-$ZLIB_VERSION.tar.gz" \
  "-xz" \
  "$DEPS/zlib-$ZLIB_VERSION"

# yyjson (MIT): single-arena JSON parser for large InnerTube responses.
extract_tar \
  "https://github.com/ibireme/yyjson/archive/refs/tags/$YYJSON_VERSION.tar.gz" \
  "-xz" \
  "$DEPS/yyjson-$YYJSON_VERSION"

# Opus 1.6.1 (BSD-3) & FAAD2 2.11.4 (GPLv2+): floating-point audio decoders for max-fidelity PCM DSP.
extract_tar \
  "https://downloads.xiph.org/releases/opus/opus-$OPUS_VERSION.tar.gz" \
  "-xz" \
  "$DEPS/opus-$OPUS_VERSION"

extract_tar \
  "https://github.com/FreewareAdvancedAudio/faad2/archive/refs/tags/$FAAD2_VERSION.tar.gz" \
  "-xz" \
  "$DEPS/faad2-$FAAD2_VERSION"

# yt-dlp EJS solver (Unlicense; bundles meriyah ISC + astring MIT): finds the n / sig functions in the player JS.
if [ ! -s "$DEPS/ejs-$EJS_VERSION/core.min.js" ] || [ ! -s "$DEPS/ejs-$EJS_VERSION/lib.min.js" ]; then
  EJS_TMP="$DEPS/ejs-$EJS_VERSION.tmp"
  rm -rf "$EJS_TMP"
  mkdir -p "$EJS_TMP"
  WHEEL=$(mktemp)
  if ! fetch -o "$WHEEL" "https://files.pythonhosted.org/packages/py3/y/yt-dlp-ejs/yt_dlp_ejs-$EJS_VERSION-py3-none-any.whl"; then
    rm -rf "$WHEEL" "$EJS_TMP"
    exit 1
  fi
  for f in core.min.js lib.min.js; do
    if ! python3 -I -c "import sys, zipfile; sys.stdout.buffer.write(zipfile.ZipFile(sys.argv[1]).read('yt_dlp_ejs/yt/solver/' + sys.argv[2]))" \
      "$WHEEL" "$f" > "$EJS_TMP/$f" || [ ! -s "$EJS_TMP/$f" ]; then
      rm -rf "$WHEEL" "$EJS_TMP"
      exit 1
    fi
  done
  rm -f "$WHEEL"
  rm -rf "$DEPS/ejs-$EJS_VERSION"
  mv "$EJS_TMP" "$DEPS/ejs-$EJS_VERSION"
fi

# Mozilla CA bundle (as packaged by curl), embedded into the core for TLS verification.
fetch_file "https://curl.se/ca/cacert.pem" "$DEPS/cacert.pem"

ls "$DEPS"
