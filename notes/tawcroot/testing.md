# tawcroot — testing strategy

Tests run on the host; `tawcroot/test.sh` (~20 s) runs everything and
`tawcroot/test.sh --device` runs the same binary on a phone or emulator.
A change lands with its tests.

## Binaries

- **`tawcroot`** — production. Its argv surface is
  `-r ROOTFS [-b SRC:DST[:ro]]... -- CMD...` and `--exec-child <fd>`
  (the execve handler's re-exec target). No test hooks.
- **`tawcroot-testhost`** — the same sources plus `tests/testhost/src/`,
  built with `-DTAWCROOT_TESTHOST`: same `_start`, stub, filter and
  handler, but argv goes to `tawcroot_testhost_main` (foundation smoke,
  `-r` rootfs smoke) or the testhost-only `--exec-via-handler` in
  `main.c` (the guest-exec path without a trap). Never packaged.
- **`tests`** — the cleat runner: `tests/{unit,hosted,handler,integration}/*.c`
  plus the whole production tree, linked against cleat/STC and libc, with
  `tests/hosted/raw_syscall_host.c` standing in for the asm stub. The
  only place cleat/STC are linked; `src/` and `tests/testhost/` stay
  freestanding. Built with ASan+UBSan on the host (`TESTS_SAN` in
  `tawcroot/Makefile`); the host `tawcroot`/`tawcroot-testhost` get
  trap-mode UBSan.

`test.sh` builds through `tawcroot/build.sh`, holds a per-checkout lock,
and wipes the per-checkout scratch dir `/tmp/tawcroot-test-<hash>`
(`TAWCROOT_TEST_TMPDIR`) around the run, so worktrees can test in
parallel. Filters are full-match regexes on `module`, `name` or
`module::name`, OR-combined. `--device` pushes everything to
`$TAWC_SCRATCH` (scratch `tt-rootless/`), runs as the shell uid (`su
shell` under a rooted adbd), serialises per device and reads the exit
code from an `__exit=` sentinel.

## Layers

| layer | where | what it is for |
|---|---|---|
| unit | `tests/unit/` | pure helpers: strings, path classify, BPF generation, loader ELF/map/stack, dirent filter, identity rules, shadows |
| hosted | `tests/hosted/` | handler logic: real handlers in-process under ASan, real tmpdir rootfs, fd-leak check, fault injection |
| handler | `tests/handler/` | the real trap path in `tawcroot-testhost`: SIGSYS delivery, filter install, stub IP allowlist, filter stacking |
| integration | `tests/integration/` | the production binary, manual loader, `--exec-child` and fork/exec families against guest fixtures |
| prodenv | `tests/integration/tests/tawcroot_prodenv.rs` (Rust) | production `libtawcroot.so` as `untrusted_app` under the real zygote filter and SELinux |

**Placement rule.** Handler logic goes to hosted. A check earns a place
in the testhost smoke only if it needs the real trap (ucontext masks,
real unmapped guest pointers, threads, filter stacking) or it is the one
sweep row that drives a handler family's own host syscalls under the
Android-shape filters. Device behaviour a guest can observe goes to
prodenv. Don't duplicate across layers without saying why.

### hosted

`hosted.{h,c}`: `th_setup` builds a tmpdir rootfs (`etc/probe`,
`usr/lib/probe.so`, `lib -> usr/lib`, `run/`, `tmp/`), reserves it as
the root view and runs the supervisor-init steps a handler needs
(usercopy probe, memo, dispatch table; no filter or handler).
`th_add_bind{,_ro}` adds binds, `th_sys(nr, ...)` calls the dispatch
entry exactly as the SIGSYS handler would (through the DAC-rescue
wrapper), and `th_teardown` resets globals, deletes the tree and fails
on any fd leak. "Guest memory" is test buffers: usercopy targets the
current task. `tawcroot_test_raw_hook` (raw_syscall_host.h) sees every
raw syscall the code under test issues and can fake its result — the
way to test EPERM/EACCES paths deterministically (see `fail_raw` in
`test_fs_extra.c`). Do not `th_sys` the sigmask handlers: they read the
ucontext.

### handler

`steps.{c,h}` fork the testhost once per module, parse its stderr
`[ok ]` / `[FAIL]` / `[skip]` lines and register one cleat test each
(a skip passes as `SKIP <label>`; cleat has no skip state). A crash or
non-zero exit adds a `testhost_exit_status` failure.

- `test_foundation_smoke.c` — trap contract (stub IP allowed, inline
  syscall trapped), raw-syscall sweep, state-fd handoff across a
  `--exec-child` re-exec.
- `test_rootfs_smoke.c` — builds a fake rootfs per variant and runs
  `tests/testhost/src/rootfs_smoke.c`, which calls the production
  `tawcroot_supervisor_init` and filter install, then forks once per
  case (identity, open, stat, cwd, write, legacy, ioctl, fds, shm,
  seccomp, sigsys, threads, proc, chroot) so cases cannot leak state.
  Steps are named `<case>: <label>`. Variants:
  - `rootfs_syscalls_smoke`: tawcroot's filter alone.
  - `androidfilter`: under `androidfilter/wrap.c`, which RET_TRAPs
    openat2/faccessat2/clone3/close_range (and the lp64 legacy NRs on
    x86_64) and EACCESes the termios2 ioctls, with no SIGSYS handler —
    any such syscall tawcroot issues itself kills the run.
  - `androidfilter_nostatx`: the same plus statx ENOSYS (pre-4.11
    kernel); every stat rides the fallback.

Keep step labels stable (no runtime values; the rv is printed on
failure).

### integration

Each test builds a rootfs with `rh_build_rootfs` (copies fixtures into
`bin/`) and runs `tawcroot` with `rh_run` (`rootfs_helpers.h`). Guest
fixtures live in `tests/integration/programs/` and are built by the
Makefile into `build/tawcroot-<abi>/programs/` (the runner gets each as
`TAWCROOT_<NAME>_BIN`):

- `static_<name>.c` — freestanding C on `programs/fixture.h` (raw
  `sys()`, `_start`, `fx_fork`/`fx_wait`/`fx_exit_errno`); one source
  for both arches. The default for new static fixtures.
- `static_<name>_<arch>.S` — hand asm, kept where the instruction or
  stack shape is the point (signal frames on sigaltstacks, tiny clone
  stacks, unmapped stack, vfork) or for prodenv-only fixtures.
- `<name>.c` otherwise — dynamic, against the toolchain libc.

Exit codes are each fixture's contract (comment at the top); keep them
clear of the loader's 60..89. `test_prod_no_statx`, `test_exec_limits`
and `test_prod_root_slash` run host binaries under `-r /` and are
host-only.

Two suites compare against native Linux case by case (each case runs
natively on the host, and under tawcroot everywhere; both must exit
42): `test_signal_waits` (blocking calls vs signals: masked waits,
locks, accept, FIFO opens, connect/send, legacy waits, termios2, fork
from a handler; sigsys-handler.md §"Blocking calls") and
`test_sysv_msg` (SysV message queues through the IPC broker, which
also checks the broker exits after each case). Cases needing a FIFO or
a pathname socket skip on device test runs, whose shell domain may not
create them. The unit test `test_blocking_audit` reads `src/` (host
only).

### prodenv

Runs production `libtawcroot.so` through the exec broker's ARGV form
(app uid, `untrusted_app`, the zygote filter), part of
`scripts/run-integration-tests.sh` (filter `tawcroot_prodenv::`). The
rootfs is staged into `<app data dir>/cache/tawcroot-prodtest/`; guests
are the NDK fixtures above. It is the ground truth the synthesized
`wrap.c` filter approximates, and the only standing coverage of the
production SELinux domain (hardlink denial, AF_UNIX bind in app data,
dropped-identity EPERM).

## Host vs device coverage

- Host only: sanitizers, the gcc build, `-r /` host-binary diffs, FIFO
  mknod and filesystem AF_UNIX bind (shell SELinux denies them on
  `shell_data_file`; those tests skip), DAC rescue when not root.
- Device only: clang/bionic builds, real Android kernels (no openat2 on
  5.4, statx gaps), the shell SELinux domain (`link(2)` denied, so linkat
  takes the link-store path), and all aarch64 coverage — host runs are
  x86_64, so aarch64 stubs and fixtures only run on the phone.

## Device-environment sensitivities

- **Real root.** Under uid 0 (running `tests` by hand on a rooted
  emulator) a virtual identity drop cannot produce real EPERM/EACCES and
  DAC never refuses: those checks skip on `geteuid() == 0`.
  `dac_not_owned_route_is_not_rescued` needs a dir the test uid does not
  own where `mkdir` is EACCES (Android's `/` is EROFS).
- **Unrooted shell.** `link(2)` is denied, so the smoke's linkat steps
  exercise the link store, and O_TMPFILE publish via the magic link gets
  the emulation's EXDEV, not the kernel's ENOENT. Smoke cases clean up
  their own `/run` names; with a case per fork no cleanup bug can cascade
  into later cases.

## Parallel agents / worktrees

What has worked for several agents editing tawcroot at once:

- `git worktree add <dir> -b <branch> <base>`, with `<dir>` outside the
  repo. `deps/` checkouts are gitignored, so a fresh worktree has none:
  `ln -s <main checkout>/deps/cleat <worktree>/deps/cleat` avoids a
  network clone and satisfies `dep_ensure`'s pin check.
- `tawcroot/test.sh` is safe to run concurrently across worktrees (except
  the native shm tests: issues/dev/tawcroot-native-shm-tests-collide.md): the
  build dir is per checkout, the scratch dir is
  `/tmp/tawcroot-test-<hash of checkout path>`, and a per-checkout lock
  serialises runs within one. `--device` runs serialise per device
  serial (`/tmp/tawcroot-device-test-<serial>.lock`), since
  `$TAWC_SCRATCH` is one dir per device.
- A clean host build plus the full suite takes ~10–25 s, so per-worktree
  builds are cheap. Don't duplicate the app/Gradle build per worktree.
- `.tawctarget` is untracked, so a worktree has none and device scripts
  refuse to pick a target: pass `TAWC_TARGET=emulator` (or `physical`).
- Test builds (`--testhost`/`--tests`, as `test.sh --device` does) and
  `EXTRA_CFLAGS` builds don't stage into `app/src/main/jniLibs`, so they
  can't clobber the APK binary.
- Merge conflicts concentrate in these notes; keep edits small and
  rebase often.

