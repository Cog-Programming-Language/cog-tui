#!/bin/sh
# Runs inside the build container; start it through scripts/build-native.sh.
set -eu

chmod 1777 /work/tmp
export TMPDIR=/work/tmp TMP=/work/tmp TEMP=/work/tmp
export LC_ALL=C SOURCE_DATE_EPOCH=1767139200

snapshot=http://snapshot.debian.org/archive
cat > /etc/apt/sources.list <<LIST
deb $snapshot/debian/$DEBIAN_SNAPSHOT bullseye main
deb $snapshot/debian/$DEBIAN_SNAPSHOT bullseye-updates main
deb $snapshot/debian-security/$DEBIAN_SNAPSHOT bullseye-security main
LIST
# Packages stay signature-checked; only the expiry of the old snapshot is ignored.
apt_get() {
    apt-get -o Acquire::Check-Valid-Until=false -o Acquire::Retries=5 "$@"
}
apt_get update -qq
DEBIAN_FRONTEND=noninteractive apt_get install -qq -y --no-install-recommends \
    gcc libc6-dev make binutils >/dev/null
gcc --version | head -n 1

arch_flags="-march=x86-64 -mtune=generic"
terminfo_dirs=/etc/terminfo:/lib/terminfo:/usr/share/terminfo:/usr/lib/terminfo:/run/current-system/sw/share/terminfo

mkdir -p /work/source
tar -xzf /ncurses.tar.gz -C /work/source
cd "/work/source/ncurses-$NCURSES_VERSION"
CFLAGS="-O2 $arch_flags -fPIC -fstack-protector-strong" ./configure \
    --prefix=/usr \
    --enable-widec \
    --with-normal \
    --without-shared \
    --without-debug \
    --without-ada \
    --without-cxx \
    --without-cxx-binding \
    --without-progs \
    --without-tests \
    --without-manpages \
    --without-gpm \
    --disable-db-install \
    --with-default-terminfo-dir=/usr/share/terminfo \
    --with-terminfo-dirs="$terminfo_dirs" \
    > /work/configure.log
make -j"$JOBS" libs > /work/make.log 2>&1 || { tail -n 40 /work/make.log; exit 1; }
make DESTDIR=/work/install install.libs install.includes > /work/install.log 2>&1 ||
    { tail -n 40 /work/install.log; exit 1; }

library=/work/install/usr/lib/libncursesw.a
include=/work/install/usr/include

cd /src
# -z nodelete keeps ncurses signal handlers mapped if the host unloads the plugin.
gcc -std=c11 -O2 $arch_flags -Wall -Wextra -Werror -fPIC -fvisibility=hidden \
    -fstack-protector-strong -D_DEFAULT_SOURCE -D_XOPEN_SOURCE=600 \
    -Iinclude -I"$include" \
    -shared native/tui.c "$library" -pthread \
    -Wl,--exclude-libs,ALL -Wl,--no-undefined -Wl,-z,nodelete \
    -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack -Wl,--build-id=sha1 -s \
    -o /work/out/libcog_tui.so
cp "/work/source/ncurses-$NCURSES_VERSION/COPYING" /work/out/COPYING
