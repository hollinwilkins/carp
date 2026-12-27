#!/usr/bin/env bash
# Build the host build-prerequisites that Ubuntu would normally provide via apt
# (see docs/bringup.md "Missing system packages") into a project-local prefix,
# so no sudo is needed.  Idempotent: each package is skipped if already built.
#
# Usage: scripts/build-host-tools.sh [prefix]
#   default prefix: <repo>/tools/host
# Afterwards: source scripts/env.sh
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PREFIX="${1:-$REPO/tools/host}"
SRC="$REPO/tools/src"
JOBS="${JOBS:-$(nproc)}"
GNU="https://ftpmirror.gnu.org/gnu"

mkdir -p "$PREFIX" "$SRC"
export PATH="$PREFIX/bin:$PATH"
export CPATH="$PREFIX/include${CPATH:+:$CPATH}"
export LIBRARY_PATH="$PREFIX/lib${LIBRARY_PATH:+:$LIBRARY_PATH}"
export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
# GCC 15 defaults to C23; older gnulib-based packages (m4 1.4.19 etc.) fail
# on it ("expected identifier before 'int'" in gl_list.h). Pin gnu17.
export CFLAGS="${CFLAGS:--O2 -std=gnu17}"

# name  version  url  extra-configure-flags
PKGS=(
  "m4        1.4.19 $GNU/m4/m4-1.4.19.tar.xz"
  "autoconf  2.72   $GNU/autoconf/autoconf-2.72.tar.xz"
  "automake  1.17   $GNU/automake/automake-1.17.tar.xz"
  "libtool   2.5.4  $GNU/libtool/libtool-2.5.4.tar.xz"
  "bison     3.8.2  $GNU/bison/bison-3.8.2.tar.xz"
  "flex      2.6.4  https://github.com/westes/flex/releases/download/v2.6.4/flex-2.6.4.tar.gz"
  "texinfo   7.1.1  $GNU/texinfo/texinfo-7.1.1.tar.xz"
  "gawk      5.3.1  $GNU/gawk/gawk-5.3.1.tar.xz"
  "help2man  1.49.3 $GNU/help2man/help2man-1.49.3.tar.xz"
  "gmp       6.3.0  $GNU/gmp/gmp-6.3.0.tar.xz --disable-shared --enable-static --with-pic"
  "mpfr      4.2.1  $GNU/mpfr/mpfr-4.2.1.tar.xz --disable-shared --enable-static --with-pic --with-gmp=PREFIX"
  "mpc       1.3.1  $GNU/mpc/mpc-1.3.1.tar.gz --disable-shared --enable-static --with-pic --with-gmp=PREFIX --with-mpfr=PREFIX"
  "expat     2.6.4  https://github.com/libexpat/libexpat/releases/download/R_2_6_4/expat-2.6.4.tar.xz --disable-shared --enable-static --with-pic --without-docbook"
)

for line in "${PKGS[@]}"; do
  read -r name ver url extra <<<"$line"
  extra="${extra//PREFIX/$PREFIX}"
  stamp="$PREFIX/.built-$name-$ver"
  [[ -f "$stamp" ]] && { echo "== $name $ver already built"; continue; }
  echo "== building $name $ver"
  tarball="$SRC/$(basename "$url")"
  [[ -f "$tarball" ]] || curl -fL --retry 3 -o "$tarball" "$url"
  sha256sum "$tarball" >> "$SRC/SHA256SUMS.observed"
  rm -rf "$SRC/$name-$ver" && tar -C "$SRC" -xf "$tarball"
  bld="$SRC/build-$name"; rm -rf "$bld"; mkdir -p "$bld"
  # flex's own build wants help2man for its manpage; skip docs where possible
  ( cd "$bld" && "$SRC/$name-$ver/configure" --prefix="$PREFIX" $extra >configure.log 2>&1 \
      && make -j"$JOBS" >make.log 2>&1 && make install >install.log 2>&1 ) \
    || { echo "!! $name failed; see $bld/*.log"; exit 1; }
  touch "$stamp"
done
# Boost: ZynqParrot cosim links boost_coroutine/context/system
# (cosim/mk/Makefile.sim:51-53, cosim/include/common/bsg_axil.h:17).
# Version matches upstream's docker/Dockerfile.ubuntu24.04.
BOOST_VER=1.82.0; BOOST_U=${BOOST_VER//./_}
if [[ ! -f "$PREFIX/.built-boost-$BOOST_VER" ]]; then
  echo "== building boost $BOOST_VER (coroutine, context, system)"
  tarball="$SRC/boost_$BOOST_U.tar.gz"
  [[ -f "$tarball" ]] || curl -fL --retry 3 -o "$tarball" \
    "https://archives.boost.io/release/$BOOST_VER/source/boost_$BOOST_U.tar.gz"
  sha256sum "$tarball" >> "$SRC/SHA256SUMS.observed"
  rm -rf "$SRC/boost_$BOOST_U" && tar -C "$SRC" -xf "$tarball"
  ( cd "$SRC/boost_$BOOST_U" \
    && ./bootstrap.sh --prefix="$PREFIX" --with-libraries=coroutine,context,system >bootstrap.log 2>&1 \
    && ./b2 -j"$JOBS" --prefix="$PREFIX" toolset=gcc install >b2.log 2>&1 ) \
    || { echo "!! boost failed; see $SRC/boost_$BOOST_U/*.log"; exit 1; }
  touch "$PREFIX/.built-boost-$BOOST_VER"
fi

# Ubuntu's python-is-python3: bsg_replicant hardware/hardware.mk:119-121
# (charv2hex) calls bare `python`; without it the ROM gets an empty entry and
# Verilator fails with "Number is missing value digits: 32'b".
ln -sf "$(command -v python3)" "$PREFIX/bin/python"

echo "host tools installed in $PREFIX"
