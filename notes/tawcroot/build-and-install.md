# tawcroot — build & installer integration

## Build integration

One build description, `tawcroot/Makefile`, parameterised by
`ABI=host|x86_64|aarch64`; outputs land in `build/tawcroot-$(ABI)/`.
`tawcroot/build.sh` is the driver: arg parsing, NDK discovery,
`dep_ensure cleat` when tests are built, `make`, and staging the
production binary into `app/src/main/jniLibs/<abi>/libtawcroot.so`.
Gradle's `buildTawcroot<Abi>` (a `preBuild` dependency) runs
`build.sh --abi=<abi>` with `EXTRA_CFLAGS` cleared.

- **Production `tawcroot`**: static, non-PIE, freestanding
  (`-static -nostdlib -nostartfiles -ffreestanding`,
  `-fno-stack-protector`), so no bionic linker runs before our
  `_start` and the seccomp filter can allowlist a fixed stub address
  (sigsys-handler.md "Why non-PIE"). Fixed `--image-base` per ABI:
  0x2000000000 (aarch64), 0x40000000 (x86_64), 0x10000000 (host).
  Android builds are NDK clang and stripped; every link is checked
  (ET_EXEC, no PT_INTERP, entry just above the base).
- **`tawcroot-testhost`**: prod sources + `tests/testhost/src/`,
  `-DTAWCROOT_TESTHOST`. Never packaged.
- **`tests`**: cleat runner (cleat + STC + the whole prod tree with
  the raw-syscall stub replaced by `tests/hosted/raw_syscall_host.c`
  + every `tests/{unit,hosted,handler,integration}/*.c`). Hosted
  libc: glibc on host (ASan+UBSan), bionic on Android. Paths it execs
  are baked in with `-D`: `build/tawcroot-host/…` on host,
  `/data/local/tmp/tawc-dev/…` on Android (`RUN_DIR`).
- **Fixtures** (`programs/`): from `tests/integration/programs/`,
  `static_<name>.c` is freestanding C, `<name>_<arch>.S` hand asm, any
  other `<name>.c` dynamic; plus the androidfilter `wrap`. The set is
  derived from the files; each gets a `-DTAWCROOT_<NAME>_BIN` for
  `tests` (testing.md §"integration").
- Host `tawcroot`/`tawcroot-testhost` get trap-mode UBSan;
  `make UBSAN=` (used by `perf/run-perf.sh`) builds them clean.

Incremental: `-MMD -MP` header deps, plus a stamp per object class in
`build/tawcroot-$(ABI)/.obj/*.stamp` holding its compiler + flags (and
for links, the object list), so `EXTRA_CFLAGS`, NDK, ABI, path or
source-set changes rebuild what they affect. Source lists are sorted
wildcards, so the prod link order (and with it the shipped bytes,
which F-Droid reproduces) depends only on the file names.

`build.sh` stages into jniLibs only for a plain prod build: not with
`--testhost`/`--tests` (test builds) and not with `EXTRA_CFLAGS` set.
It passes `OUT` and `EXTRA_CFLAGS` on the make command line and drops
variable assignments from an inherited `MAKEFLAGS` (keeping `-j` and
the jobserver), so an `OUT` in the environment (AOSP's `envsetup.sh`
exports one) or `MAKEFLAGS='EXTRA_CFLAGS=…'` can't stage a stale or
differently flagged binary.

## Installer integration

`TawcrootMethod.kt` (`me.phie.tawc.install`) is the install method:
rootless, app-uid-owned rootfs, the shared bootstrap/tar-extract
pipeline, argv built per spawn (bootstrap-and-modules.md §"Bootstrap &
entry"). It needs none of proot's workarounds: no loader stub, no
`/dev/shm` bind (`src/shm.c`), no `--link2symlink` (link-emulation.md),
no `MOZ_DISABLE_*_SANDBOX` (guest seccomp installs are fake-accepted).
It is the default and the only method in release builds
(notes/installation.md "Install methods"). Host-side commands reach it
through the exec broker (`scripts/rootfs-run.sh`, notes/exec-broker.md).
