#!/bin/bash
# Builds FuseBox for Windows on Linux, and zips it (make_release.py): on Fedora, as
# root there (a container), by its MinGW cross compiler. Everything is linked in,
# as by MSYS2 (CLAUDE.md): what Fedora has no static library of is built from its
# own release, curl with Windows' own TLS (Schannel).
#
#    podman run --rm -v <repo>:/src -v <where to build>:/work fedora:44 \
#       bash /src/tools/make_windows.sh /work
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
WORK=${1:-/opt/fusebox-windows}
CURL=8.23.0
CURL_SHA256=e3de77cfa6367083c776a26647fc9f633b538c06c3baa73d931a252ac8f72b49
ZSTD=1.5.7
ZSTD_SHA256=eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3
WEBP=1.6.0
WEBP_SHA256=e4ab7009bf0629fd11982d4c2aa83964cf244cffba7347ecd39019a9e38c4564
VPX=1.17.0
VPX_SHA256=1020f184046187baa2985dbde38e0691f49c44088bca7a1842b0236c6081dc0a

dnf install -y -q mingw64-gcc mingw64-gcc-c++ mingw64-pkg-config mingw64-SDL3-static mingw64-zlib-static \
   cmake ninja-build make perl diffutils nasm python3 curl tar gzip
HOST=x86_64-w64-mingw32
SYSROOT=/usr/$HOST/sys-root/mingw
TOOLCHAIN=/usr/share/mingw/toolchain-mingw64.cmake
mkdir -p "$WORK/src"
cd "$WORK/src"

get()
{
   [ -f "$1" ] || curl -fsSL --retry 3 -o "$1" "$2"
   echo "$3 *$1" | sha256sum -c -
   tar -xzf "$1"
}
get curl-$CURL.tar.gz https://github.com/curl/curl/releases/download/curl-${CURL//./_}/curl-$CURL.tar.gz $CURL_SHA256
get zstd-$ZSTD.tar.gz https://github.com/facebook/zstd/releases/download/v$ZSTD/zstd-$ZSTD.tar.gz $ZSTD_SHA256
get libwebp-$WEBP.tar.gz https://storage.googleapis.com/downloads.webmproject.org/releases/webp/libwebp-$WEBP.tar.gz $WEBP_SHA256
get libvpx-$VPX.tar.gz https://github.com/webmproject/libvpx/archive/refs/tags/v$VPX.tar.gz $VPX_SHA256

# Into the sysroot, where the toolchain looks: the container is thrown away.
cross()
{
   cmake -S "$1" -B "$2" -G Ninja -DCMAKE_TOOLCHAIN_FILE=$TOOLCHAIN -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX=$SYSROOT -DBUILD_SHARED_LIBS=OFF "${@:3}"
   cmake --build "$2"
   cmake --install "$2" >/dev/null
}
cross zstd-$ZSTD/build/cmake zstd -DZSTD_BUILD_SHARED=OFF -DZSTD_BUILD_STATIC=ON \
   -DZSTD_BUILD_PROGRAMS=OFF -DZSTD_BUILD_TESTS=OFF
cross libwebp-$WEBP webp -DWEBP_BUILD_ANIM_UTILS=OFF -DWEBP_BUILD_CWEBP=OFF -DWEBP_BUILD_DWEBP=OFF \
   -DWEBP_BUILD_GIF2WEBP=OFF -DWEBP_BUILD_IMG2WEBP=OFF -DWEBP_BUILD_VWEBP=OFF -DWEBP_BUILD_WEBPINFO=OFF \
   -DWEBP_BUILD_WEBPMUX=OFF -DWEBP_BUILD_EXTRAS=OFF -DWEBP_USE_THREAD=ON
cross curl-$CURL curl -DBUILD_STATIC_LIBS=ON -DBUILD_CURL_EXE=OFF -DBUILD_TESTING=OFF \
   -DBUILD_LIBCURL_DOCS=OFF -DBUILD_MISC_DOCS=OFF -DENABLE_CURL_MANUAL=OFF -DHTTP_ONLY=ON \
   -DCURL_USE_SCHANNEL=ON -DCURL_USE_OPENSSL=OFF -DCURL_USE_LIBPSL=OFF -DCURL_USE_LIBSSH2=OFF \
   -DCURL_BROTLI=OFF -DCURL_ZSTD=OFF -DUSE_NGHTTP2=OFF -DUSE_LIBIDN2=OFF -DUSE_WIN32_IDN=OFF \
   -DCURL_ZLIB=OFF
rm -rf vpx && mkdir vpx
(cd vpx && CROSS=$HOST- AS=nasm ../libvpx-$VPX/configure --target=x86_64-win64-gcc --prefix=$SYSROOT \
   --enable-static --disable-shared --disable-examples --disable-tools --disable-docs \
   --disable-unit-tests --disable-vp8-encoder --disable-vp9-encoder && make -j"$(nproc)" >/dev/null && make install >/dev/null)

export PKG_CONFIG=$HOST-pkg-config
cmake -S "$ROOT" -B "$WORK/build" -G Ninja -DCMAKE_TOOLCHAIN_FILE=$TOOLCHAIN -DCMAKE_BUILD_TYPE=Release
cmake --build "$WORK/build"
echo "Needs:"
$HOST-objdump -p "$WORK/build/fusebox.exe" "$WORK/build/fusebox-cli.exe" "$WORK/build/lib/fuseboxlan.dll" \
   | grep 'DLL Name' | sort -u
python3 "$ROOT/tools/make_release.py" "$WORK/build"
