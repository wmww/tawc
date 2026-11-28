#!/bin/bash
# Run the cleat tawcroot test runner (layers: notes/tawcroot/testing.md).
#
#   tawcroot/test.sh [--host|--device] [--no-build] [FILTER...]
#
# FILTERs are full-match regexes on `module`, `name` or `module::name`,
# OR-combined (e.g. `handler/test_foundation_smoke`, `.*smoke.*`).
# --device cross-builds runner, binaries and fixtures, pushes them to
# $TAWC_SCRATCH and runs there as the shell uid; the device comes from
# scripts/lib/select-device.sh. TAWC_TARGET=physical|emulator also selects
# device mode unless --host is given.

set -euo pipefail

TAWCROOT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_DIR="$(cd "$TAWCROOT_DIR/.." && pwd)"

BUILD=1
MODE=host
MODE_EXPLICIT=0
PASSTHROUGH=()
for arg in "$@"; do
    case "$arg" in
        --no-build) BUILD=0 ;;
        --host)     MODE=host;   MODE_EXPLICIT=1 ;;
        --device)   MODE=device; MODE_EXPLICIT=1 ;;
        *)          PASSTHROUGH+=("$arg") ;;
    esac
done

# `TAWC_TARGET=physical|emulator` flips device mode on without `--device`,
# matching the convention other TAWC scripts use. An explicit
# `--host` / `--device` flag wins over the env var.
if [ "$MODE_EXPLICIT" = "0" ]; then
    case "${TAWC_TARGET:-}" in
        physical|emulator)  MODE=device ;;
    esac
fi

# ---- host mode -----------------------------------------------------------
if [ "$MODE" = "host" ]; then
    OUT="$REPO_DIR/build/tawcroot-host"
    mkdir -p "$OUT"
    # One run per checkout at a time: build and scratch dir are shared.
    exec 9>"$OUT/.test.lock"
    flock -n 9 || { echo "==> waiting for another test.sh in this checkout"; flock 9; }
    if [ "$BUILD" = "1" ]; then
        "$TAWCROOT_DIR/build.sh" --abi=host
    fi
    BIN="$OUT/tests"
    [ -x "$BIN" ] || { echo "ERROR: $BIN missing — drop --no-build?" >&2; exit 1; }
    # Per-checkout scratch dir baked in by the Makefile. Wipe it before
    # (a dead run may have left read-only trees) and after the run.
    TEST_TMPDIR=$(cat "$OUT/test-tmpdir")
    wipe_tmpdir() {
        chmod -R u+rwx "$TEST_TMPDIR" 2>/dev/null || true
        rm -rf "$TEST_TMPDIR"
    }
    wipe_tmpdir
    trap wipe_tmpdir EXIT
    # The host tests binary is built with ASan+UBSan (see Makefile).
    # Callers can override by exporting their own ASAN_OPTIONS.
    export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_stack_use_after_return=1:strict_string_checks=1}"
    "$BIN" "${PASSTHROUGH[@]}"
    exit $?
fi

# ---- device mode ---------------------------------------------------------
# shellcheck disable=SC1091
source "$REPO_DIR/scripts/lib/select-device.sh"   # sets ANDROID_SERIAL
# shellcheck disable=SC1091
source "$REPO_DIR/scripts/lib/tawc-scratch.sh"    # sets TAWC_SCRATCH

# $TAWC_SCRATCH is one dir per device: serialize runs from all checkouts.
exec 8>"/tmp/tawcroot-device-test-$ANDROID_SERIAL.lock"
flock -n 8 || { echo "==> waiting for another device test run on $ANDROID_SERIAL"; flock 8; }

DEVICE_ABI=$(adb shell getprop ro.product.cpu.abi | tr -d '\r\n')
case "$DEVICE_ABI" in
    arm64-v8a)  BUILD_ABI=aarch64 ;;
    x86_64)     BUILD_ABI=x86_64 ;;
    *) echo "ERROR: unsupported device ABI: '$DEVICE_ABI'" >&2; exit 1 ;;
esac

if [ "$BUILD" = "1" ]; then
    "$TAWCROOT_DIR/build.sh" "--abi=$BUILD_ABI" --testhost --tests
fi

# On-device paths are baked into `tests` (RUN_DIR in tawcroot/Makefile).
LOCAL="$REPO_DIR/build/tawcroot-$BUILD_ABI"
for f in libtawcroot-testhost.so libtawcroot.so tests programs/wrap; do
    [ -f "$LOCAL/$f" ] || { echo "ERROR: $LOCAL/$f missing — drop --no-build?" >&2; exit 1; }
done
TMPDIR_ON_DEVICE=$TAWC_SCRATCH/tt-rootless

# A rooted adbd would run everything as real root, which production never
# is and which makes the identity/DAC checks self-skip: drop to shell.
AS_SHELL=""
if [ "$(adb shell id -u | tr -d '\r\n')" = "0" ]; then
    AS_SHELL="su shell"
fi

adb shell "rm -rf $TAWC_SCRATCH/programs" >/dev/null
adb push "$LOCAL/libtawcroot-testhost.so" "$TAWC_SCRATCH/tawcroot-testhost" >/dev/null
adb push "$LOCAL/libtawcroot.so" "$TAWC_SCRATCH/tawcroot" >/dev/null
adb push "$LOCAL/tests" "$TAWC_SCRATCH/tests" >/dev/null
adb push "$LOCAL/programs" "$TAWC_SCRATCH/" >/dev/null

# Fresh scratch rootfs dir (chmod first: a dead run can leave a 0555 tree).
# FIFO/mknod and successful AF_UNIX bind checks are host-only (shell
# SELinux denies them on shell_data_file); the tests self-skip.
adb shell "chmod -R u+rwx $TMPDIR_ON_DEVICE 2>/dev/null; rm -rf $TMPDIR_ON_DEVICE && mkdir -p $TMPDIR_ON_DEVICE"
if [ -n "$AS_SHELL" ]; then
    adb shell "chown -R shell:shell $TAWC_SCRATCH/tawcroot $TAWC_SCRATCH/tawcroot-testhost $TAWC_SCRATCH/tests $TAWC_SCRATCH/programs $TMPDIR_ON_DEVICE"
fi

# Filters are single-quoted for the device shell (they never contain ').
PT_QUOTED=""
for a in "${PASSTHROUGH[@]}"; do PT_QUOTED+=" '$a'"; done
CMD="cd $TAWC_SCRATCH && ./tests$PT_QUOTED"
[ -z "$AS_SHELL" ] || CMD="$AS_SHELL sh -c \"$CMD\""

echo "=== running cleat tests on $ANDROID_SERIAL ($BUILD_ABI, uid $([ -n "$AS_SHELL" ] && echo "shell via su" || echo "adb shell")) ==="
# Vendor adb shells don't always forward exit codes: use a sentinel line.
TMPLOG=$(mktemp)
trap 'rm -f "$TMPLOG"' EXIT
adb shell "$CMD; echo __exit=\$?" | tee "$TMPLOG"
got=$(grep -oE '__exit=[0-9]+' "$TMPLOG" | tail -1 | cut -d= -f2 || true)
if [ "${got:-}" != "0" ]; then
    echo "FAIL: cleat orchestrator exit code = ${got:-<missing>}" >&2
    exit 1
fi
