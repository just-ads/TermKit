#!/bin/sh
set -eu

root=$(cd "$(dirname "$0")/.." && pwd)
cache="$root/.cache"
host="$cache/vt-host"
cpp="$root/termkit/src/main/cpp"
rev=$(sed -n "s/^REV = '\([^']*\)'$/\1/p" "$root/scripts/build-vt.py")
version=$(sed -n "s/^ZIG_VERSION = '\([^']*\)'$/\1/p" "$root/scripts/build-vt.py")
zig=${ZIG:-"$cache/zig-aarch64-macos-$version/zig"}
if [ ! -d "$cache/ghostty-$rev" ] || [ ! -d "$cache/packages" ] ||
   [ "$("$zig" version)" != "$version" ]; then
    echo "Expected build-vt.py cache and Zig $version (set ZIG to override path)" >&2
    exit 1
fi

cd "$cache/ghostty-$rev"
ZIG_GLOBAL_CACHE_DIR="$cache/zig-global" "$zig" build -Doptimize=ReleaseSmall \
    -Demit-lib-vt -Dsimd=false -Dversion-string=1.4.1-dev -Dlib-version-string=1.1.1-dev \
    --system "$cache/packages" --prefix "$host" --cache-dir "$host/zig-cache"

clang++ -std=c++17 -O2 -I"$cpp" -I"$host/include" \
    "$root/scripts/check-vt.cpp" "$cpp/VtSession.cpp" "$host/lib/libghostty-vt.a" \
    -o "$host/check-vt"
exec "$host/check-vt"
