#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Copies cross-built binaries to the SK-TDA4VM board (docs/board-sk-tda4vm.md).
#
#   BOARD=user@host deploy/deploy.sh [BUILD_DIR] [PROGRAM...]
#
# BUILD_DIR defaults to build-arm64 (cmake -S . -B build-arm64 -G Ninja
# -DCMAKE_TOOLCHAIN_FILE=deploy/aarch64-ti-sdk.cmake). Without PROGRAM names
# every executable ackline-*, can-host, j1939-req and test_* in BUILD_DIR is
# copied to /opt/ackline/bin, and libcancore.so to /opt/ackline/lib (the
# binaries find it through their rpath). libsocketcan.so.2 comes from the SDK
# sysroot and is copied once by hand. Files are streamed over ssh and renamed
# into place, so a board without sftp works too. BOARD_SSH_OPTS adds ssh options.
set -eu
: "${BOARD:?set BOARD=user@host of the board}"
BUILD=${1:-build-arm64}
[ $# -gt 0 ] && shift
SSH="ssh -o BatchMode=yes ${BOARD_SSH_OPTS:-} $BOARD"
DEST=/opt/ackline/bin
LIB=/opt/ackline/lib
if [ $# -gt 0 ]; then
    LIST="$*"
else
    LIST=$(cd "$BUILD" && ls ackline-* can-host j1939-req test_* 2>/dev/null || true)
fi
$SSH "mkdir -p $DEST $LIB"
for name in $LIST; do
    f="$BUILD/$name"
    [ -f "$f" ] && [ -x "$f" ] || continue
    $SSH "cat > $DEST/$name.new && chmod 755 $DEST/$name.new && mv $DEST/$name.new $DEST/$name" < "$f"
    echo "deployed $name ($(sha256sum "$f" | cut -c1-16))"
done
if [ -f "$BUILD/libcancore.so" ]; then
    $SSH "cat > $LIB/libcancore.so.new && mv $LIB/libcancore.so.new $LIB/libcancore.so" < "$BUILD/libcancore.so"
    echo "deployed libcancore.so"
fi
