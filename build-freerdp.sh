#!/usr/bin/env bash

set -euo pipefail

# This script lives inside the FreeRDP checkout, so everything is anchored to
# its own location rather than $PWD -- it can be run from anywhere.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

SOURCE=$SCRIPT_DIR

# The Windows architecture to build for: x86_64 (the default) or aarch64, for
# Windows on ARM. Both build with an LLVM mingw toolchain (llvm-mingw in
# flake.nix), as GCC has no aarch64-w64-mingw32 target. The client and its
# DLLs go to build/<arch>/.
TARGET_ARCH=${TARGET_ARCH:-x86_64}
case "$TARGET_ARCH" in
x86_64)
    VC_ARCH=x64
    MSYS2_ENV=clang64
    ;;
aarch64)
    VC_ARCH=arm64
    MSYS2_ENV=clangarm64
    ;;
*)
    echo "build-freerdp.sh: TARGET_ARCH must be x86_64 or aarch64, not '$TARGET_ARCH'" >&2
    exit 1
    ;;
esac
TRIPLE=${TARGET_ARCH}-w64-mingw32
BUILD_DIR="${SOURCE}/build/freerdp-${TARGET_ARCH}"
OUT_DIR="${SOURCE}/build/${TARGET_ARCH}"

# Official SDL VC development zips. SDL builds them with MSVC; the C ABI is
# the same, and they are the only official builds with arm64 (the mingw
# tarballs have i686 and x86_64 only). They are prebuilt and shared only
# (import libraries, no static archives), so WITH_SDL_LINK_SHARED stays ON and
# the DLLs get copied next to the client below. Their CMake config picks
# lib/x64 or lib/arm64 from the compiler's target.
SDL3_VERSION=3.4.14
SDL3_TTF_VERSION=3.2.2
SDL3_SHA256=2fe279e70d426e9c644b625acb3083eb3cfb263a92f2c5718aff18d24a8b6e96
SDL3_TTF_SHA256=67805c5babfc49ca0c56882dc9b8cabbcdd1e6f9edde10ddac91ddb38f3afb8c

# MSYS2's prebuilt OpenSSL from its LLVM environments, clang64 and
# clangarm64, which link against UCRT like llvm-mingw. The packages carry
# static archives next to the import libraries, which is what
# OPENSSL_USE_STATIC_LIBS below needs. The version is the full MSYS2 package
# version, upstream release plus pkgrel.
OPENSSL_VERSION=3.6.3-1
# Read through OPENSSL_SHA256_VAR, and by flake.nix.
# shellcheck disable=SC2034
OPENSSL_SHA256_x86_64=ed9141278dad21269d8694a7504a6d0bcf24141db4d9fe37e7612bf2f930404b
# shellcheck disable=SC2034
OPENSSL_SHA256_aarch64=e46e21bd5f1a3c36e391dbb0c7e5cf4fb6a35b2acd52e1992bfdd90fa415a310
OPENSSL_SHA256_VAR=OPENSSL_SHA256_${TARGET_ARCH}

# Fetched dependencies, not sources, so they live under build/ with everything
# else that is generated -- and are covered by its .gitignore entry. The SDL
# zips go to build/vc/, away from the mingw tarballs older versions of this
# script unpacked to the same directory names.
SDL3_DIR=${SOURCE}/build/vc/SDL3-$SDL3_VERSION
SDL3_TTF_DIR=${SOURCE}/build/vc/SDL3_ttf-$SDL3_TTF_VERSION
SDL3_URL=https://github.com/libsdl-org/SDL/releases/download/release-$SDL3_VERSION/SDL3-devel-$SDL3_VERSION-VC.zip
SDL3_TTF_URL=https://github.com/libsdl-org/SDL_ttf/releases/download/release-$SDL3_TTF_VERSION/SDL3_ttf-devel-$SDL3_TTF_VERSION-VC.zip
# MSYS2 packages are rooted at the prefix they install into, so the usual
# bin/include/lib live one level down, under the environment name.
OPENSSL_DIR=${SOURCE}/build/openssl-$MSYS2_ENV-$OPENSSL_VERSION
OPENSSL_PREFIX=$OPENSSL_DIR/$MSYS2_ENV
OPENSSL_URL=https://mirror.msys2.org/mingw/$MSYS2_ENV/mingw-w64-clang-$TARGET_ARCH-openssl-$OPENSSL_VERSION-any.pkg.tar.zst

# Fetch and unpack the archives if they are not already here. Each ends up as
# exactly the directory name built above, so the directory existing is the test
# for "already have it". Neither upstream publishes a checksum next to the
# download, so the SHA256s above were recorded when the version was pinned:
# changing a version means updating its hash too.
#
# $3 picks the layout. The SDL zips are "wrapped": they carry their own
# top-level directory, so they unpack into the parent -- extracting into $dir
# would nest them a level deeper. The MSYS2 package is "bare": its top level is
# clang64/ or clangarm64/ plus the package metadata files, so it gets a
# directory of its own to keep that spill out of build/.
fetch_dep() {
    local dir=$1 url=$2 layout=$3 sha256=$4 tarball dest

    if [ -d "$dir" ]; then
        return 0
    fi

    tarball="${SOURCE}/build/$(basename "$url")"
    echo "build-freerdp.sh: fetching $(basename "$tarball")"
    mkdir -p "${SOURCE}/build"
    curl -fsSL --retry 3 -o "$tarball" "$url"

    if ! echo "$sha256  $tarball" | sha256sum -c --quiet -; then
        echo "build-freerdp.sh: checksum mismatch for $(basename "$tarball")" >&2
        rm -f "$tarball"
        return 1
    fi

    if [ "$layout" = wrapped ]; then
        dest=$(dirname "$dir")
    else
        dest=$dir
        mkdir -p "$dest"
    fi

    case "$tarball" in
    *.zip) unzip -q "$tarball" -d "$dest" ;;
    *) tar xf "$tarball" -C "$dest" ;;
    esac
    rm -f "$tarball"

    if [ ! -d "$dir" ]; then
        echo "build-freerdp.sh: $(basename "$tarball") did not contain $(basename "$dir")" >&2
        return 1
    fi
}

fetch_dep "$SDL3_DIR" "$SDL3_URL" wrapped "$SDL3_SHA256"
fetch_dep "$SDL3_TTF_DIR" "$SDL3_TTF_URL" wrapped "$SDL3_TTF_SHA256"
fetch_dep "$OPENSSL_DIR" "$OPENSSL_URL" bare "${!OPENSSL_SHA256_VAR}"

if [ ! -d "$OPENSSL_PREFIX" ]; then
    echo "build-freerdp.sh: $OPENSSL_DIR has no $(basename "$OPENSSL_PREFIX")/ prefix" >&2
    exit 1
fi

source mingw-env "$TRIPLE"

if [ ! -f "$BUILD_DIR/okay" ]; then
cmake -GNinja \
    -DCMAKE_SYSTEM_NAME=Windows \
    -DCMAKE_SYSTEM_PROCESSOR="$TARGET_ARCH" \
    -DCMAKE_PREFIX_PATH="$SDL3_DIR;$SDL3_TTF_DIR;$OPENSSL_PREFIX" \
    -DCMAKE_BUILD_TYPE=Release \
    -DWITH_KRB5=OFF \
    -DWITH_TIMEZONE_ICU=OFF \
    -DWITH_WINPR_TOOLS=OFF \
    -DWITH_CLIENT_WINDOWS=OFF \
    -DWITH_CLIENT_SDL=ON \
    -DWITH_CLIENT_SDL3=ON \
    -DWITH_CLIENT_SDL2=OFF \
    -DWITH_SDL_LINK_SHARED=ON \
    -DWITH_FFMPEG=OFF \
    -DWITH_SWSCALE=OFF \
    -DWITH_SERVER=OFF \
    -DWITH_MANPAGES=OFF \
    -DCMAKE_C_FLAGS="-D__STDC_NO_THREADS__ -Wno-error=incompatible-pointer-types -Wno-deprecated-declarations" \
    -DCMAKE_CXX_FLAGS="-D__STDC_NO_THREADS__" \
    -DWITH_SMARTCARD_PCSC=OFF \
    -DWITH_SMARTCARD_EMULATE=OFF \
    -DCHANNEL_SMARTCARD=OFF \
    -DWITH_PKCS11=OFF \
    -DUSE_UNWIND=OFF \
    -DCHANNEL_URBDRC=OFF \
    -DOPENSSL_USE_STATIC_LIBS=ON \
    -DOPENSSL_ROOT_DIR="$OPENSSL_PREFIX" \
    -DBUILD_SHARED_LIBS=OFF \
    -DCMAKE_WINDOWS_VERSION=Win10 \
    -DCMAKE_EXE_LINKER_FLAGS="-static" \
    -B "$BUILD_DIR" "$SOURCE"

    touch "$BUILD_DIR/okay"
fi

cmake --build "$BUILD_DIR"

mkdir -p "$OUT_DIR"
cp -v "${BUILD_DIR}/client/SDL/SDL3/sdl-freerdp.exe" "$OUT_DIR/"
cp -v "$SDL3_DIR/lib/$VC_ARCH/SDL3.dll" "$SDL3_TTF_DIR/lib/$VC_ARCH/SDL3_ttf.dll" "$OUT_DIR/"
