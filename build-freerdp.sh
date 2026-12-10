#!/usr/bin/env bash

set -euo pipefail

# This script lives inside the FreeRDP checkout, so everything is anchored to
# its own location rather than $PWD -- it can be run from anywhere.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

SOURCE=$SCRIPT_DIR

# The Windows architecture to build for: x86_64 (the default) or aarch64, for
# Windows on ARM. The aarch64 build needs an LLVM mingw toolchain, as GCC has
# no aarch64-w64-mingw32 target. Its output goes to build/aarch64/.
TARGET_ARCH=${TARGET_ARCH:-x86_64}
case "$TARGET_ARCH" in
x86_64)
    BUILD_DIR="${SOURCE}/build/freerdp"
    OUT_DIR="${SOURCE}/build"
    CMAKE_PROCESSOR=x86_64
    ;;
aarch64)
    BUILD_DIR="${SOURCE}/build/freerdp-aarch64"
    OUT_DIR="${SOURCE}/build/aarch64"
    CMAKE_PROCESSOR=ARM64
    ;;
*)
    echo "build-freerdp.sh: TARGET_ARCH must be x86_64 or aarch64, not '$TARGET_ARCH'" >&2
    exit 1
    ;;
esac
TRIPLE=${TARGET_ARCH}-w64-mingw32

# Official SDL mingw development tarballs. These are prebuilt and shared only
# (libSDL3.dll.a import libs, no static archives), so WITH_SDL_LINK_SHARED stays ON
# and the DLLs get copied next to the client below.
SDL3_VERSION=3.4.14
SDL3_TTF_VERSION=3.2.2
SDL3_SHA256=daad6044f75689ea5edb34eed0cc6dccac85246a3f469714d46da3a178ea7edc
SDL3_TTF_SHA256=bb57f26787d6a2e108158562feb061fcdf6f68a110f9c8cf9af42ff343d4e41c
# The mingw tarballs have no aarch64 build. aarch64 takes the arm64 DLLs and
# import libraries of the VC development zips instead, which SDL builds with
# MSVC. Their C ABI is the same, and their CMake config picks lib/arm64 from
# the compiler's target.
SDL3_VC_SHA256=2fe279e70d426e9c644b625acb3083eb3cfb263a92f2c5718aff18d24a8b6e96
SDL3_TTF_VC_SHA256=67805c5babfc49ca0c56882dc9b8cabbcdd1e6f9edde10ddac91ddb38f3afb8c

# MSYS2's prebuilt mingw OpenSSL, used in place of whatever the host toolchain
# happens to ship for the target (nixpkgs' cross toolchain has none at all).
# The package carries static archives next to the import libraries, which is
# what OPENSSL_USE_STATIC_LIBS below needs. Note the version is the full MSYS2
# package version, upstream release plus pkgrel.
#
# It has to be the ucrt64 package rather than the mingw64 one. MSYS2 builds
# those two environments against different C runtimes -- ucrtbase.dll and the
# old msvcrt.dll -- and the toolchain in flake.nix (pkgsCross.ucrt64) targets
# UCRT. Feeding the msvcrt build to a
# UCRT link fails on symbols only the old runtime exported, e.g.
# "undefined reference to `__imp__vsnprintf'" out of libcrypto.a.
OPENSSL_VERSION=3.6.3-1
OPENSSL_SHA256=6cab3e35b2b05da3a34126f3fdb7a4d0c942842c8cde355f53a07a717684313a
# For aarch64, MSYS2's clangarm64 environment, which also links against UCRT.
OPENSSL_ARM64_SHA256=e46e21bd5f1a3c36e391dbb0c7e5cf4fb6a35b2acd52e1992bfdd90fa415a310

# Fetched dependencies, not sources, so they live under build/ with everything
# else that is generated -- and are covered by its .gitignore entry.
# MSYS2 packages are rooted at the prefix they install into, so the usual
# bin/include/lib live one level down, under the environment name.
if [ "$TARGET_ARCH" = x86_64 ]; then
    SDL3_DIR=${SOURCE}/build/SDL3-$SDL3_VERSION
    SDL3_TTF_DIR=${SOURCE}/build/SDL3_ttf-$SDL3_TTF_VERSION
    SDL3_URL=https://github.com/libsdl-org/SDL/releases/download/release-$SDL3_VERSION/SDL3-devel-$SDL3_VERSION-mingw.tar.gz
    SDL3_TTF_URL=https://github.com/libsdl-org/SDL_ttf/releases/download/release-$SDL3_TTF_VERSION/SDL3_ttf-devel-$SDL3_TTF_VERSION-mingw.tar.gz
    SDL3_PREFIX=$SDL3_DIR/x86_64-w64-mingw32
    SDL3_TTF_PREFIX=$SDL3_TTF_DIR/x86_64-w64-mingw32
    SDL3_DLL=$SDL3_PREFIX/bin/SDL3.dll
    SDL3_TTF_DLL=$SDL3_TTF_PREFIX/bin/SDL3_ttf.dll
    MSYS2_ENV=ucrt64
    OPENSSL_URL=https://mirror.msys2.org/mingw/ucrt64/mingw-w64-ucrt-x86_64-openssl-$OPENSSL_VERSION-any.pkg.tar.zst
else
    # The VC zips unpack to the same directory names as the mingw tarballs.
    SDL3_DIR=${SOURCE}/build/vc/SDL3-$SDL3_VERSION
    SDL3_TTF_DIR=${SOURCE}/build/vc/SDL3_ttf-$SDL3_TTF_VERSION
    SDL3_URL=https://github.com/libsdl-org/SDL/releases/download/release-$SDL3_VERSION/SDL3-devel-$SDL3_VERSION-VC.zip
    SDL3_TTF_URL=https://github.com/libsdl-org/SDL_ttf/releases/download/release-$SDL3_TTF_VERSION/SDL3_ttf-devel-$SDL3_TTF_VERSION-VC.zip
    SDL3_SHA256=$SDL3_VC_SHA256
    SDL3_TTF_SHA256=$SDL3_TTF_VC_SHA256
    SDL3_PREFIX=$SDL3_DIR
    SDL3_TTF_PREFIX=$SDL3_TTF_DIR
    SDL3_DLL=$SDL3_DIR/lib/arm64/SDL3.dll
    SDL3_TTF_DLL=$SDL3_TTF_DIR/lib/arm64/SDL3_ttf.dll
    MSYS2_ENV=clangarm64
    OPENSSL_URL=https://mirror.msys2.org/mingw/clangarm64/mingw-w64-clang-aarch64-openssl-$OPENSSL_VERSION-any.pkg.tar.zst
    OPENSSL_SHA256=$OPENSSL_ARM64_SHA256
fi
OPENSSL_DIR=${SOURCE}/build/openssl-$MSYS2_ENV-$OPENSSL_VERSION
OPENSSL_PREFIX=$OPENSSL_DIR/$MSYS2_ENV

# Fetch and unpack the archives if they are not already here. Each ends up as
# exactly the directory name built above, so the directory existing is the test
# for "already have it". Neither upstream publishes a checksum next to the
# download, so the SHA256s above were recorded when the version was pinned:
# changing a version means updating its hash too.
#
# $3 picks the layout. The SDL tarballs are "wrapped": they carry their own
# top-level directory, so they unpack into the parent -- extracting into $dir
# would nest them a level deeper. The MSYS2 package is "bare": its top level is
# ucrt64/ or clangarm64/ plus the package metadata files, so it gets a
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
fetch_dep "$OPENSSL_DIR" "$OPENSSL_URL" bare "$OPENSSL_SHA256"

if [ ! -d "$OPENSSL_PREFIX" ]; then
    echo "build-freerdp.sh: $OPENSSL_DIR has no $(basename "$OPENSSL_PREFIX")/ prefix" >&2
    exit 1
fi

source mingw-env "$TRIPLE"

# See the note at the top: confine find_* to the target sysroot on layouts that
# have one, and leave it alone where there is none. MINGW_SYSROOT overrides the
# guess.
CROSS_FIND_ARGS=()
MINGW_SYSROOT=${MINGW_SYSROOT:-/usr/$TRIPLE}
if [ -d "$MINGW_SYSROOT" ]; then
    CROSS_FIND_ARGS=(
        -DCMAKE_FIND_ROOT_PATH="$MINGW_SYSROOT;$SDL3_PREFIX;$SDL3_TTF_PREFIX;$OPENSSL_PREFIX"
        # Host tools -- ninja, git, the resource compiler -- are build-platform
        # binaries and have to keep coming from the host, so only libraries,
        # headers and packages are confined to the sysroot.
        -DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER
        -DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY
        -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY
        -DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=ONLY
    )
fi

# ...with one thing the setting above cannot cover. FreeRDP's own CMakeLists
# relaxes CMAKE_FIND_ROOT_PATH_MODE_PROGRAM to BOTH so it can locate ccache and
# git, then pins it back to ONLY rather than to whatever it was before. C is
# already enabled by then -- the top-level project() does it -- so its binutils
# were resolved while the search was still unrestricted. client/SDL enables CXX
# from a nested project() much further down, by which point the search for the
# LTO-aware x86_64-w64-mingw32-gcc-ar is confined to the target sysroot. Those
# wrappers are build-platform binaries and live in /usr/bin, so the search comes
# up empty and every C++ static library tries to run a program named
# CMAKE_CXX_COMPILER_AR-NOTFOUND. Naming them here leaves find_program nothing
# to do. (Only reachable with LTO on, which CMAKE_INTERPROCEDURAL_OPTIMIZATION
# turns on by default whenever the compiler supports it.)
CXX_BINUTILS_ARGS=()
for pair in AR:gcc-ar RANLIB:gcc-ranlib; do
    tool_path=$(command -v "$TRIPLE-${pair#*:}" || true)
    if [ -n "$tool_path" ]; then
        CXX_BINUTILS_ARGS+=("-DCMAKE_CXX_COMPILER_${pair%%:*}=$tool_path")
    fi
done

if [ ! -f "$BUILD_DIR/okay" ]; then
cmake -GNinja \
    -DCMAKE_SYSTEM_NAME=Windows \
    -DCMAKE_SYSTEM_PROCESSOR="$CMAKE_PROCESSOR" \
    "${CROSS_FIND_ARGS[@]}" \
    "${CXX_BINUTILS_ARGS[@]}" \
    -DCMAKE_PREFIX_PATH="$SDL3_PREFIX;$SDL3_TTF_PREFIX;$OPENSSL_PREFIX" \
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
cp -v "$SDL3_DLL" "$SDL3_TTF_DLL" "$OUT_DIR/"
