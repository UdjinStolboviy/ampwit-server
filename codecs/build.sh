#!/bin/sh
# Builds internal/codecs/codecs.wasm from source. Needs curl, tar, unzip, cmake and ninja; everything else is downloaded
# into codecs/.cache and checked by SHA-256. macOS and Linux, amd64 and arm64.
set -eu
cd "$(dirname "$0")"
HERE=$PWD
CACHE=$HERE/.cache
mkdir -p "$CACHE/download" "$CACHE/src"

sha() { if command -v sha256sum >/dev/null; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d' ' -f1; }
get() { # name sha256 url
	[ "$(cat "$CACHE/src/$1/.ready" 2>/dev/null || true)" = "$2" ] && return
	file=$CACHE/download/${3##*/}
	[ -f "$file" ] || { curl -sSfL -o "$file.part" "$3" && mv "$file.part" "$file"; }
	[ "$(sha "$file")" = "$2" ] || { echo "$1: checksum does not match, delete $file" >&2; exit 1; }
	rm -rf "$CACHE/src/$1"
	mkdir -p "$CACHE/src/$1"
	case $file in
	*.zip) unzip -q -o "$file" -d "$CACHE/src/$1" ;;
	*) tar xf "$file" -C "$CACHE/src/$1" --strip-components 1 ;;
	esac
	echo "$2" >"$CACHE/src/$1/.ready"
}

case $(uname -s)-$(uname -m) in
Darwin-x86_64) arch=x86_64-macos sum=6499bc021cfe4d9130505ea54e3fa2334c994db8839051fb400eefbbe55f3b52 ;;
Darwin-arm64) arch=arm64-macos sum=257b6c4cf1fa06006418c59e7c53a5ccf7d7020a8f18698ddef5550c17db3109 ;;
Linux-x86_64) arch=x86_64-linux sum=92848e3c1e3ba924d88489232ab916af7e7ff143ae9dd5f0e437ee0ba4e88d72 ;;
Linux-aarch64) arch=arm64-linux sum=9f80f1cf1a9fcbcd205a9ac1f0a73b3e979b1f21a91838969429a4fd6401c76d ;;
*) echo "no WASI SDK for $(uname -sm)" >&2; exit 1 ;;
esac
get wasi $sum https://github.com/WebAssembly/wasi-sdk/releases/download/wasi-sdk-35/wasi-sdk-35.0-$arch.tar.gz
get zlib 02dd159783677a749c04adbdd02b55b8a2bcc7e054f51b76b549199a916ad584 https://github.com/madler/zlib/releases/download/v1.4/zlib-1.4.tar.gz
get openmpt 25d486a4da9728819274ed0959fd79a1c6358954710d54c14047c6457c8ca8ac https://lib.openmpt.org/files/libopenmpt/src/libopenmpt-0.8.3+release.autotools.tar.gz
get opus 6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1 https://downloads.xiph.org/releases/opus/opus-1.6.1.tar.gz
get wavpack b5291bc4e6d69ebbd3da3800c5bf4a70f19bb92679b23e09b3b612c1e648d1ff https://github.com/dbry/WavPack/releases/download/5.9.0/wavpack-5.9.0.tar.xz
get mac f58a62e82105ce6488d95d9beb53e8f6dd89e51a94e573bb759641a175445ad1 https://www.monkeysaudio.com/files/MAC_1374_SDK.zip
get mpc a4b1742f997f83e1056142d556a8c20845ba764b70365ff9ccf2e3f81c427b2b https://files.musepack.net/source/musepack_src_r475.tar.gz
get ymfm d7d4d005bbf0b26ee00eae20609db08b5775e9071e1f47e79e1f1d0d53e10460 https://github.com/aaronsgiles/ymfm/archive/7c14828549bcfc0fde5347aa32518eb25386d68b.tar.gz
# The only LGPL files in the Musepack archive; none is needed, src/include has our own minimax.h.
for f in include/mpc/minimax.h include/mpc/mpcmath.h include/mpc/datatypes.h common/fastmath.c common/tags.c common/huffman-bcl.c; do rm -f "$CACHE/src/mpc/$f"; done

cmake -G Ninja -S src -B "$CACHE/build" -DCMAKE_BUILD_TYPE=Release -DSRC="$CACHE/src" \
	-DCMAKE_TOOLCHAIN_FILE="$CACHE/src/wasi/share/cmake/wasi-sdk-p1.cmake" -DWASM=ON \
	-DCMAKE_C_FLAGS="-ffile-prefix-map=$HERE=." -DCMAKE_CXX_FLAGS="-ffile-prefix-map=$HERE=." >"$CACHE/build.log" 2>&1 &&
	cmake --build "$CACHE/build" --target ampwitcodecs >>"$CACHE/build.log" 2>&1 || { tail -40 "$CACHE/build.log" >&2; exit 1; }
cp "$CACHE/build/ampwitcodecs.wasm" ../internal/codecs/codecs.wasm
echo "codecs.wasm: $(sha ../internal/codecs/codecs.wasm)"
