#!/bin/bash
# Cross-compile Xwayland for Android (bionic) and stage it for
# packaging into the APK. Loosely modelled on `scripts/build-libhybris.sh`
# but targets the Android NDK toolchain instead of the host glibc cross-
# compiler — Xwayland is launched as a child of the compositor (which is
# the Android app process), so it must be bionic-linked.
#
# This is a layered build: each upstream dependency is cloned into
# `./deps/xwayland-src/<lib>/` (gitignored) and cross-compiled into
# `build/xwayland-<abi>/install/{bin,lib,include,share}` with the
# install dir acting as both the staging area and the pkg-config sysroot
# for downstream libs.
#
# Output:
#   build/xwayland-<abi>/install/bin/Xwayland     # the binary the compositor exec()s
#   build/xwayland-<abi>/install/lib/*.so         # libraries Xwayland dlopen/DT_NEEDED's
#   build/xwayland-<abi>/install/share/X11/xkb/   # XKB data (subset)
#
# Usage:
#   scripts/build-xwayland.sh           # incremental
#   scripts/build-xwayland.sh --abi=x86_64
#   scripts/build-xwayland.sh --clean   # wipe install + builddirs
#   scripts/build-xwayland.sh --only=<lib>   # build just one stage
#   scripts/build-xwayland.sh --fetch-only   # clone/download every source, build nothing
#
# Build-time deps (host packages): meson, ninja, pkg-config, python3,
# python3-libxml2, xsltproc, autoconf, automake, libtool, perl, expat
# (headers; for the native wayland-scanner). The NDK is located via
# $ANDROID_NDK_HOME (or under $ANDROID_HOME/ndk/<version>/).

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
# shellcheck source=lib/deps.sh
source "$SCRIPT_DIR/lib/deps.sh"
SRC_ROOT="$REPO_DIR/deps/xwayland-src"
PATCH_ROOT="$REPO_DIR/deps/xwayland-patches"

# Where the X11 / XIM / ICE / wayland sockets live in our world. Patches
# substitute @TAWC_TMP_PREFIX@ -> this; the compositor mkdirs it on startup.
# Each install method's bind config surfaces this dir at /tmp/.X11-unix inside
# the rootfs (asymmetric bind on tawcroot/proot, real bind-mount on chroot) so
# X clients find `:0` at the standard /tmp/.X11-unix/X0 path.
#
# Keep this relative to <appData>. The compositor sets <appData> as Xwayland's
# cwd before spawning it so one binary works for multi-user/profile installs.
TAWC_TMP_PREFIX="share/xtmp"

ABI=aarch64
CLEAN=0
ONLY=""
FETCH_ONLY=0
for arg in "$@"; do
    case "$arg" in
        --abi=aarch64|--abi=arm64|--abi=arm64-v8a) ABI=aarch64 ;;
        --abi=x86_64) ABI=x86_64 ;;
        --clean) CLEAN=1 ;;
        --only=*) ONLY="${arg#--only=}" ;;
        --fetch-only) FETCH_ONLY=1 ;;
        *) echo "ERROR: unknown arg: $arg" >&2; exit 1 ;;
    esac
done

# libmd ships as a release tarball rather than a git repo, so it can't
# live in deps/deps.list. Version + hash are the pin; bump both together.
# sha512 of this tarball matches Alpine 3.19's libmd APKBUILD; Debian's
# .orig.tar.xz is byte-identical and serves as the mirror.
LIBMD_VERSION="1.1.0"
LIBMD_SHA256="1bd6aa42275313af3141c7cf2e5b964e8b1fd488025caf2f971f43b00776b332"
LIBMD_TARBALL="$SRC_ROOT/libmd-$LIBMD_VERSION.tar.xz"
fetch_libmd_tarball() {
    dep_fetch_tarball \
        "https://archive.hadrons.org/software/libmd/libmd-$LIBMD_VERSION.tar.xz" \
        "$LIBMD_SHA256" "$LIBMD_TARBALL" \
        "https://deb.debian.org/debian/pool/main/libm/libmd/libmd_$LIBMD_VERSION.orig.tar.xz"
}

# Ensure $name is checked out at its pinned commit (from deps/deps.list)
# and patches from deps/xwayland-patches/<name>/ are applied. Idempotent: a
# `.tawc-patches-applied-<sha>` sentinel (untracked, in the dep tree)
# encodes a hash of the patch dir, so editing the patch set invalidates
# it automatically. `scripts/update-deps.sh` wipes any sentinel on reset,
# so the next build re-patches when the manifest moves too.
clone_pinned() {
    local name="$1"
    local patch_dir="$PATCH_ROOT/$name"
    dep_apply_patches "$name" "$patch_dir" "s|@TAWC_TMP_PREFIX@|$TAWC_TMP_PREFIX|g"
}

# --fetch-only: every source this script would clone or download, with
# the patches applied, and nothing else — no NDK or host tools needed.
# This is the F-Droid prebuild path (scripts/fetch-release-deps.sh): the
# sources have to be on disk before F-Droid scans the tree.
if [ "$FETCH_ONLY" = 1 ]; then
    while IFS= read -r name; do
        clone_pinned "$name"
    done < <(deps_names_with_dest_prefix deps/xwayland-src/)
    fetch_libmd_tarball
    exit 0
fi

OUT_DIR="$REPO_DIR/build/xwayland-$ABI"
PREFIX="$OUT_DIR/install"
PC_DIR="$PREFIX/lib/pkgconfig"
# Build-machine tools we compile ourselves rather than take from the host
# (currently just wayland-scanner — see stage_wayland_scanner).
NATIVE_PREFIX="$OUT_DIR/native"
NATIVE_PC_DIR="$NATIVE_PREFIX/lib/pkgconfig"

# ── NDK toolchain ──
if [ -z "${ANDROID_NDK_HOME:-}" ]; then
    DEFAULT_SDK="${ANDROID_HOME:-$HOME/Android/Sdk}"
    if [ -d "$DEFAULT_SDK/ndk" ]; then
        ANDROID_NDK_HOME="$DEFAULT_SDK/ndk/$(ls -1 "$DEFAULT_SDK/ndk" | sort -V | tail -1)"
    fi
fi
if [ -z "${ANDROID_NDK_HOME:-}" ] || [ ! -d "$ANDROID_NDK_HOME" ]; then
    echo "ERROR: ANDROID_NDK_HOME not set and no NDK found under \$ANDROID_HOME/ndk." >&2
    exit 1
fi
NDK_BIN="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin"
NDK_SYSROOT="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/sysroot"
NDK_API=29
case "$ABI" in
    aarch64)
        TRIPLE=aarch64-linux-android
        MESON_CPU_FAMILY=aarch64
        MESON_CPU=aarch64
        ;;
    x86_64)
        TRIPLE=x86_64-linux-android
        MESON_CPU_FAMILY=x86_64
        MESON_CPU=x86_64
        ;;
    *) echo "ERROR: unsupported ABI '$ABI'" >&2; exit 1 ;;
esac
CC="$NDK_BIN/${TRIPLE}${NDK_API}-clang"
CXX="$NDK_BIN/${TRIPLE}${NDK_API}-clang++"
AR="$NDK_BIN/llvm-ar"
RANLIB="$NDK_BIN/llvm-ranlib"
STRIP="$NDK_BIN/llvm-strip"
NM="$NDK_BIN/llvm-nm"
LD="$NDK_BIN/ld.lld"
[ -x "$CC" ] || { echo "ERROR: clang not at $CC" >&2; exit 1; }

# ── Host build tools ──
for tool in meson ninja pkg-config python3 autoreconf libtool make perl; do
    command -v "$tool" >/dev/null || {
        echo "ERROR: '$tool' not on PATH." >&2
        exit 1
    }
done

# ── Cleanup / dirs ──
if [ "$CLEAN" = "1" ]; then
    echo "==> wiping $OUT_DIR"
    rm -rf "$OUT_DIR"
fi
mkdir -p "$SRC_ROOT" "$PREFIX/lib" "$PREFIX/include" "$PREFIX/share" "$PC_DIR" "$NATIVE_PC_DIR"

# For autotools builds: set host (cross) pkg-config search path
# explicitly via env. For meson builds: don't set the env (it shadows
# both native and host pkg-config calls when meson invokes them); the
# meson cross-file's `pkg_config_libdir` property handles the host side
# while native deps fall through to the default /usr/lib/pkgconfig.
PC_LIBDIR_CROSS="$PC_DIR:$PREFIX/share/pkgconfig"
# So autoreconf in downstream stages picks up xorg-macros / xtrans / etc.
# from our staging dir rather than (only) the host /usr/share/aclocal.
export ACLOCAL_PATH="$PREFIX/share/aclocal:${ACLOCAL_PATH:-}"

# Universal flags for every cross-compile.
CFLAGS_CROSS="-fPIC -O2 -DANDROID -D_GNU_SOURCE -I$PREFIX/include"
# 16 KB ELF alignment: required on 16 KB-page devices.
LDFLAGS_CROSS="-L$PREFIX/lib -Wl,-rpath-link,$PREFIX/lib -Wl,-z,max-page-size=16384"

# ── Helpers ──

# Generate a meson cross-file targeting the NDK toolchain. Regenerated
# every run so the NDK path is always current.
CROSS_FILE="$OUT_DIR/android-cross.ini"
gen_meson_cross() {
    cat >"$CROSS_FILE" <<EOF
[binaries]
c       = '$CC'
cpp     = '$CXX'
ar      = '$AR'
strip   = '$STRIP'
ld      = '$LD'
pkg-config = 'pkg-config'

[built-in options]
c_args = ['-fPIC', '-O2', '-DANDROID', '-D_GNU_SOURCE', '-I$PREFIX/include']
cpp_args = ['-fPIC', '-O2', '-DANDROID', '-D_GNU_SOURCE', '-I$PREFIX/include']
c_link_args = ['-L$PREFIX/lib', '-Wl,-rpath-link,$PREFIX/lib', '-Wl,-z,max-page-size=16384']
cpp_link_args = ['-L$PREFIX/lib', '-Wl,-rpath-link,$PREFIX/lib', '-Wl,-z,max-page-size=16384']

[host_machine]
system = 'android'
cpu_family = '$MESON_CPU_FAMILY'
cpu = '$MESON_CPU'
endian = 'little'

[properties]
# Don't set sys_root — the aarch64-linux-android29-clang wrapper already
# bakes in -isysroot, and a cross-file sys_root double-prefixes absolute
# paths in our staged .pc files (Xwayland's wayland-protocols XML lookup
# breaks with /sysroot/sysroot/... paths).
pkg_config_libdir = '$PC_DIR:$PREFIX/share/pkgconfig'
EOF
}
gen_meson_cross

# Native (build-machine) file. Its only job is to put our own
# $NATIVE_PREFIX ahead of the host's pkg-config path, so meson's
# `native: true` dependency lookups find the wayland-scanner we build
# from the pinned source instead of whatever the host distro ships.
NATIVE_FILE="$OUT_DIR/native.ini"
gen_meson_native() {
    local host_pc_path
    host_pc_path="$(pkg-config --variable pc_path pkg-config 2>/dev/null || true)"
    [ -n "$host_pc_path" ] || host_pc_path="/usr/lib/pkgconfig:/usr/share/pkgconfig"
    cat >"$NATIVE_FILE" <<EOF
[properties]
pkg_config_libdir = '$NATIVE_PC_DIR:$NATIVE_PREFIX/share/pkgconfig:$host_pc_path'
EOF
}
gen_meson_native

# Wrapper invoking autotools configure with NDK toolchain.
configure_autotools() {
    local extra=("$@")
    PKG_CONFIG_LIBDIR="$PC_LIBDIR_CROSS" \
    PKG_CONFIG_PATH="" \
    ./configure \
        --host="$TRIPLE" \
        --prefix="$PREFIX" \
        --libdir="$PREFIX/lib" \
        CC="$CC" CXX="$CXX" AR="$AR" RANLIB="$RANLIB" STRIP="$STRIP" \
        CFLAGS="$CFLAGS_CROSS" \
        CPPFLAGS="-I$PREFIX/include" \
        LDFLAGS="$LDFLAGS_CROSS" \
        PKG_CONFIG="pkg-config" \
        "${extra[@]}"
}

# Run a meson setup + ninja install in $name's builddir under OUT_DIR.
build_meson() {
    local name="$1"; shift
    local src="$SRC_ROOT/$name"
    local build="$OUT_DIR/build-$name"
    local setup_stamp="$build/.tawc-meson-setup.sha256"
    local setup_sig
    setup_sig=$(
        {
            printf 'src=%s\nprefix=%s\nlibdir=lib\nbuildtype=release\n' "$src" "$PREFIX"
            printf 'default_library=shared\n'
            sha256sum "$CROSS_FILE" "$NATIVE_FILE"
            printf 'arg=%s\n' "$@"
        } | sha256sum | awk '{print $1}'
    )
    if [ ! -f "$build/build.ninja" ]; then
        echo "==> meson setup $name"
        meson setup "$build" "$src" \
            --cross-file "$CROSS_FILE" \
            --native-file "$NATIVE_FILE" \
            --prefix="$PREFIX" \
            --libdir=lib \
            --buildtype=release \
            -Ddefault_library=shared \
            "$@"
        printf '%s\n' "$setup_sig" >"$setup_stamp"
    elif [ ! -f "$setup_stamp" ] || [ "$(cat "$setup_stamp")" != "$setup_sig" ]; then
        # --wipe, not --reconfigure: reconfigure keeps the old builddir's
        # cross-file values (e.g. c_link_args), so flag changes never land.
        echo "==> meson re-setup $name"
        meson setup --wipe "$build" "$src" \
            --cross-file "$CROSS_FILE" \
            --native-file "$NATIVE_FILE" \
            --prefix="$PREFIX" \
            --libdir=lib \
            --buildtype=release \
            -Ddefault_library=shared \
            "$@"
        printf '%s\n' "$setup_sig" >"$setup_stamp"
    fi
    echo "==> ninja install $name"
    ninja -C "$build" install
}

build_autotools() {
    local name="$1"; shift
    local src="$SRC_ROOT/$name"
    ( cd "$src" && \
        if { [ -f .tawc-autotools-host ] && [ "$(cat .tawc-autotools-host)" != "$TRIPLE" ]; } || \
           { [ ! -f .tawc-autotools-host ] && [ -f Makefile ]; }; then \
            make distclean >/dev/null 2>&1 || make clean >/dev/null 2>&1 || true; \
            rm -f config.cache; \
        fi && \
        if [ ! -f configure ]; then NOCONFIGURE=1 ./autogen.sh 2>/dev/null || autoreconf -fi; fi && \
        configure_autotools "$@" && \
        make -j"$(nproc)" && \
        make install && \
        printf '%s\n' "$TRIPLE" > .tawc-autotools-host )
}

stage_should_run() {
    [ -z "$ONLY" ] || [ "$ONLY" = "$1" ]
}

# ── Stages ──
# Each stage:
#   - clones a pinned upstream tag into $SRC_ROOT/<name>/
#   - cross-compiles + installs into $PREFIX
#   - leaves a .pc file in $PC_DIR for downstream stages

stage_xorg_macros() {
    stage_should_run xorg-macros || return 0
    clone_pinned util-macros
    # Noarch m4 macros — installs share/aclocal + .pc only. No
    # cross-compile needed; the host autoreconf consumes the macros.
    local src="$SRC_ROOT/util-macros"
    if [ ! -f "$src/configure" ]; then ( cd "$src" && autoreconf -fi ); fi
    ( cd "$src" && \
        ./configure --prefix="$PREFIX" && \
        make install )
}

stage_xorgproto() {
    stage_should_run xorgproto || return 0
    clone_pinned xorgproto
    # xorgproto is header-only — meson install dumps headers + .pc files.
    # Use a builddir under $OUT_DIR so the source tree stays clean.
    build_meson xorgproto -Dlegacy=true
}

stage_xtrans() {
    stage_should_run xtrans || return 0
    clone_pinned xtrans
    build_autotools xtrans --disable-docs
}

stage_wayland_scanner() {
    stage_should_run wayland-scanner || return 0
    # libwayland's cross build looks up a *native* wayland-scanner whose
    # pkg-config version equals the pinned source version exactly (meson
    # reads a bare `version:` as `==`), so a host wayland package even one
    # release ahead of our pin fails the whole build. Build the scanner
    # from our own pinned tree into $NATIVE_PREFIX and let the native
    # machine file point pkg-config at it — the host's wayland-dev version
    # then doesn't matter, and every generated protocol file matches the
    # libwayland we ship.
    clone_pinned wayland
    local src="$SRC_ROOT/wayland"
    local build="$OUT_DIR/build-wayland-scanner"
    if [ ! -f "$build/build.ninja" ]; then
        echo "==> meson setup wayland-scanner (native)"
        meson setup "$build" "$src" \
            --native-file "$NATIVE_FILE" \
            --prefix="$NATIVE_PREFIX" \
            --libdir=lib \
            --buildtype=release \
            -Dscanner=true \
            -Dlibraries=false \
            -Dtests=false \
            -Ddocumentation=false \
            -Ddtd_validation=false
    fi
    echo "==> ninja install wayland-scanner (native)"
    ninja -C "$build" install
}

stage_wayland_protocols() {
    stage_should_run wayland-protocols || return 0
    clone_pinned wayland-protocols
    # Build-time only: the XML files + .pc.
    build_meson wayland-protocols -Dtests=false
}

stage_libxcvt() {
    stage_should_run libxcvt || return 0
    clone_pinned libxcvt
    build_meson libxcvt
}

stage_pixman() {
    stage_should_run pixman || return 0
    clone_pinned pixman
    build_meson pixman -Dtests=disabled -Ddemos=disabled -Dgtk=disabled
}

stage_libffi() {
    stage_should_run libffi || return 0
    clone_pinned libffi
    build_autotools libffi \
        --disable-multi-os-directory \
        --disable-docs
}

stage_wayland() {
    stage_should_run wayland || return 0
    # libwayland upstream builds wayland-scanner (host tool) AND
    # libwayland-{client,server,egl,cursor}. We only need the client lib
    # at runtime — Xwayland uses it to talk to the compositor. The
    # scanner is only needed at build time and stage_wayland_scanner
    # already built it natively from this same pinned tree.
    clone_pinned wayland
    build_meson wayland \
        -Dscanner=false \
        -Dtests=false \
        -Ddocumentation=false \
        -Ddtd_validation=false \
        -Dlibraries=true
}

stage_libxau() {
    stage_should_run libxau || return 0
    clone_pinned libxau
    build_autotools libxau
}

stage_xcb_proto() {
    stage_should_run xcb-proto || return 0
    clone_pinned xcb-proto
    # noarch: Python module + XML protocol files. Configure with python
    # but no compile.
    local src="$SRC_ROOT/xcb-proto"
    if [ ! -f "$src/configure" ]; then ( cd "$src" && autoreconf -fi ); fi
    ( cd "$src" && \
        ./configure --prefix="$PREFIX" PYTHON=python3 && \
        make install )
}

stage_libxcb() {
    stage_should_run libxcb || return 0
    clone_pinned libxcb
    # libxcb uses libxslt + python at build to generate sources from
    # xcb-proto's XML. Cross-compile the resulting .c, but the codegen
    # itself runs on host with our staged xcbproto.
    build_autotools libxcb \
        --disable-devel-docs \
        --without-doxygen \
        PYTHON=python3 \
        XCBPROTO_CFLAGS="-I$PREFIX/include" \
        XCBPROTO_LIBS=""
}

stage_libx11() {
    stage_should_run libx11 || return 0
    # libxkbfile actually links libX11 (it pokes Display* internals to
    # load XKB keymaps); Xwayland transitively pulls libX11 via that
    # path. Patches inline FIONREAD's value (bionic compat) — see
    # deps/xwayland-patches/libx11/.
    clone_pinned libx11
    build_autotools libx11 \
        --disable-xthreads \
        --disable-thread-safety-constructor \
        --disable-xcms \
        --disable-xf86bigfont \
        --disable-loadable-i18n \
        --without-fop \
        --without-xmlto \
        --without-launchd \
        --enable-malloc0returnsnull
}

stage_libxkbfile() {
    stage_should_run libxkbfile || return 0
    clone_pinned libxkbfile
    build_autotools libxkbfile
}

stage_freetype() {
    stage_should_run freetype || return 0
    # Pinned upstream tag rather than the gitlab mirror so we don't need
    # to track sourceforge layout.
    clone_pinned freetype
    build_meson freetype \
        -Dzlib=disabled \
        -Dbzip2=disabled \
        -Dpng=disabled \
        -Dharfbuzz=disabled \
        -Dbrotli=disabled \
        -Dtests=disabled
}

stage_font_util() {
    stage_should_run font-util || return 0
    clone_pinned font-util
    # Noarch m4 macros + scripts; no cross-compile.
    local src="$SRC_ROOT/font-util"
    if [ ! -f "$src/configure" ]; then ( cd "$src" && autoreconf -fi ); fi
    ( cd "$src" && \
        ./configure --prefix="$PREFIX" && \
        make install )
}

stage_libfontenc() {
    stage_should_run libfontenc || return 0
    clone_pinned libfontenc
    build_autotools libfontenc \
        --with-encodingsdir="$PREFIX/share/fonts/X11/encodings"
}

stage_libxfont2() {
    stage_should_run libxfont2 || return 0
    clone_pinned libxfont2
    build_autotools libxfont2 \
        --disable-devel-docs \
        --without-fop \
        --without-xmlto
}

stage_libdrm() {
    stage_should_run libdrm || return 0
    # xwayland-window.h includes <xf86drm.h> unconditionally even when
    # `-Ddrm=false`; we have to ship libdrm. Vendor-specific drivers
    # (intel/radeon/amdgpu) are turned off — only the generic xf86drm
    # API is needed for header consumption.
    clone_pinned libdrm
    build_meson libdrm \
        -Dintel=disabled -Dradeon=disabled -Damdgpu=disabled \
        -Dnouveau=disabled -Dvmwgfx=disabled -Dexynos=disabled \
        -Dfreedreno=disabled -Dvc4=disabled -Detnaviv=disabled \
        -Dvalgrind=disabled \
        -Dtests=false \
        -Dman-pages=disabled
}

stage_libxshmfence() {
    stage_should_run libxshmfence || return 0
    clone_pinned libxshmfence
    # Bionic has futex via syscall but no libc futex wrappers; the
    # --disable-futex switch falls back to the eventfd-based path,
    # which works on every Android kernel.
    build_autotools libxshmfence \
        --disable-futex
}

stage_libmd() {
    stage_should_run libmd || return 0
    # Provides SHA-1 for Xwayland's MIT-MAGIC-COOKIE generation.
    # Upstream is Hadrons; their tarball is the canonical release.
    # Tarball, not git — version and hash are pinned below, so bumping
    # the version means bumping the hash with it.
    local src="$SRC_ROOT/libmd"
    if [ ! -d "$src" ]; then
        fetch_libmd_tarball
        echo "==> extracting libmd-$LIBMD_VERSION"
        mkdir -p "$src"
        tar -xJf "$LIBMD_TARBALL" -C "$src" --strip-components=1
    fi
    build_autotools libmd
}

stage_xkbcomp() {
    stage_should_run xkbcomp || return 0
    # Xwayland still spawns xkbcomp at startup to compile the X server's
    # keymap (modern Xwayland can use libxkbcommon directly via patches,
    # but stock 24.1 can't). Small autotools build.
    clone_pinned xkbcomp
    build_autotools xkbcomp
}

stage_xkeyboard_config() {
    stage_should_run xkeyboard-config || return 0
    # Noarch data package — XKB rules / symbols / geometry text files
    # consumed by Xwayland at runtime. We bake the on-device path relative to
    # <appData> into Xwayland via -Dxkb_dir, so this stage stages those files
    # into $PREFIX/share/X11/xkb.
    clone_pinned xkeyboard-config
    build_meson xkeyboard-config \
        -Dxorg-rules-symlinks=false \
        -Dcompat-rules=false
    # The install creates `share/X11/xkb` as an *absolute* symlink to
    # `<host-prefix>/share/xkeyboard-config-2`, which is meaningless on
    # the device. Rewrite it relative so the packed APK asset stays
    # portable. Idempotent — re-runs leave the relative form in place.
    local link="$PREFIX/share/X11/xkb"
    if [ -L "$link" ]; then
        ( cd "$PREFIX/share/X11" && rm xkb && ln -s ../xkeyboard-config-2 xkb )
    fi
}

stage_xwayland() {
    stage_should_run xwayland || return 0
    clone_pinned xwayland
    # Xwayland-24.1 has a meson build at the xserver root. Disable
    # everything we don't need: GLAMOR/GL, DRI3 (needs libdrm/xshmfence),
    # XAUTH/XDM/secure-rpc/SELinux, IPv6, listen_tcp.
    build_meson xwayland \
        -Dxvfb=false \
        -Dglamor=false \
        -Dtawc=true \
        -Ddri3=false \
        -Ddrm=false \
        -Dglx=false \
        -Dxres=false \
        -Dxv=false \
        -Dxinerama=false \
        -Dxf86bigfont=false \
        -Dscreensaver=false \
        -Dxselinux=false \
        -Dxdmcp=false \
        -Dxdm-auth-1=false \
        -Dsecure-rpc=false \
        -Dipv6=false \
        -Dlisten_tcp=false \
        -Dlisten_local=true \
        -Dlisten_unix=true \
        -Dsystemd_notify=false \
        -Dinput_thread=false \
        -Dlibunwind=false \
        -Dxwayland_ei=false \
        -Dsha1=libmd \
        -Dxkb_default_rules=evdev \
        -Dxkb_dir="files/xwayland/share/X11/xkb" \
        -Dxkb_bin_dir="files/xwayland/bin" \
        -Dxkb_output_dir="$TAWC_TMP_PREFIX/xkb"
}

# Run stages in dep order. Each is independent — `--only=<name>` lets
# you re-run a single stage during iteration.
echo "=== bionic Xwayland build ==="
echo "    NDK:        $ANDROID_NDK_HOME"
echo "    target:     ${TRIPLE}${NDK_API}"
echo "    prefix:     $PREFIX"
echo "    cross-file: $CROSS_FILE"
echo

stage_xorg_macros
stage_xorgproto
stage_xtrans
stage_wayland_scanner
stage_wayland_protocols
stage_libxcvt
stage_pixman
stage_libffi
stage_wayland
stage_libxau
stage_xcb_proto
stage_libxcb
stage_libx11
stage_libxkbfile
stage_freetype
stage_font_util
stage_libfontenc
stage_libxfont2
stage_libdrm
stage_libxshmfence
stage_libmd
stage_xkeyboard_config
stage_xkbcomp
stage_xwayland

echo
echo "==> done. Built into $PREFIX"
ls "$PREFIX/lib" 2>/dev/null | head -20
