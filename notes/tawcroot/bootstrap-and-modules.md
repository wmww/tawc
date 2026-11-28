# tawcroot — bootstrap, entry & module layout

## Bootstrap & entry

`TawcrootMethod` (`app/.../install/TawcrootMethod.kt`, `rootfsArgv`)
spawns, roughly:

```sh
<nativeLibraryDir>/libtawcroot.so -s -r <appData>/distros/<id>/rootfs \
    -b /dev:/dev -b /proc:/proc -b /sys:/sys \
    -b /apex:/apex:ro -b /vendor:/vendor:ro -b /system:/system:ro … \
    [-b <filesDir>/<asset>:/usr/lib/hybris:ro …] \
    -b <appData>/share:/usr/share/tawc [ando, X11, external binds] \
    -- /usr/bin/env -i K=V… /bin/bash -l[c <command>]
```

- The libhybris system dirs (`/apex`, `/vendor`, `/system`,
  `/system_ext`) are filtered to those that exist on the device and
  bound `:ro`; the app's GPU asset dirs are RO binds rather than copies
  (notes/installation.md "Copy vs bind"). Nothing is mounted: binds are
  bind-table entries (path-translation.md §"Translation rules").
- Android's `/linkerconfig` is not bound; the one file libhybris wants
  from it is copied into the rootfs per spawn (notes/installation.md
  "The bionic linker config").
- There is no cwd flag: the host process starts in `<rootfs>/root` (or
  `<rootfs>/tmp`), which tawcroot reverse-translates to `/root`.
  `env -i` gives the guest exactly `RootfsEnv`'s environment.
- `-s` makes tawcroot `setsid()` itself, upholding the one-session-per-
  invocation invariant (notes/rootfs-sessions.md) without toybox
  `setsid`, which forks and exits on Android 11/12.

What tawcroot does with that argv is architecture.md §"Process layout".

## `/dev/shm` emulation

`/dev/shm` is emulated in-handler via `memfd_create` — no host
directory bound, no flash-write cost. Path-bearing syscalls under
`/dev/shm/<name>` are intercepted by the SIGSYS handler and routed
to a small (name → memfd) table in `src/shm.c`:

- `openat(O_CREAT)` creates a `memfd_create(name, MFD_ALLOW_SEALING)`,
  stores an internal **non-CLOEXEC** dup at the high reserved-fd
  range, and hands a fresh dup to the guest. `O_EXCL` and `O_TRUNC`
  honored.
- `openat` on an existing name re-opens the internal fd via
  `/proc/self/fd/<n>` (own description + access mode); see below for
  Android, where that is denied for memfds.
- `unlinkat` drops the name; the segment lives on as long as any
  fd is open (POSIX shm semantics, kernel refcount).
- `fstatat`/`statx`/`faccessat` synthesize sensible answers for both
  `/dev/shm` (synthetic dir) and `/dev/shm/<name>` (regular file
  with `fstat`-derived size, owner uid 0).

Cross-process visibility for fork+execve patterns (Mozilla parent →
content IPC) is preserved via two mechanisms:

1. The internal memfds are non-CLOEXEC, so they survive the
   handler-driven `execveat` re-exec verbatim — same fd numbers,
   same kernel objects.
2. `exec_state` ferries the (name, fd_int) pairs through the memfd
   handed across re-exec; `--exec-child`'s loader calls
   `tawcroot_shm_register` to rebuild the (name → fd) map without
   re-creating any kernel-side memfd.

Mozilla's IPC SHM is not contended in practice (a tiny spinlock
guards the table; held only across the create/unlink syscalls).
`mmap`/`ftruncate`/`mremap`/etc. operate on the returned fd as
real kernel operations — no further handler involvement.

**Narrower-mode reopens on Android.** SELinux denies `open` on the
app's own memfds, and an fd's access mode is fixed at `open()`, so a
memfd can only ever yield one (RDWR) description. Chromium (create
`O_RDWR|O_EXCL`, reopen `O_RDONLY`, unlink) and Firefox (read-only
`/proc/self/fd/<memfd>` reopen, see [../firefox.md](../firefox.md))
`CHECK` that the second fd really is read-only. On such a denied
`O_RDONLY`/`O_WRONLY` reopen, if the memfd is still private — for
`/dev/shm`: created by this pid and its creation fd still names it; in
all cases no other fd in `/proc/self/fd` and no mapping in
`/proc/self/maps` — the contents move to an unnamed `O_TMPFILE` in the
link store's `tmp/` (rootfs dir only when no store is configured:
`O_TMPFILE` needs owner write on the dir, and Arch ships `/` as 0555,
which broke every Firefox tab there), `dup3`ed over the guest fd (and the table's internal fd),
keeping fd numbers, CLOEXEC, status flags and offset. `/proc/self/fd`
reopens of that file are allowed, so this and every later open gets a
real description. Otherwise it falls back to `F_DUPFD` (writable fd).
Segments are empty at trigger time in both browsers, so only the
rarely-written read-only-shared regions become file-backed; ordinary
IPC memory stays on memfds. Unnamed means nothing to unlink or sweep
after a crash. A child forked between create and reopen keeps the old
memfd (accepted; neither browser does that).

Migrated files are tagged by mode `01600 | seals` with nlink 0, and
the `fcntl` handler emulates `F_ADD_SEALS`/`F_GET_SEALS` for them from
those bits (recognisable from the fd alone, so it works in a sandboxed
child that got the fd over SCM_RIGHTS). Seals are advisory: nothing
enforces them.

Names are per process tree, not system-wide: only descendants forked
or exec'd after the `shm_open` see them
([issue](../../issues/tawcroot-dev-shm-not-shared.md)).

Known low-value fidelity gaps vs. real `/dev/shm`:

- `mode` is ignored (`(void)mode` in shm_open) and stat always
  synthesizes 0600 regardless of the creator's mode or later
  `fchmod`. Fine under fake-root.
- Handler inconsistency around the `/dev/shm` directory itself:
  `stat`/`statx`/`access` fake it as existing, but `openat`/`chdir`
  of it return ENOENT, and `truncate`/`utimensat`/`renameat*`/
  `statfs` of `/dev/shm/<name>` aren't intercepted at all. A
  configure-style probe sees a directory that stats but can't be
  opened.

## Module layout

Flat, by subsystem. Headers in `include/` pair with `src/` by name
unless noted.

- **Entry and bootstrap:** `main.c` (CLI, entry dispatch),
  `supervisor` (shared per-process init, and `tawcroot_rootfs_init`, the
  top-level bootstrap the testhost rootfs smoke also runs),
  `tawcroot.h` (entry contract), `arch/<arch>_stub.S` (`_start` and the raw
  syscall stub).
- **Trap core:** `filter` + `filter_build` (seccomp program), `handler`
  (SIGSYS entry, ucontext glue), `dispatch` (syscall → handler table,
  trap predicates), `arch.h` + `include/arch/<arch>.h` (register
  access), `sysnr.h`, `raw_sys.h` (`tawc_<syscall>` wrappers),
  `errno_neg.h`, `tawc_uapi.h` (kernel ABI constants), `usercopy`
  (EFAULT-safe guest copies), `stack_budget.h`, `seqlock` (u32
  seqlock with fork repair).
- **Freestanding support:** `io` (`tawc_io_*` to stderr; declares the
  `strings.c` helpers), `strings.c`, `tawc_string.h` (memcpy & co.,
  freestanding or hosted).
- **Path layer:** `path` (view state, binds, `tawcroot_path_translate`,
  reverse translation, magic-link policy), `path_walk` (fold, bind
  routing, symlink walk, memo), `path_scratch` (handler-safe PATH_MAX
  pool), `rescue` (DAC override), `chroot`, `proc_shadow` (`/proc`
  shadows, maps rewriter), `dirent_filter` (getdents filters, pure).
- **Handlers:** `syscalls_fs` (open, access, cwd, mkdir, …) with
  `syscalls_stat.c`, `syscalls_link.c`, `syscalls_xattr.c`,
  `syscalls_legacy_x86.c` sharing `syscalls_fs_internal.h`;
  `syscalls_fd.c` (implements `fdtab.h`) with `syscalls_ioctl.c`
  (its trapped-cmd table in `ioctl_cmds.h`);
  `syscalls_control` (signals, seccomp, prctl, misc); `syscalls_socket`
  + `rtnl_emu` (AF_UNIX translation, netlink stubs); `identity` (fake
  root); `signal_shadow` + `sigalt` (SIGSYS and altstack
  virtualization); `shm` (`/dev/shm`); `linkstore` (link-emulation.md).
- **Exec and loader:** `exec_handler` (guest execve: probe, state,
  re-exec), `exec_state` (state format), `loader_exec` (`--exec-child`:
  load and jump), `loader_elf`, `loader_map`, `loader_stack`,
  `loader_jump.h` + `arch/<arch>_loader_jump.S`, `proctitle` (cmdline
  rewrite).
- **`tests/`:** `unit/`, `hosted/`, `handler/` (+ `androidfilter/wrap.c`),
  `integration/` (+ `programs/` fixtures), and `testhost/{include,src}`
  for `tawcroot-testhost` (`testhost_main.c`, `smoke.c`, `child.c`,
  `rootfs_smoke.c`); see testing.md.
- Also in `tawcroot/`: `Makefile`, `build.sh`, `test.sh`
  (build-and-install.md, testing.md), `perf/` (micro-benchmarks),
  `ando/` (the exec-broker guest client, notes/ando.md).

`tawcroot/` has no paths outside itself except `build.sh`'s jniLibs
staging and `test.sh --device`'s use of `scripts/lib/select-device.sh`
and `scripts/lib/tawc-scratch.sh`.
