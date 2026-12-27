# Source me: sets up PATH etc. for the project-local host tools and the
# ZynqParrot install tree.  `source scripts/env.sh`
_HB_REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
export HB_REPO="$_HB_REPO"
export HB_HOST_PREFIX="$HB_REPO/tools/host"
export ZP_DIR="$HB_REPO/zynq-parrot"
export PATH="$HB_HOST_PREFIX/bin:$ZP_DIR/install/bin:$PATH"
export CPATH="$HB_HOST_PREFIX/include${CPATH:+:$CPATH}"
export LIBRARY_PATH="$HB_HOST_PREFIX/lib${LIBRARY_PATH:+:$LIBRARY_PATH}"
export LD_LIBRARY_PATH="$HB_HOST_PREFIX/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export BOOST_ROOT="$HB_HOST_PREFIX"
export PKG_CONFIG_PATH="$HB_HOST_PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
export ACLOCAL_PATH="$HB_HOST_PREFIX/share/aclocal${ACLOCAL_PATH:+:$ACLOCAL_PATH}"
unset _HB_REPO
