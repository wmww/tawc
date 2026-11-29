# Client-Side WSI: libhybris Wayland EGL Platform

Chroot apps reach the GPU through the stock libhybris Wayland EGL plugin.
Wayland apps set `HYBRIS_EGLPLATFORM=wayland`, libhybris's
`libEGL.so` at `/usr/lib/hybris` is loaded by name, and buffer sharing
goes over the `android_wlegl` Wayland protocol. We carry no custom
client-side EGL code — the only local changes are inside our libhybris
fork. GL shim libraries in `/usr/lib/hybris/gl-shims/` sit in front of
distro libraries to prevent incompatible code paths:
- `libGL.so`, `libGLESv2.so.2`: GLX stubs + GLES forwarding (see below)

## Chroot environment

Set by `RootfsEnv.kt` via a `/usr/bin/env -i KEY=VAL …` wrapper around
the in-rootfs `bash -lc` on every entry — no on-disk profile.d state:

```
WAYLAND_DISPLAY=/usr/share/tawc/wayland-0
XDG_RUNTIME_DIR=/tmp
LD_LIBRARY_PATH=/usr/lib/hybris/gl-shims:/usr/lib/hybris
HYBRIS_EGLPLATFORM=wayland
DISPLAY=:0
SDL_VIDEODRIVER=wayland,x11
GDK_GL=gles:always
```

`/usr/lib/hybris/gl-shims` holds the GL shim libraries — copied into
the rootfs at install time by `TawcInstaller` /
`LibhybrisInstallProvider` from the APK-extracted tree
(`<filesDir>/libhybris/gl-shims/`, generated host-side by
`scripts/build-libhybris.sh`).
`/usr/lib/hybris` is where libhybris's main `.so`s live (libEGL.so,
libGLESv2.so, libGLESv1_CM.so, libvulkan.so.1, plus eglplatform_*.so
and vulkanplatform_*.so plugins under `/usr/lib/hybris/libhybris/`) —
under tawcroot as an RO bind of the APK-extracted tree at
`<filesDir>/libhybris`, under proot/chroot as real files copied from
it. Either way the tree tracks the APK: the bind by construction, the
copies via `TawcInstaller`'s `tawcStamp` refresh on app start. See
`notes/installation.md`'s CONFIGURING stage and "Copy vs bind" for the
design call.

No `HYBRIS_*_DIR` env-var overrides are needed:
`scripts/build-libhybris.sh` runs `--prefix=/usr/lib/hybris
--libdir=/usr/lib/hybris`, so the `PKGLIBDIR` (in
`deps/libhybris/hybris/{egl,vulkan}/ws.c`) and `LINKER_PLUGIN_DIR`
(in `deps/libhybris/hybris/common/hooks.c`) macros baked into the
.so files at autotools build time already point at the right
on-device dirs. libtool also stamps `DT_RUNPATH=/usr/lib/hybris`
into every .so so DT_NEEDED resolution between libhybris's own libs
works without a search-path env var. `LD_LIBRARY_PATH` is still
needed for the by-name `dlopen("libEGL.so")` first-level lookup
(libhybris's libEGL isn't on the default loader search path and
we don't ship `--enable-glvnd`).

We deliberately build libhybris **without** `--enable-glvnd` (see
`scripts/build-libhybris.sh`): the glvnd path drags `libglvnd` in
as a hard runtime dep, which in turn drags `libGLX_mesa.so` — that
can't init without a DRI render node and breaks Firefox's startup
probes. So libhybris installs as plain `libEGL.so`, and putting
`/usr/lib/hybris` on `LD_LIBRARY_PATH` ahead of the system path picks
it up by name.

## Client flow

1. App calls `eglGetDisplay(wl_display)` → loads `/usr/lib/hybris/libEGL.so`
   (libhybris).
2. libhybris loads `libhybris/eglplatform_wayland.so`, binds the
   compositor's `android_wlegl` global, and creates a gralloc-backed
   `wl_egl_window` wrapper.
3. On each frame, libhybris calls `hybris_gralloc_allocate` (our AHB
   backend), renders via the vendor EGL driver, then ships the
   `native_handle_t` over `android_wlegl` (`create_handle` →
   `add_fd…` → `create_buffer`) and attaches the resulting `wl_buffer`.

Triple buffering, vsync-style frame throttling, damage forwarding,
resize, and swap-interval handling all come from upstream libhybris —
we don't reimplement any of it.

## Why GL shims still exist

Without the shims, when an app dlopens `libGL.so` / `libGLESv2.so` by
name, it picks up the distro's libglvnd dispatcher. libglvnd routes
`glX*` calls through `libGLX_mesa.so`, which can't init in this chroot
(no DRI render node). Two real-world consequences observed:

- **Firefox** (`/usr/lib/firefox/glxtest -w`) probes for EGL via
  `dlsym`s on `libGL.so` and never reaches our libhybris libEGL.so
  because Mesa GLX has already failed first; it ForceDisable's
  `Feature::HW_COMPOSITING` and falls back to software WebRender (all
  surfaces become magenta-tinted SHM).
- **GTK / libepoxy** dlsyms `glXGetCurrentContext` on libGLESv2 to
  detect context type, and `abort()`s if the symbol is found in a
  vendor that doesn't actually serve GLX.

The shims (`deps/libhybris-shims/libgl-shim.c`, `deps/libhybris-shims/libglesv2-shim.c`)
compile in `glx-stubs.c`, which exports common versioned `glX*`
entry points that fail softly, plus DT_NEEDED-link to a renamed copy
of libhybris's GLES (`libGLESv2_hybris.so`) so `dlsym(handle,
"glBindTexture")` still resolves through the dependency chain. Built
host-side by `scripts/build-libhybris.sh`; ship as part of the
APK's `libhybris/<abi>.tar` asset, extracted at runtime, and exposed
in the rootfs at `/usr/lib/hybris/gl-shims/` (real file copy via
`TawcInstaller`/`LibhybrisInstallProvider`).

If we ever switch back on `--enable-glvnd` in libhybris and arrange
for libglvnd to be present *without* Mesa (or with Mesa neutered),
the shims become unnecessary. Until then they're the lesser evil.

## libhybris fork: AHB gralloc backend

The fork adds a fourth gralloc backend (version=3) in
`hybris/gralloc/gralloc.c` that routes every call through the public
NDK `AHardwareBuffer_*` API from `libnativewindow.so`. It's preferred
over `GRALLOC_COMPAT`, `GRALLOC1`, and `GRALLOC0` because:

- **Handle layout matches the system mapper.** Allocating via
  `AHardwareBuffer_allocate` produces a `private_handle_t` the device's
  current gralloc mapper (gralloc4 on modern Android) understands, so
  the compositor's `AHardwareBuffer_createFromHandle` accepts it.
  Falling back to gralloc1 produces stale-layout handles that modern
  qdgralloc rejects with `ver(12/12) ints(8/23) fds(1/2)`.
- **Public NDK only.** No dependency on `libui_compat_layer.so`
  (Halium blob) or on matching vendor gralloc quirks per device.
- **No server-side libhybris required.** Compositor-side import uses
  `AHardwareBuffer_createFromHandle` from libnativewindow.so (public),
  not any libhybris code.

Implementation notes:
- Handle↔AHB map is a Mutex-protected linked list. `allocate` inserts,
  `retain` increments a shadow refcount and calls
  `AHardwareBuffer_acquire`, `release` decrements and only calls
  `AHardwareBuffer_release` when the shadow count hits zero.
  Remove-on-zero keeps the map bounded.
- `AHardwareBuffer_Desc.usage` is a u64; gralloc passes i32 usage.
  Lower 32 bits map 1:1 for the common CPU/GPU/COMPOSER bits
  (`USAGE_SW_READ_*`, `HW_TEXTURE`, `HW_RENDER`, `HW_COMPOSER`,
  `PROTECTED`), which covers every current libhybris caller.
- `AHardwareBuffer_format` values equal `HAL_PIXEL_FORMAT_*` for the
  formats clients actually use (RGBA_8888, RGBX_8888, RGB_888,
  RGB_565, RGBA_FP16, RGBA_1010102).
- `hybris_gralloc_import_buffer` returns `-ENOSYS` in AHB mode —
  `AHardwareBuffer_createFromHandle` needs `AHardwareBuffer_Desc`
  (width, height, format, usage, stride) that the `import_buffer`
  signature doesn't carry. Only the server-side-buffer-allocation
  code path in `wayland_window_common.cpp` calls it; we build with
  `--disable-wayland_serverside_buffers` so that path isn't exercised.
- Framebuffer usage (`hybris_gralloc_fbdev_*`) still routes through
  GRALLOC0 because AHB has no framebuffer-device operations. The AHB
  backend refuses to init when `framebuffer=1`.

See `libhybris/TAWC_FORK.md` for the full patch lineage.

## Compositor-side: `android_wlegl` server

`compositor/src/wlegl.rs` implements the server side of
`android_wlegl` (version 2, client-side allocation only — we reject
`get_server_buffer_handle` with BAD_VALUE).

Flow:
1. `android_wlegl.create_handle(id, num_fds, ints[])` — store fds
   count + ints array as user-data on the new `android_wlegl_handle`
   resource.
2. `android_wlegl_handle.add_fd(fd)` — accumulate `OwnedFd`s.
3. `android_wlegl.create_buffer(id, w, h, stride, format, usage,
   handle)` — pass accumulated (fds, ints, w, h, stride, format,
   usage) to the C helper, which calls
   `AHardwareBuffer_createFromHandle(REGISTER)`. On success
   `mem::forget` the `OwnedFd`s (REGISTER takes ownership), stash the
   `*mut AHardwareBuffer` in `WleglBufferData`, wrap it in Smithay
   `ExternalBufferData`, and attach that as user-data on the new
   `wl_buffer`.

The C helper (`compositor/native/wlegl_import.c`) is ~50 lines:
it builds a `native_handle_t` in-line, runs `createFromHandle(REGISTER)`,
and returns the AHB. On `WleglBufferData::drop` we call
`tawc_wlegl_buffer_release` → `AHardwareBuffer_release`, which closes
the fds and frees the backing gralloc buffer.

Texture import is lazy and goes through Smithay's renderer import path while
Smithay builds `WaylandSurfaceRenderElement`s for mapped desktop windows.
Smithay recognizes TAWC's external buffer, calls
`WleglBufferData::import_gles`, and TAWC runs
`AhbTextureImporter::import_ahb` (`eglGetNativeClientBufferANDROID` →
`eglCreateImageKHR(EGL_NATIVE_BUFFER_ANDROID)` →
`glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES)`). The texture
is cached on `WleglBufferData` so re-attaches reuse it, and Smithay's
renderer state also gets the dimensions/viewport data needed by
desktop hit testing.

## `wl_buffer.release` for libhybris's pool

libhybris's wayland-egl plugin allocates a fixed pool of `wl_buffer`s
(`setBufferCount(3)` in `WaylandNativeWindow`'s ctor,
`hybris/platforms/wayland/wayland_window_common.cpp:196`) and blocks
in `dequeueBuffer` only when all three are outstanding and none has
been released. With three slots plus the per-swap frame callback
pacing the client, one release per commit is enough to keep the pool
from draining.

We therefore rely on Smithay's standard behaviour:
`SurfaceAttributes::merge_into` sends `wl_buffer.release` for the
previous buffer whenever a new one is attached on the next commit
(see `compositor/deps/smithay/src/wayland/compositor/handlers.rs:125`). Our own code
does not emit `wl_buffer.release` anywhere.

This has a correctness benefit as well: because we hold
`current_buffer` until the replacing commit, the AHB backing the
currently-displayed texture is never concurrently rewritten by the
client — the client only learns it's free at the moment we swap to a
different buffer. Releasing earlier (after the first render that
consumed the buffer) used to cause intermittent flicker when any
other surface triggered a re-render before the client's next commit:
the already-released AHB could be mid-write on the client side while
we sampled it again. See the git history around "Remove early-release
flicker race for wlegl buffers" for the prior scheme.

## `EGL_BUFFER_AGE_EXT` and partial-present clients

Upstream libhybris hardcoded `NATIVE_WINDOW_BUFFER_AGE` to `2` (in
`hybris/platforms/common/nativewindowbase.cpp`). The vendor EGL driver
reports that same value via `eglQuerySurface(EGL_BUFFER_AGE_EXT)`, so
clients believe the just-dequeued pool slot holds exactly what was on
screen 2 frames ago. With libhybris's 3-slot pool and a partial-present
client — Firefox/WebRender on Adreno is the one we hit — damage gets
layered on top of whatever *actually* lived in that slot, not on top
of the 2-frames-ago state, and you get a visible A-B-A alternation as
the slot rotation disagrees with the reported age. Fork patches this to
return `0` ("content undefined, redraw everything"), which disables
partial-present at a small cost in client work but is always correct.
See `libhybris/TAWC_FORK.md`. Accurate per-slot ages would recover
partial-present but we don't track them yet.

## What this replaces

Prior to migration we carried:
- A custom `libEGL.so` wrapper (`client/tawc-wsi/tawc-egl.c`,
  ~1500 lines) that wrapped `AHardwareBuffer_allocate` into an EGL
  surface backed by FBO-to-AHB textures.
- A custom `tawc_buffer_v1` Wayland protocol + Unix-socket
  side-channel carrying AHBs via
  `AHardwareBuffer_sendHandleToUnixSocket`.

Both are gone. The tiny GL shims (libgl-shim, libglesv2-shim) are
all that's left (`deps/libhybris-shims/libgl-shim.c`, `deps/libhybris-shims/libglesv2-shim.c`,
built as part of `scripts/build-libhybris.sh`).
