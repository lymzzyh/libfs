#!/usr/bin/env sh

set -eu

ROOT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/../../../../.." && pwd)
SRC_DIR="$ROOT_DIR/dependencies/fs/fs/lwext4"
TEST_SRC="$SRC_DIR/tests/ext4_xattr_smoke.c"
BUILD_DIR="${BUILD_DIR:-$(mktemp -d)}"
CC_BIN="${CC:-cc}"

mkdir -p "$BUILD_DIR"

SOURCES=$(find "$SRC_DIR" -maxdepth 1 -name 'ext4*.c' ! -name 'lwext4_vfs.c' -print | sort)

"$CC_BIN" \
    -std=c11 \
    -D_POSIX_C_SOURCE=200809L \
    -DCONFIG_USE_DEFAULT_CFG=1 \
    -DCONFIG_HAVE_OWN_ASSERT=0 \
    -DCONFIG_DEBUG_PRINTF=0 \
    -I"$SRC_DIR/include" \
    -I"$SRC_DIR" \
    $SOURCES \
    "$TEST_SRC" \
    -o "$BUILD_DIR/ext4_xattr_smoke"

"$BUILD_DIR/ext4_xattr_smoke"
