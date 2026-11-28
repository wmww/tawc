# tawcroot — build & installer integration

## Build integration

One build description, `tawcroot/Makefile`, parameterised by
`ABI=host|x86_64|aarch64`; outputs land in `build/tawcroot-$(ABI)/`.
`tawcroot/build.sh` is the driver: arg parsing, NDK discovery,
`dep_ensure cleat` when tests are built, `make`, and staging the
production binary into `app/src/main/jniLibs/<abi>/libtawcroot.so`.
Gradle's `buildTawcroot<Abi>` runs `build.sh --abi=<abi>` with
`EXTRA_CFLAGS` cleared.

- **Production `tawcroot`**: static, non-PIE, freestanding
  (`-static -nostdlib -nostartfiles -ffreestanding`,
  `-fno-stack-protector`), so no bionic linker runs before our
  `_start` and the seccomp filter can allowlist a fixed stub address
  (sigsys-handler.md "Why non-PIE"). Fixed `--image-base` per ABI:
  0x2000000000 (aarch64), 0x40000000 (x86_64), 0x10000000 (host).
  Android builds are NDK clang, stripped, ~120–130 KB, and checked
  post-link (ET_EXEC, no PT_INTERP, entry just above the base).
- **`tawcroot-testhost`**: prod sources + `tests/testhost/src/`,
  `-DTAWCROOT_TESTHOST`. Never packaged.
- **`tests`**: cleat runner (cleat + STC + the whole prod tree with
  the raw-syscall stub replaced by `tests/hosted/raw_syscall_host.c`
  + every `tests/{unit,hosted,handler,integration}/*.c`). Hosted
  libc: glibc on host (ASan+UBSan), bionic on Android. Paths it execs
  are baked in with `-D`: `build/tawcroot-host/…` on host,
  `/data/local/tmp/tawc-dev/…` on Android (`RUN_DIR`).
- **Fixtures** (`programs/`): `tests/integration/programs/<name>_<arch>.S`
  is a static fixture, `<name>.c` a dynamic one, plus the androidfilter
  `wrap`. The set is derived from the files; each gets a
  `-DTAWCROOT_<NAME>_BIN` for `tests`.
- Host `tawcroot`/`tawcroot-testhost` get trap-mode UBSan;
  `make UBSAN=` (used by `perf/run-perf.sh`) builds them clean.

Incremental: `-MMD -MP` header deps, plus a stamp per object class in
`build/tawcroot-$(ABI)/.obj/*.stamp` holding its compiler + flags (and
for links, the object list), so `EXTRA_CFLAGS`, NDK, ABI, path or
source-set changes rebuild what they affect. Source lists are
wildcards, except that the prod link order is pinned (`PROD_ORDER`):
it determines the shipped bytes, which F-Droid reproduces.

`build.sh` stages into jniLibs only for a plain prod build: not with
`--testhost`/`--tests` (test builds) and not with `EXTRA_CFLAGS` set.

## Installer integration

A new `TawcrootMethod.kt` next to `ProotMethod.kt`. Same shape:

- Build the argv (bind table + chroot exec) in `startInside`.
- Apply the same bootstrap-cache + tar-extract pipeline as
  `ProotMethod`.
- No `/dev/shm` host bind — the SIGSYS handler emulates POSIX shm
  via `memfd_create` (`src/shm.c`). See §"Bootstrap & entry".
- Run `TawcInstaller.installInto` to copy the glvnd vendor JSON and
  the other coexist files in. (The libhybris tree itself is an RO bind
  at `/usr/lib/hybris/` — notes/installation.md "Copy vs bind"; when
  this was written it was a copy like everything else.)

The Kotlin `InstallationMethod` enum already has an `extra` slot
(`metadata.json`); we add `TAWCROOT` as a value and the radio in
`InstallActivity` defaults to it on rootless devices once we're
confident.

`scripts/rootfs-run.sh` reads `metadata.json` to decide between
chroot/proot/tawcroot (today it's just chroot/proot). One more
case in the `case method` switch.

