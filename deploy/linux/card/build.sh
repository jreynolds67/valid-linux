#!/bin/bash
# Builds the two libraries VALID drives the network card with, at fixed versions
# and with VALID's changes: DPDK, which has the card's driver, and Intel's Media
# Transport Library (MTL). Then VALID is built with them:
#
#   sudo apt install git gcc g++ make cmake meson ninja-build pkg-config patch python3-pyelftools \
#        libnuma-dev libjson-c-dev libpcap-dev libssl-dev systemtap-sdt-dev
#   sudo deploy/linux/card/build.sh [folder]                       (/opt/valid/card)
#   PKG_CONFIG_PATH=/opt/valid/card/lib/pkgconfig \
#        cmake -S cpp -B build/cpp -DCMAKE_BUILD_TYPE=Release -DVALID_CARD=ON && cmake --build build/cpp -j
#
# On the machine that runs VALID: DPDK is made for the processor it is built on.
# Nothing outside the folder is changed. What each change is for: README.md.
set -euo pipefail
umask 022
mtl=386003e93ab003147029905d1a250fef62769348        # 26.09.0.DEV, Dec 30, 2026
dpdk=93ecf13ac97335e8afe81b57a36cc43f87669259       # v26.07
here=$(cd "$(dirname "$0")" && pwd)
to=$(realpath -m "${1:-/opt/valid/card}")
for tool in git meson ninja pkg-config patch; do
    command -v "$tool" >/dev/null || { echo "build.sh: $tool is missing; the packages it needs are listed in this file" >&2; exit 1; }
done
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# A commit's number stands for its content, so what arrives is what was tried.
get() {
    git init -q "$work/$1"
    git -C "$work/$1" fetch -q --depth 1 "$2" "$3"
    git -C "$work/$1" -c advice.detachedHead=false checkout -q FETCH_HEAD
}
get mtl https://github.com/OpenVisualCloud/Media-Transport-Library.git "$mtl"
get dpdk https://github.com/DPDK/dpdk.git "$dpdk"
cd "$work/dpdk"
for p in "$work"/mtl/patches/dpdk/26.07/*.patch "$here/dpdk-fec.patch"; do patch -s -p1 < "$p"; done
patch -s -p1 -d "$work/mtl" < "$here/mtl.patch"

# The service starts VALID with rights of its own, and then LD_LIBRARY_PATH does not count.
export LDFLAGS="${LDFLAGS:-} -Wl,-rpath,$to/lib"
export PKG_CONFIG_PATH="$to/lib/pkgconfig"
meson setup "$work/dpdk/build" "$work/dpdk" --prefix "$to" --libdir lib --buildtype release -Dplatform=native -Dtests=false '-Ddisable_apps=*' \
    '-Denable_drivers=net/intel/*,net/af_packet,net/virtio,net/ring,net/null,net/tap,net/pcap,bus/*,mempool/*,common/*,dma/*'
ninja -C "$work/dpdk/build" install
meson setup "$work/mtl/build" "$work/mtl" --prefix "$to" --libdir lib --buildtype release
ninja -C "$work/mtl/build" install
echo "The libraries are in $to."
