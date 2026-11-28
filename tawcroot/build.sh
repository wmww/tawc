#!/bin/bash
# Build tawcroot via tawcroot/Makefile and stage the production Android
# binary at app/src/main/jniLibs/<abi>/libtawcroot.so (a static ET_EXEC
# named lib*.so so the APK's jniLib extractor ships it).
#
#   tawcroot/build.sh [--abi=aarch64|x86_64|both|host] [--clean] [--testhost] [--tests]
#
# Default ABI is the dev box's Android twin. --abi=host builds everything
# (prod, testhost, tests runner, fixtures) for tawcroot/test.sh.
# --testhost / --tests add the Android testhost / tests runner + fixtures
# for test.sh --device. Only plain prod builds without EXTRA_CFLAGS stage
# into jniLibs.

set -euo pipefail

TAWCROOT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_DIR="$(cd "$TAWCROOT_DIR/.." && pwd)"
# shellcheck source=../scripts/lib/deps.sh
source "$REPO_DIR/scripts/lib/deps.sh"

ABI=""
CLEAN=0
TARGETS=(tawcroot)
for arg in "$@"; do
    case "$arg" in
        --abi=aarch64|--abi=arm64) ABI=aarch64 ;;
        --abi=x86_64|--abi=both|--abi=host) ABI="${arg#--abi=}" ;;
        --testhost) TARGETS+=(tawcroot-testhost) ;;
        --tests)    TARGETS+=(tests fixtures) ;;
        --clean)    CLEAN=1 ;;
        *) echo "ERROR: unknown arg: $arg" >&2; exit 1 ;;
    esac
done
if [ -z "$ABI" ]; then
    case "$(uname -m)" in
        x86_64|amd64) ABI=x86_64 ;;
        *)            ABI=aarch64 ;;
    esac
fi

find_ndk() {
    if [ -z "${ANDROID_NDK_HOME:-}" ]; then
        local sdk="${ANDROID_HOME:-$HOME/Android/Sdk}"
        if [ -d "$sdk/ndk" ]; then
            ANDROID_NDK_HOME="$sdk/ndk/$(ls -1 "$sdk/ndk" | sort -V | tail -1)"
        fi
    fi
    if [ -z "${ANDROID_NDK_HOME:-}" ] || [ ! -d "$ANDROID_NDK_HOME" ]; then
        echo "ERROR: ANDROID_NDK_HOME not set and no NDK found under \$ANDROID_HOME/ndk." >&2
        exit 1
    fi
    export ANDROID_NDK_HOME
}

# Keep only a caller's make options (-j, jobserver): a variable set
# through MAKEFLAGS (EXTRA_CFLAGS=..., OUT=...) would change what gets
# staged behind this script's back. OUT and EXTRA_CFLAGS are passed on
# the command line for the same reason; only the EXTRA_CFLAGS env var
# reaches the build, and it disables staging.
flags=()
first=1
for w in ${MAKEFLAGS:-}; do
    [ "$w" = "--" ] && break
    case "$w" in
        -*)  flags+=("$w") ;;
        *=*) ;;
        *)   [ "$first" = 1 ] && flags+=("$w") ;;
    esac
    first=0
done
export MAKEFLAGS="${flags[*]}"
unset MAKEOVERRIDES MFLAGS
EXTRA_CFLAGS="${EXTRA_CFLAGS:-}"

# Honour a caller's MAKEFLAGS -j; otherwise use every core.
JOBS=()
case " ${MAKEFLAGS} " in *" -j"*|*" j"*) ;; *) JOBS=(-j"$(nproc)") ;; esac

run_make() {
    local abi="$1"; shift
    if [ "$CLEAN" = "1" ]; then rm -rf "$REPO_DIR/build/tawcroot-$abi"; fi
    echo "==> tawcroot ($abi): $*"
    make -s --no-print-directory -C "$TAWCROOT_DIR" "${JOBS[@]}" ABI="$abi" \
        OUT="$REPO_DIR/build/tawcroot-$abi" EXTRA_CFLAGS="$EXTRA_CFLAGS" "$@"
}

case "$ABI" in
    host)
        dep_ensure cleat
        run_make host all
        echo "==> host outputs in build/tawcroot-host/"
        ;;
    *)
        find_ndk
        case " ${TARGETS[*]} " in *" tests "*) dep_ensure cleat ;; esac
        [ "$ABI" = both ] && abis=(aarch64 x86_64) || abis=("$ABI")
        for abi in "${abis[@]}"; do
            run_make "$abi" "${TARGETS[@]}"
            out="$REPO_DIR/build/tawcroot-$abi/libtawcroot.so"
            if [ "${#TARGETS[@]}" -gt 1 ]; then
                echo "    test build: not staged into jniLibs"
            elif [ -n "$EXTRA_CFLAGS" ]; then
                echo "    EXTRA_CFLAGS set: not staged into jniLibs"
            else
                jni="$REPO_DIR/app/src/main/jniLibs/$([ "$abi" = aarch64 ] && echo arm64-v8a || echo x86_64)"
                mkdir -p "$jni"
                cmp -s "$out" "$jni/libtawcroot.so" || cp -f "$out" "$jni/libtawcroot.so"
                echo "    $(stat -c %s "$out") bytes, staged at ${jni#"$REPO_DIR"/}/libtawcroot.so"
            fi
        done
        ;;
esac
echo "==> tawcroot build OK"
