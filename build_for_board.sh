#!/bin/bash
# Builds the booth program inside a Debian 12 environment, matching the board.
set -euo pipefail
SRC="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$HOME/bookworm-build"
OUT="$HOME/ensc351/public/myApps"

if [ ! -f "$SRC/CMakeLists.txt" ]; then
    echo "Project source not found at $SRC. Run this script from the photobooth checkout." >&2
    exit 1
fi

cleanup() {
    sudo umount "$ROOT/src" 2> /dev/null || true
    sudo umount "$ROOT/proc" 2> /dev/null || true
}
trap cleanup EXIT

if [ ! -f "$ROOT/.ready" ]; then
    echo "Setting up a Debian 12 build environment (first time only)..."
    sudo apt-get install -y debootstrap
    if [ -e "$ROOT" ]; then
        echo "An incomplete build environment exists at $ROOT. Move it aside and rerun." >&2
        exit 1
    fi
    sudo debootstrap --variant=minbase bookworm "$ROOT" http://deb.debian.org/debian
    sudo mount -t proc proc "$ROOT/proc"
    sudo chroot "$ROOT" dpkg --add-architecture arm64
    sudo chroot "$ROOT" apt-get update
    sudo chroot "$ROOT" env DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        cmake make gcc-aarch64-linux-gnu g++-aarch64-linux-gnu libgpiod-dev:arm64 libv4l-dev:arm64
    sudo umount "$ROOT/proc"
    sudo touch "$ROOT/.ready"
fi

echo "Building..."
sudo mkdir -p "$ROOT/src"
sudo mount --bind "$SRC" "$ROOT/src"
sudo chroot "$ROOT" env HOME=/out bash -c '
    set -e
    rm -rf /build /out
    mkdir -p /out/ensc351/public/myApps
    cmake -S /src -B /build \
        -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc \
        -DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++ > /dev/null
    cmake --build /build -j"$(nproc)"
'

mkdir -p "$OUT"
cp "$ROOT/out/ensc351/public/myApps/hello_world" "$OUT/hello_world"
rm -rf "$OUT/www"
cp -r "$ROOT/out/ensc351/public/myApps/www" "$OUT/www"
echo
echo "Done. Copied hello_world and www to $OUT"
