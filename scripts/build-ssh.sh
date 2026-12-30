#!/bin/bash
# bash scripts/build-ssh.sh — OHOS API 12, arm64-v8a. Link libssh2.a before libcrypto.a.
# Ship both files under .cache/ssh/licenses with applications using these archives.
set -euo pipefail
cd "$(dirname "$0")/.."
out="$PWD/.cache/ssh"
sdk=${OHOS_NDK_HOME:-/Applications/DevEco-Studio.app/Contents/sdk/default/openharmony/native}
export PATH="$sdk/llvm/bin:$sdk/build-tools/cmake/bin:$PATH"
jobs=${JOBS:-8}
ssl=openssl-3.5.10
# Post-1.11.1 upstream snapshot, including security fixes, not a release tag.
rev=42e3e67ecf648c2f63ee733171ae4bc743d00af2
mkdir -p "$out"/{downloads,include,lib,licenses}
work=$(mktemp -d "$out/build.XXXXXXXX")
trap 'rm -rf "$work"' EXIT

unpack() {
  local file="$out/downloads/$1.tar.gz"
  if [[ ! -f "$file" ]]; then
    curl --proto '=https' -fsSL --retry 2 "$2" -o "$work/archive"
    mv "$work/archive" "$file"
  fi
  printf '%s  %s\n' "$3" "$file" | shasum -a 256 -c -
  tar xzf "$file" -C "$work"
}

unpack "$ssl" "https://github.com/openssl/openssl/releases/download/$ssl/$ssl.tar.gz" \
  809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
unpack "libssh2-$rev" "https://codeload.github.com/libssh2/libssh2/tar.gz/$rev" \
  469851b29b7b6263fde8974d9cfc0528317e95396e4b7240d60cd656b3463283

cd "$work/$ssl"
CC=clang AR=llvm-ar RANLIB=llvm-ranlib \
  CFLAGS="--target=aarch64-linux-ohos12.0.0 --sysroot=\"$sdk/sysroot\" -fPIC -Os -ffunction-sections -fdata-sections -fstack-protector-strong" \
  perl Configure linux-aarch64 no-shared no-asm no-module no-tests no-dso no-engine no-autoload-config
make -s -j"$jobs" build_generated
make -s -j"$jobs" libcrypto.a

cd "$work/libssh2-$rev"
cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE="$sdk/build/cmake/ohos.toolchain.cmake" \
  -DOHOS_ARCH=arm64-v8a -DOHOS_COMPATIBLE_SDK_VERSION=12 -DOHOS_SDK_NATIVE_PLATFORM=ohos-12 \
  -DCMAKE_BUILD_TYPE=MinSizeRel -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DBUILD_SHARED_LIBS=OFF -DBUILD_STATIC_LIBS=ON -DBUILD_TESTING=OFF -DBUILD_EXAMPLES=OFF \
  -DLIBSSH2_BUILD_DOCS=OFF -DENABLE_DEBUG_LOGGING=OFF -DCRYPTO_BACKEND=OpenSSL \
  -DOPENSSL_INCLUDE_DIR="$work/$ssl/include" -DOPENSSL_CRYPTO_LIBRARY="$work/$ssl/libcrypto.a"
cmake --build build --target libssh2_static --parallel "$jobs"
cp include/libssh2*.h "$out/include/"
cp build/src/libssh2.a "$work/$ssl/libcrypto.a" "$out/lib/"
cp COPYING "$out/licenses/libssh2-COPYING.txt"
cp "$work/$ssl/LICENSE.txt" "$out/licenses/openssl-LICENSE.txt"
licenses="${out%/.cache/ssh}/sshkit/src/main/resources/rawfile/licenses"
mkdir -p "$licenses"
cp "$out"/licenses/*.txt "$licenses/"
