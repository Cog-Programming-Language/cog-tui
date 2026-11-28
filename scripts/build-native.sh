#!/bin/sh
# Reproducibly build build/libcog_tui.so (x86_64-unknown-linux-gnu) in a podman
# container, with ncursesw linked statically from a pinned upstream release.
#
# Environment:
#   NATIVE_CACHE  directory for the source archive and build tree
#                 (default: target/native in this repository)
#   JOBS          parallel make jobs (default: 2)
set -eu

NCURSES_VERSION=6.6
NCURSES_URL=https://ftp.gnu.org/gnu/ncurses/ncurses-$NCURSES_VERSION.tar.gz
NCURSES_SHA256=355b4cbbed880b0381a04c46617b7656e362585d52e9cf84a67e2009b749ff11
# debian:bullseye-slim (glibc 2.31)
IMAGE=docker.io/library/debian@sha256:70509c95d1857a3704c0a5d92ee2e0adac95f612a9386889d70760bfd7c1ebba
# Compiler packages come from this fixed snapshot.debian.org state.
DEBIAN_SNAPSHOT=20260824T000000Z

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cache=${NATIVE_CACHE:-$root/target/native}
mkdir -p "$cache/download" "$cache/tmp"
cache=$(CDPATH= cd -- "$cache" && pwd)
TMPDIR=$cache/tmp
export TMPDIR

archive=$cache/download/ncurses-$NCURSES_VERSION.tar.gz
if [ ! -f "$archive" ]; then
    curl --fail --location --proto '=https' --output "$archive.part" "$NCURSES_URL"
    mv "$archive.part" "$archive"
fi
echo "$NCURSES_SHA256  $archive" | sha256sum --check --strict -

rm -rf "$cache/work"
mkdir -p "$cache/work/tmp" "$cache/work/out"

podman run --rm --platform linux/amd64 \
    --volume "$root:/src:ro" \
    --volume "$archive:/ncurses.tar.gz:ro" \
    --volume "$cache/work:/work" \
    --env NCURSES_VERSION="$NCURSES_VERSION" \
    --env DEBIAN_SNAPSHOT="$DEBIAN_SNAPSHOT" \
    --env JOBS="${JOBS:-2}" \
    "$IMAGE" sh /src/scripts/build-in-container.sh

cmp -s "$cache/work/out/COPYING" "$root/third_party/ncurses/COPYING" || {
    echo "third_party/ncurses/COPYING differs from the upstream archive" >&2
    exit 1
}
mkdir -p "$root/build"
cp "$cache/work/out/libcog_tui.so" "$root/build/libcog_tui.so"
chmod 755 "$root/build/libcog_tui.so"
sha256sum "$root/build/libcog_tui.so"
