#!/bin/sh
#
# Copyright (c) OpenIPC  https://openipc.org  MIT License
#
# build-musl.sh — static musl build of camex for one Linux target (#54)
#
#   ci/build-musl.sh <target> [outdir]
#
# target: arm      OpenIPC toolchain (hisilicon-hi3516cv100, arm musleabi) — 32-bit ARM cameras
#         mipsel   OpenWrt toolchain (ramips/mt7621; musl, soft-float): runs on every MIPS32r2
#                  core with or without an FPU — Ingenic cameras and MediaTek routers, whose
#                  kernels often lack FPU emulation, so hard-float code dies with SIGILL
#         aarch64 | x86_64   Bootlin musl toolchains
#
# Produces <outdir>/camex-<target>, the full camex (the default profile, #204: server,
# TAP networks, --bridge, mesh), the same as <outdir>/camex-<target>-full (the name of
# 5.0.0 and before, kept until 6.0.0), and for arm and mipsel <outdir>/camex-<target>-client
# (PROFILE=client: no server; for cameras and routers): static, stripped, not packed. musl is used because
# a static glibc binary cannot resolve host names (getaddrinfo) without the NSS libraries
# of the same glibc on the device, and OpenIPC firmware has no glibc at all. With QEMU=1
# the unit tests and `camex --version` are run under qemu-user as well.
set -eu

ARCH=$1
OUT=${2:-dist}
BOOTLIN_VERSION=${BOOTLIN_VERSION:-stable-2026.08-1}
OPENWRT_VERSION=${OPENWRT_VERSION:-23.05.5}
# The archives are checked before their compiler is run: SHA256 pinned below for the
# default Bootlin and OpenWrt versions (TOOLCHAIN_SHA256 overrides it, required with
# another version); the OpenIPC toolchain is a rolling release asset, checked
# against the digest GitHub reports for it.
CACHE=${TOOLCHAIN_CACHE:-$HOME/.cache/camex-toolchains}
ROOT=$(cd "$(dirname "$0")/.." && pwd)

OPENIPC=https://github.com/OpenIPC/firmware/releases/download/toolchain
BOOTLIN=https://toolchains.bootlin.com/downloads/releases/toolchains
OPENWRT=https://downloads.openwrt.org/releases/$OPENWRT_VERSION/targets
SUBDIR=     # toolchain directory inside the archive, if not its top level
case "$ARCH" in
    arm)
        URL=$OPENIPC/toolchain.hisilicon-hi3516cv100.tgz
        DIRNAME=arm-openipc-linux-musleabi_sdk-buildroot; QEMU_BIN=qemu-arm; SHA=github ;;
    mipsel)
        OW=ramips/mt7621; OWA=mipsel_24kc; QEMU_BIN=qemu-mipsel
        SHA=bb08478a46869009a2a8b85f88e266cc6b6d3ccefc34de61907ead2a986e08c9
        [ "$OPENWRT_VERSION" = 23.05.5 ] || SHA=
        DIRNAME=openwrt-toolchain-$OPENWRT_VERSION-$(echo $OW | tr / -)_gcc-12.3.0_musl.Linux-x86_64
        URL=$OPENWRT/$OW/$DIRNAME.tar.xz
        SUBDIR=/toolchain-${OWA}_gcc-12.3.0_musl ;;
    aarch64|x86_64)
        if [ "$ARCH" = x86_64 ]; then TC=x86-64; QEMU_BIN=qemu-x86_64
            SHA=78d3a4683d6ac47b5ee73bd5bce210b55eb93dff1b137c61298af97eb0d2b5a6
        else TC=aarch64; QEMU_BIN=qemu-aarch64
            SHA=b388c480a48e8e9f9b99e3d14e69219c4d61e5a2424a82faecb88a015b781a60; fi
        [ "$BOOTLIN_VERSION" = stable-2026.08-1 ] || SHA=
        DIRNAME=$TC--musl--$BOOTLIN_VERSION
        URL=$BOOTLIN/$TC/tarballs/$DIRNAME.tar.xz ;;
    *) echo "unknown target: $ARCH (arm, mipsel, aarch64, x86_64)" >&2; exit 2 ;;
esac

DIR=$CACHE/$DIRNAME$SUBDIR
if [ ! -d "$DIR/bin" ]; then
    mkdir -p "$CACHE"
    echo "downloading $URL"
    # download first (with retries), then extract: a truncated stream piped
    # into tar looks like a corrupt archive
    curl -fsSL --retry 3 -o "$CACHE/toolchain.tar" "$URL"
    SHA=${TOOLCHAIN_SHA256:-$SHA}
    if [ "$SHA" = github ]; then
        # authenticated when a token is available: anonymous calls share a 60/hour limit per IP
        command -v jq >/dev/null ||
            { echo "jq is needed to verify $URL (or set TOOLCHAIN_SHA256)" >&2; rm -f "$CACHE/toolchain.tar"; exit 1; }
        TOKEN=${GITHUB_TOKEN:-${GH_TOKEN:-}}
        REL=$(curl -fsSL --retry 3 ${TOKEN:+-H "Authorization: Bearer $TOKEN"} \
              "https://api.github.com/repos/OpenIPC/firmware/releases/tags/toolchain") ||
            { echo "GitHub API request for the toolchain digest failed (rate limit?)" >&2; rm -f "$CACHE/toolchain.tar"; exit 1; }
        SHA=$(printf '%s' "$REL" | jq -r --arg n "${URL##*/}" '.assets[] | select(.name == $n) | .digest // "" | sub("^sha256:"; "")')
    fi
    [ -n "$SHA" ] || { echo "no SHA256 for $URL: set TOOLCHAIN_SHA256" >&2; rm -f "$CACHE/toolchain.tar"; exit 1; }
    echo "$SHA  $CACHE/toolchain.tar" | sha256sum -c - >/dev/null ||
        { echo "SHA256 mismatch for $URL" >&2; rm -f "$CACHE/toolchain.tar"; exit 1; }
    tar -xf "$CACHE/toolchain.tar" -C "$CACHE"
    rm -f "$CACHE/toolchain.tar"
    [ -x "$DIR/relocate-sdk.sh" ] && "$DIR/relocate-sdk.sh" >/dev/null 2>&1 || true
fi
# An empty CROSS would build with the host compiler: a glibc binary
GCC=$(ls "$DIR"/bin/*-linux-musl*-gcc 2>/dev/null | head -1)
[ -n "$GCC" ] || { echo "no musl gcc in $DIR/bin: remove $DIR and run again" >&2; exit 1; }
export STAGING_DIR="$DIR"     # OpenWrt's gcc wrapper warns without it
CROSS=${GCC%gcc}

# Objects of another toolchain are never rebuilt by make: a build directory per target
BUILD=$ROOT/build/musl-$ARCH
rm -rf "$BUILD"
mkdir -p "$BUILD" "$OUT"
make -s -C "$ROOT/src" TARGET=camex BUILD_DIR="$BUILD" CROSS_COMPILE="$CROSS" LDLIBS=-static all
BIN=$OUT/camex-$ARCH
cp "$BUILD/camex" "$BIN"

# A static binary has no program interpreter (ld-linux*.so / ld-musl*.so)
if "${CROSS}readelf" -l "$BIN" | grep -q 'Requesting program interpreter'; then
    echo "$BIN is dynamically linked" >&2; exit 1
fi
echo "camex-$ARCH: $(wc -c < "$BIN") bytes, static"

# The name of the full camex until 5.0.0: the same file (#204), until 6.0.0
cp "$BIN" "$OUT/camex-$ARCH-full"

# The client profile (#204, docs/build.md) where the size matters: cameras, routers
CLIENT_BIN=
case "$ARCH" in
    arm|mipsel)
        CLIENT_BUILD=$ROOT/build/musl-$ARCH-client
        rm -rf "$CLIENT_BUILD"
        mkdir -p "$CLIENT_BUILD"
        make -s -C "$ROOT/src" TARGET=camex BUILD_DIR="$CLIENT_BUILD" CROSS_COMPILE="$CROSS" \
            LDLIBS=-static PROFILE=client all
        CLIENT_BIN=$OUT/camex-$ARCH-client
        cp "$CLIENT_BUILD/camex" "$CLIENT_BIN"
        if "${CROSS}readelf" -l "$CLIENT_BIN" | grep -q 'Requesting program interpreter'; then
            echo "$CLIENT_BIN is dynamically linked" >&2; exit 1
        fi
        echo "camex-$ARCH-client: $(wc -c < "$CLIENT_BIN") bytes, static" ;;
esac

if [ "${QEMU:-0}" = 1 ]; then
    # tests/Makefile builds in tests/: build there, then move the binaries away
    TESTS=$(make -s -C "$ROOT/tests" -p -n 2>/dev/null | sed -n 's/^TESTS = //p' | head -1)
    make -s -C "$ROOT/tests" clean
    make -s -C "$ROOT/tests" CC="${CROSS}gcc" EXTRA_CFLAGS=-static all
    for t in $TESTS; do mv "$ROOT/tests/$t" "$BUILD/$t"; done
    for t in $TESTS; do
        echo "== $QEMU_BIN $t"
        # no pipefail in sh: keep the test's own exit status, not that of tail
        out=$(cd "$ROOT/tests" && "$QEMU_BIN" "$BUILD/$t" 2>&1) ||
            { echo "$out"; echo "$t failed under $QEMU_BIN" >&2; exit 1; }
        echo "$out" | tail -1
    done
    "$QEMU_BIN" "$BIN" --version
    if [ -n "$CLIENT_BIN" ]; then
        "$QEMU_BIN" "$CLIENT_BIN" --version
        # It must be the client profile, and refuse to be a server
        "$QEMU_BIN" "$CLIENT_BIN" --version | grep -qx 'features: client, l2, mesh' ||
            { echo "$CLIENT_BIN is not the client profile" >&2; exit 1; }
        if "$QEMU_BIN" "$CLIENT_BIN" --mode server --port 5800 --psk x >/dev/null 2>&1; then
            echo "$CLIENT_BIN did not refuse --mode server" >&2; exit 1
        fi
    fi
    # One arm binary serves ARMv5 to ARMv7 cameras (#228): both seal packets on an ARMv5 CPU
    # without NEON (arm926, as hi3516cv100) and on ARMv6 (arm1176, as fh8852v200), where an
    # ARMv7 instruction outside the NEON code is an Illegal instruction, and take NEON on
    # QEMU's default CPU
    if [ "$ARCH" = arm ]; then
        for b in "$BIN" $CLIENT_BIN; do
            for cpu in arm926 arm1176 default; do
                if [ "$cpu" = default ]; then want=yes; opt=; else want=no; opt="-cpu $cpu"; fi
                # shellcheck disable=SC2086
                out=$("$QEMU_BIN" $opt "$b" --bench-crypto 2>&1) ||
                    { echo "$out"; echo "${b##*/} failed on $cpu" >&2; exit 1; }
                echo "$out" | grep -q "with NEON: $want" ||
                    { echo "$out"; echo "${b##*/} on $cpu: NEON is not $want" >&2; exit 1; }
                echo "${b##*/} on $cpu: $(echo "$out" | tail -1)"
            done
        done
    fi
fi
