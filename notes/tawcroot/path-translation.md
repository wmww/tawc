# tawcroot — path translation

How a guest path becomes a host syscall, and the trapped syscall surface
around it. Code: `src/path_walk.c` (the walk), `src/path.c` (view,
reverse translation, `/proc` magic-link policy), `src/syscalls_fs*.c`
and friends (handlers). Not a security boundary (overview.md §"What it
explicitly is not"): the goal is that ordinary programs never reach host
content by accident, with kernel-shaped errors.

## Path translation

A trapped path syscall is *emulated*, not forwarded with a rewritten
argument: the handler copies the path out of guest memory (EFAULT-safe,
`usercopy.h`), translates it to a `(base_fd, suffix)` route, issues the
`*at` form of the syscall against that route through the raw stub, and
returns the result. The guest never sees the translated path, and a
guest thread rewriting its buffer mid-call can't change what we resolve.

The "current root view" is process-global (`include/path.h`): the
rootfs O_PATH fd and its kernel-canonical host path, a read-only bit,
the bind table (up to 32 `-b src:dst[:ro]`, each a reserved O_PATH src
fd plus folded dst and canonical src), and the well-known-symlink memo.
`chroot(2)` swaps it (§"chroot emulation"). All internal fds are
reserved (`include/fdtab.h`) so the guest can't close or reuse them.

### Translation rules

**Reduce to a guest-absolute path** (`tawcroot_fs_translate_local`,
`syscalls_fs.c`; `tawcroot_path_walk`):

- Absolute: as is (the kernel ignores dirfd for absolute paths, even an
  invalid one).
- Relative to `AT_FDCWD`: raw `getcwd`, reverse-translated
  (§"`getcwd` reverse translation"), joined. The kernel cwd is the only
  cwd state; an out-of-view cwd makes relative paths `-ENOENT`.
- Relative to a real dirfd: the dirfd's `/proc/self/fd` link is
  reverse-translated and joined, then fully translated like an absolute
  path. That is what clamps `..` at the view root and keeps in-view
  absolute symlinks off the host (gpg's `openat(homedir_fd, ...)`,
  systemd's `path_is_root_at`). A reserved dirfd is `-EBADF`. Only a
  dirfd outside the view or a non-path fd passes through to the kernel
  as `(dirfd, path)` — there is nothing in the view to escape into —
  and any other lift failure on an in-view dirfd fails closed. The lift
  follows the dirfd's *current* path, so a renamed-away dirfd diverges
  from inode resolution (same trade as proot).
- A dirfd too deep for `/proc` to name (host path ≥ 4095 bytes; fts
  walkers such as `rm -rf`, `find`, `cp -r` past PATH_MAX): its view
  owner comes from the nearest ancestor `/proc` can name, probed with
  `../` × 1, 2, 4, … (`tawcroot_fd_deep_owner`), and is trusted only
  when that ancestor is longer than every view prefix plus a bind dst,
  so nothing of the view starts at or below it. The path then passes
  to the kernel off the dirfd if it climbs no higher than that ancestor
  and has no symlink component the kernel would follow (one readlinkat
  per such component; racy against a guest swapping a link in). Write
  intents into an RO owner are `-EROFS`; anything else is
  `-ENAMETOOLONG` (`hosted_deep_dirfd_relative_ops`).
- An empty path is `-ENOENT`; `AT_EMPTY_PATH` callers are handled by
  the handler before translation (one-byte peek, so glibc's
  `fstatat(fd, "", AT_EMPTY_PATH)` with a non-NULL `""` stats the fd,
  not the cwd).

**The walk** (`tawcroot_path_walk`): normalize (`.`, slash runs and
leading `..` dropped) → rootfs symlink walk, with bind routing up front
and after every rewrite → the read-only check (§"Read-only binds").

- **Binds route first** by longest dst at a component boundary
  (`system` never takes `system_ext`). A path routed into a bind is
  handed to the kernel as `(src_fd, rest)`: inside a bind, absolute
  symlink targets mean host paths by design (Android's
  `/system/lib64/libc.so → /apex/...`).
- **Rootfs symlinks are walked by us**, because tawcroot never really
  chroots and the kernel would resolve `/etc/x → /etc/passwd` against
  the host root. `tawcroot_path_resolve_symlinks` readlinks each prefix
  left to right, splices targets (absolute ones rooted at the guest
  `/`), and resumes after the already-walked prefix,
  so a leaf chain `libfoo.so → libfoo.so.1 → ...` re-probes only the new
  leaf. Bounded at 40 links (`-ELOOP`). It stops with success at a bind
  dst (the rootfs's entries under a mount point are shadowed), at a
  missing component (the syscall reports the kernel's errno), and at an
  emulated-hardlink token, which rebases the route on the link store
  (link-emulation.md). `-EACCES` truncates the suffix to the denied
  prefix for the DAC rescue.
- **`..` pops what the path before it resolves to**, as in the kernel:
  gcc finds libstdc++ through `lib/gcc/<t>/<v>/../../../../include` with
  `lib → usr/lib`. It stays in the path until the walk gets there, and
  then removes a walked, symlink-free component, clamped at the root. A
  readlink of `<dir>/.` first checks that `dir` is a searchable
  directory (so `missing/../x` is `-ENOENT`); a run of `..` needs one
  check. `..` out of a bind's root goes to the parent of its dst.
  Inside a bind only the kernel can follow what precedes `..`, so
  `rewrite_bind_dotdot` opens it `O_PATH`, names it in the view through
  `/proc`, pops, and walks again. Containment: a final suffix never
  holds a `..`. Leading `..` relative to the cwd or a dirfd pop its
  canonical path directly (`tawcroot_path_join`), so they also work from
  a deleted cwd or dirfd.
- **No `openat2(RESOLVE_IN_ROOT)` shortcut.** Re-rooting at `base_fd`
  breaks cross-bind absolute symlinks (a bind's `/apex/...` target got
  re-rooted at the bind src, breaking libhybris's bionic load), so the
  manual walk is the one contract on every kernel. Guest `openat2` and
  `fchmodat2` get `-ENOSYS`, sending libc back to the calls we translate
  (`prod_rootfs_cross_bind_abs_symlink` guards the regression).

**Modes** (`tawcroot_path_mode`) say how the *final* component is
treated; parents are always followed. The handler, not the walk, picks
the host syscall and its flags.

- `FOLLOW` — open, stat, access, chmod, chdir, exec, plain `O_CREAT`
  (which must create at a dangling target inside the view).
- `NOFOLLOW` — lstat, readlink, `O_NOFOLLOW`, `AT_SYMLINK_NOFOLLOW`.
- `PARENT_CREATE` — mkdir, mknod, symlink, `O_CREAT|O_EXCL`, bind.
- `PARENT_REMOVE` — unlink, rmdir, rename.

Two-path calls (linkat, renameat2) translate each operand with its own
mode. **Trailing slash:** the kernel treats a trailing `/` or `/.` as
"follow the leaf, require a directory", even under NOFOLLOW, while the
PARENT modes keep the leaf verbatim. Normalizing erases those bytes, so
the walk detects them on the raw string (and on a followed leaf's
target), upgrades NOFOLLOW to FOLLOW, and re-appends one `/` so the
kernel applies the directory rule with its own errnos. A trailing `..`
needs no marker: it always resolves to a directory. In the PARENT modes
a last `.` or `..` comes out as `<dir>/.`, so the kernel refuses to
create, move or remove it (dropping it would act on the directory
itself: `mkdir new/.`, `mv a/.. x`).

**Emulated files are recognised after translation.** `/proc` shadows,
the `/proc/<pid>/{exe,cwd,fd/<n>}` readlink fixups and `/dev/shm` names
are matched on the translated route (`tawcroot_view_below`), never on
the text the guest passed, so links (`/run/shm`), `..`, a relative path
and a dirfd all reach them.

**The root itself.** An empty suffix means `base_fd` itself (guest `/`
or a bind dst). Handlers issue `"."` (`tawcroot_fs_arg`), so the kernel
answers EEXIST/EBUSY/EISDIR for operations on `/` itself; plain `openat`
with `AT_EMPTY_PATH` only works from kernel 6.6, so it is never used for
that. `chdir("/")` is `fchdir(base_fd)`.

**Well-known-link memo.** The readlink targets of `lib`, `lib64`,
`usr/lib64`, `bin`, `sbin`, `usr/sbin`, `var/run` are read once per root
view, so the walk answers them without a syscall (~5–6% on `/lib/...`
and `/bin/...` stat/open on host). No invalidation: replacing one of
those links mid-process leaves that process on the old target
(accepted; every exec and chroot rebuilds it). Rebuilds publish a fresh
set by pointer, so a concurrent walk never reads a half-written entry.

`tawcroot_path_translate` (path.c) wraps the walk with the `/proc`
magic-link policy (§"`/proc` magic-link containment"), the RO errno
fidelity probe, and the DAC-rescue recording point. Every handler
translation, plus socket bind, chroot and the exec/loader opens, goes
through it.

### DAC override

tawcroot fakes uid 0, but the kernel sees the app uid and
`untrusted_app` never holds CAP_DAC_OVERRIDE, so a mode that denies the
owner denies the guest's "root" too (`/` at 0555 → `mkdir /test`
EACCES). Mode is the only lever (no CAP_CHOWN, so the whole rootfs is
app-owned). proot's `-0` widens every component before every syscall;
we do the same only on the error path (`src/rescue.c`):

- **One wrapper at the dispatch call site** (`tawcroot_dispatch_call`).
  When a handler returns `-EACCES` at virtual euid 0, the wrapper claims
  a per-thread slot and re-runs it; during that run every route the
  translator produces is recorded (`tawcroot_rescue_note` in
  `tawcroot_path_translate`, the dirfd-passthrough branch, and the
  walk's denied prefix). New path handlers are covered for free. Every
  other trap pays nothing.
- **Rounds:** widen, re-run, repeat while a round widens something new
  (at most 4); each unsearchable directory on the way costs a round.
- **What gets widened:** each route's base fd (through its
  `/proc/self/fd` link: base fds are O_PATH, and `"."` needs the search
  bit that may be missing) and each prefix, only if app-owned.
  `fchdir` notes its fd as a route. Directories get `u+rwx`; the leaf
  gets `u+rw` only when the
  syscall touches the leaf's own permissions (`rescue_needs_leaf`: open,
  truncate, access, chdir, chroot, exec, utimensat, inotify_add_watch,
  path xattrs). A rename widens its operands when they are directories:
  one that changes parents needs write on itself, for its `..`. Nothing
  else, symlinks above all, is ever touched (`fchmodat` has no
  NOFOLLOW, and emulated hardlink names are symlinks). Never `+x` on a
  file: root can't exec a file with no x bit either.
- **Retry if any component was app-owned**, not only if something was
  widened (a concurrent rescuer may have widened it already). A denial
  we can't own (SELinux, a bind into `/dev` or `/sdcard`) keeps the
  original EACCES with no re-run.
- **Restore** deepest first, whatever the result, so the guest keeps
  seeing the mode it set (`pacman -Qkk`, sudoers 0440, ssh StrictModes).
  A crash in between leaves the wider mode; harmless. Restore goes by
  path, except in a rename, which can move a widened directory or (in a
  bind) a link another's path runs through: there each inode is opened
  `O_PATH|O_NOFOLLOW` first, and checked, widened and restored through
  `/proc/self/fd/<n>`, so a name swapped mid-call can't redirect the
  chmod. With no fd free, an operand isn't widened and the rest go by
  path. Other calls don't hold fds, since an `open` in the re-run must
  still return the lowest free number.
- **The guest sees its own modes.** The stat family reports the saved
  mode of a widened inode, and a guest chmod puts all borrowed modes
  back before it applies, or the restore would undo it or find its way
  down cut off (`tawcroot_rescue_guest_mode`, `tawcroot_rescue_chmod`).
  `fchmodat` swallows an EACCES only for an inode it can look up; a
  denied lookup goes to the rescue.
- **Gated on virtual euid 0**, read only on the EACCES path.
- **exec** never returns to the wrapper, so `exec_handler.c` calls
  `tawcroot_rescue_restore()` before its commit `execveat`. In the
  `--exec-child`, the PT_INTERP re-open goes through
  `tawcroot_rescue_open_in_view()`.
- Re-running a handler that hit EACCES partway is safe because every
  multi-step mutation rolls back before returning it: link NEW/ADD/DEL,
  clobbering rename and the v1 fallback undo their earlier steps
  (`linkstore_rescue_rerun_*` fail each rename step once), O_TMPFILE
  scratch fails before creating anything, and the `mknodat` placeholder
  only returns EACCES when it created nothing.

Caps, all degrading to "no rescue" rather than a wrong answer: 16
threads rescuing at once, two routes per run, 1024 bytes per route, 40
widened inodes per call.

Known limits: two processes rescuing the same directory can race into a
spurious EACCES, and a restore can clobber a concurrent guest chmod of
that inode (proot has the same races); root's exec of a file whose only
x bits are group/other stays EACCES; a fork from a multi-threaded guest
mid-rescue copies the sibling's claimed slot (bounded, reclaimed on tid
reuse) and a rename's fds (until exec); a guest thread closing fd
numbers it doesn't own mid-rename can misdirect the restore. Rejected
alternative: clamping
modes at chmod/mkdir time — it changes what the guest sees and doesn't
fix modes already on disk.

### Which syscalls need trapping

The trap set is whatever has a handler: `tawcroot_dispatch_init`
registers handlers per file, and the BPF filter is built at startup from
`tawcroot_dispatch_trap_list` plus optional per-syscall argument
predicates (seccomp-filter.md). Everything else is `RET_ALLOW`, which
includes all the hot calls (`read`, `write`, `futex`, `mmap`, `recvmsg`,
`epoll_pwait`, ...). Argument predicates today: `close` traps only at or
above the reserved-fd floor (fork+exec callers' close-everything loops
stay off the handler), `getsockopt` only for `SO_PEERCRED`.

#### Virtual identity and metadata

Identity is a tracked process-wide struct (`identity.c`: r/e/s/fs
uid+gid and a 32-entry group shadow), starting as root, under a seqlock.
It exists so daemons that drop privileges and verify the drop (OpenSSH
`permanently_set_uid`) behave. The privilege predicate everywhere is
virtual `euid == 0`.

- `get*id`, `getgroups` report the tracked values (`getgroups` sorted,
  and trapped so the app's Android gids don't leak into `id`).
  `set*id`, `setfs*id`, `setgroups` apply Linux's rules to the virtual
  state; more than 32 groups is `-ENOMEM`.
- fork inherits identity with the address space; execve ferries it in
  exec_state.
- `newfstatat`, `fstat`, `statx` report uid/gid 0 on every success,
  whatever the identity (proot's stance; enforcement is a non-goal).
  `statx` sets the uid/gid mask bits. So files a dropped session
  creates still stat as root.
- `fchownat`/`fchown` (and legacy `chown`/`lchown`) at euid 0: check the
  target exists, report success, never chown for real. Dropped: forward
  the real syscall so real errors surface.
- `fchmodat`/`fchmod` really chmod (modes matter in the rootfs), but at
  euid 0 an `EPERM`/`EACCES` becomes success — e.g. sshd's
  `pty_setowner()` chmod on `/dev/pts/N`, which SELinux denies.
- `mknodat`: FIFOs and sockets go to the kernel. A refused char/block
  device at euid 0 becomes an empty regular-file placeholder (proot's
  fake_id0; makedev/postinst proceed and use fails later); if even that
  is refused (a host-`/dev` bind), plain success — except an EACCES in
  an app-owned dir, which the DAC rescue lifts.
- `getsockopt(SO_PEERCRED)` reports uid/gid 0 for peers whose kernel
  uid is ours (tmux, dbus peer-cred checks). `SCM_CREDENTIALS` is not
  rewritten (that would mean trapping `recvmsg`).
- Not modelled: `/proc/self/status` `Uid:`/`Gid:` (real app ids),
  setuid bits on exec, capabilities beyond the euid predicate. `chroot`
  and `mknod` are not gated on euid.
- Bounded failures, no known workload: a vfork child's set*id before
  exec changes the parent's view (shared memory); a guest signal handler
  that interrupts a set*id on the same thread and then calls set*id or
  reads identity spins on the seqlock; on pre-4.14 kernels a fork while
  another thread is mid-set*id leaves the child's seqlock odd (later
  kernels repair it, `seqlock.h`).

#### Runtime control surface

These protect tawcroot's own invariants; details in sigsys-handler.md.

- `close`, `close_range`, `dup`, `dup2`, `dup3`, `fcntl`, `fchdir`:
  a reserved fd is `-EBADF`, or a fake success for `close` (the fd
  survives). `close_range` is emulated over `/proc/self/fd` (pre-API-34
  policies trap NR 436); `dup2` is issued as `dup3`.
- `getdents64` (and legacy `getdents`) of `/proc/<pid>/fd` and
  `.../task/<tid>/fd` drop reserved fds. Required because `close` fakes
  success: glibc's closefrom fallback re-lists until a pass closes
  nothing, and would otherwise spin forever (pacman-key at 100% CPU).
- `rt_sigaction`, `rt_sigprocmask`, `sigaltstack`: SIGSYS stays ours.
- `seccomp`, `prctl(PR_SET_SECCOMP)`: fake-accept (only
  `NEW_LISTENER` is refused); other `prctl` ops pass through.
- `clone3` → `-ENOSYS` (glibc falls back to `clone`).
- `pivot_root`, `mount`, `umount2`, `unshare`, `setns` → `-EPERM`: they
  would desync the view or tear down setup binds.

#### Path-bearing handlers

All go through the translation above.

- `openat` (with the `/proc` shadows, `/dev/shm`, O_TMPFILE-in-store
  and emulated-hardlink cases), `readlinkat`, `newfstatat`, `statx`,
  `faccessat`, `faccessat2`, `chdir`, `getcwd`, `mkdirat`, `mknodat`,
  `fchmodat`, `fchownat`, `utimensat`, `truncate`, `statfs`,
  `inotify_add_watch`, the eight path xattr calls, `unlinkat`,
  `symlinkat`, `linkat`, `renameat`, `renameat2`, `chroot`, `execve`,
  `execveat`.
- `faccessat2` is answered with plain `faccessat` (NR 269 on aarch64):
  Android traps NR 439, and issuing it from the handler would SIGSYS
  inside SIGSYS. Nonzero flags are `-ENOSYS` so libc runs its own
  `AT_EACCESS`/`AT_SYMLINK_NOFOLLOW` emulation. Both numbers must be
  trapped: glibc's `access()` issues 269.
- No `*at` form → `/proc/self/fd/<base_fd>/<suffix>` (`/.` for a root,
  so `l*xattr` and `IN_DONT_FOLLOW` act on the directory, not the magic
  link): `truncate` (never open+ftruncate: a FIFO would block, a device
  open has side effects), `statfs` (`fstatfs` on O_PATH EBADFs on 5.4
  kernels), `inotify_add_watch` (else GIO watches host paths), path
  xattrs. Fd-based `fstatfs` and xattr readers stay untrapped;
  `fsetxattr`/`fremovexattr`, `fchmod`, `fchown` trap only for the RO
  fd check.
- `linkat`: when the host refuses the hardlink (Android app-data
  SELinux), a full hardlink is emulated through the link store
  (link-emulation.md). Where the store can't be used (none, cross-fs
  bind source, a name in a bind) the v1 fallback moves the file to the
  new name with `RENAME_NOREPLACE` and leaves a guest-absolute symlink
  at the old one — that direction keeps git's `link(tmp, final);
  unlink(tmp)` working. Directory sources keep the kernel's EPERM.
- `execve` and `execveat`: both numbers exist on aarch64 too, and
  glibc's `execve()` issues NR 221 there. See §"execve handling in
  detail".

**x86_64 legacy syscalls** (`syscalls_legacy_x86.c`): Android's app
filter refuses the non-`*at` NRs, and static or non-glibc binaries still
issue them, so `open`, `creat`, `stat`, `lstat`, `access`, `readlink`,
`chmod`, `chown`, `lchown`, `mkdir`, `rmdir`, `unlink`, `link`,
`symlink`, `rename`, `mknod`, `utime`, `utimes`, `futimesat` re-dispatch
to their `*at` handlers, and `poll`, `select`, `epoll_wait`,
`epoll_create`, `pipe`, `eventfd`, `signalfd`, `inotify_init` are
forwarded to their modern equivalents (mio aborts on an ENOSYS
`epoll_wait`); the waiting ones run as handoffs in guest context
(sigsys-handler.md §"Blocking calls"). This quietly fixes Android's lp64 legacy-syscall gap
(notes/proot.md §"Why upstream proot doesn't work on Android x86_64").
aarch64 has none of these numbers.

**ioctl** (`syscalls_ioctl.c`): `TCGETS2`/`TCSETS*2` fall back to the
legacy termios ioctls on `-EACCES` (some policies' tty xperm allowlist
lacks termios2; glibc's `tcgetattr` only falls back on EINVAL, so bash
would see no tty). Native first, because other devices allow termios2.
Everything else passes through.

#### AF_UNIX and netlink sockets

`syscalls_socket.c`. `bind`/`connect`/`sendto`/`sendmsg` forward-translate
a pathname `sun_path` (the kernel resolves it against the host namespace,
so gpg-agent's `bind(/root/.gnupg/S.gpg-agent)` would otherwise ENOENT);
`getsockname`/`getpeername` reverse-translate the returned address
(`accept4` is untrapped and x86 `accept` a plain handoff, so a peer
that bound a pathname shows its host spelling, like `recvfrom`).
Blocking `connect`/`sendto`/`sendmsg` run as handoffs with the
translated address in the slot (a tier-3 parent fd is kept in the
`sock_parents` table, since the call runs after the handler returns).
The abstract names of the IPC broker are refused (ipc-broker.md). `bind` is `PARENT_CREATE`; the others `FOLLOW` + READ.
Abstract and non-AF_UNIX addresses pass through.

`sun_path` is 108 bytes and the install prefix eats ~45+, so rendering
is tiered: (1) host-absolute `<prefix>/<suffix>`, preferred because one
device returned ENOENT for `/proc/self/fd` spellings from app context;
(2) `/proc/self/fd/<base_fd>/<suffix>`; (3) `/proc/self/fd/<parent>/<leaf>`
with an O_PATH fd of the leaf's parent. The kernel echoes bind's bytes
from getsockname/accept, so `bind` keeps its tier-3 parent fd reserved
in a 16-entry `(dev, ino)`-deduplicated table and reverse translation
expands `/proc/self/fd/<n>/...` spellings; the other calls close theirs
immediately. Table full → bind works but getsockname shows the raw
spelling; after an execve (reserved fds are CLOEXEC) stale spellings
pass through untouched.

The `recvmsg`/`recvfrom` datagram source address is deliberately not
reverse-translated: `recvmsg` is the hottest receive syscall (every
Wayland/X11/dbus message) and the filter can't trap it conditionally.
Only senders that bind a pathname are affected; symptom would be
vanishing replies in path-addressed datagram request/reply.

`socket()`: `NETLINK_AUDIT` → `-EPROTONOSUPPORT` (an audit-less kernel;
SELinux's EACCES makes libpam and sshd fail hard). A denied
`NETLINK_KOBJECT_UEVENT` socket becomes a silent AF_UNIX stub (libudev,
SDL), and `NETLINK_ROUTE` becomes a stub relayed and partly synthesized
by `rtnl_emu.c` when the kernel denies its bind (Android 11+).

#### io_uring MVP behavior

`io_uring_setup`, `io_uring_enter` and `io_uring_register` return
`-ENOSYS`. The kernel reads SQEs from shared memory, so a ring would run
path-bearing operations against host paths with no syscall we could
see; denial makes libraries fall back to plain syscalls, which we
translate. enter/register trap too in case a ring fd is inherited across
exec.

### execve handling in detail

Two problems: caught signal dispositions reset to `SIG_DFL` across
`execve` (the filter survives, our SIGSYS handler doesn't, and SIGSYS
kills by default), and the kernel can't find the guest's `PT_INTERP` on
the host. Re-exec'ing into ld.so would reset the handler again before
any user code could reinstall it (ld.so makes path syscalls before any
constructor runs), so ld.so is never exec'd: tawcroot re-execs *itself*
and loads the guest in-process.

```
guest:        execve("/bin/bash", argv, envp)
   │  SIGSYS → handler (exec_handler.c): probe, write exec_state memfd
   ▼
handler:      execveat(/proc/self/exe fd, "", [tawcroot, --exec-child, <fd>],
                       guest envp, AT_EMPTY_PATH)
   │  kernel runs us; filter inherited, handler gone
   ▼
--exec-child: read exec_state, re-establish the view, install the
              handler, map the guest ELF + PT_INTERP, build the stack,
              jump to ld.so's entry — no further execve
   │  ld.so's openat()s trap into the live handler
```

Before the commit `execveat`, the handler does everything that can fail
like `execve(2)` would, so the caller gets a real errno: open and check
the target in the view (directory or no x bit → `EACCES`, `noexec` mount
→ `EACCES`), walk the `#!` chain with `binfmt_script` semantics (five
levels, then `ELOOP`), parse the final ELF with the loader's reader and
validate its `PT_INTERP`. The exec_state carries the probed ELF as an
inherited fd (no re-open by path), the final argv, the exec path
(`AT_EXECFN`, comm, `/proc/self/exe`), the guest's signal mask, the
virtual identity, and the whole view (rootfs, every bind with its RO
bit, root RO bit, link store) and the IPC broker connection. `--exec-child` re-opens only
ld.so, by path. The top-level `-- CMD` goes through the same pipeline,
so it fails like a shell's exec (127/126). `fexecve` of an fd with no
path in the view (memfd, unlinked file) execs the fd itself as
`/dev/fd/N`. Per-exec staging is one anonymous mapping, unmapped before
the commit: no statics or locks, because handlers run concurrently and a
vfork child shares our memory.

**Limits are the kernel's** (`fs/exec.c`): each string ≤
`MAX_ARG_STRLEN`, and pointers plus all strings within
`max(min(6 MiB, RLIMIT_STACK / 4), 128 KiB)`, with `RLIMIT_STACK` read
on every exec. The shebang rewrite is re-checked against the same
budget, and the errno order matches the kernel (lookup/permission, then
`E2BIG`/`EFAULT`, then `ENOEXEC`/interpreter). Everything after the
commit is sized from the actual counts: a fixed cap there can't return
an errno, it kills an already-committed process with a bare loader exit
code. `test_exec_limits.c` diffs a native run of
`programs/dynamic_exec_limits.c` against `tawcroot -r /` on both sides
of every limit.

One guest exec costs one host exec plus an in-process load. Loader and
runtime are one binary because the handler must be installed before the
first path syscall of the new process: no `DT_NEEDED` libraries, so
`libtawcroot.so` is a static non-PIE executable despite its name
(sigsys-handler.md §"Why non-PIE").

### `/proc/self/exe`

After the re-exec, the kernel's `/proc/self/exe` names libtawcroot.so.
The readlink handlers substitute the stashed guest exe path
(`tawcroot_guest_exe_path`, set in `--exec-child` from the exec path)
for `/proc/self/exe`, `/proc/<own pid or tid>/exe` and the
`task/<tid>/` forms, including fd-relative spellings. The stash is
canonical — translated with `FOLLOW` and reverse-translated — because
`$ORIGIN` depends on it: Firefox launched as `/usr/sbin/firefox` must
see `/usr/lib/firefox/firefox` to find libxul.

A result-side check catches the same answer reached without a
recognizable request (glibc realpath's `readlinkat(O_PATH fd, "")`, a
`/proc/self/fd/<n>` of such an fd): a kernel result equal to
libtawcroot.so's own host path is replaced too — except when the
request named another process's exe link, since every tawcroot guest's
kernel exe is the same file (`ls` reading bash's link must not get
`/usr/bin/ls`). Cross-process exe links pass through verbatim.

`execve("/proc/self/exe", ...)` is substituted the same way before the
probe, so the guest re-execs its own binary rather than libtawcroot.so
(busybox's standalone shell runs most applets like this; guarded by
`prod_rootfs_execve_proc_self_exe_is_self`). Everything else that
follows our exe link through the `/proc` bind (open, stat, access, any
spelling) is rewritten to the stash by `tawcroot_path_translate`
(§"`/proc` magic-link containment"), so self-reading programs read
their own binary; lstat still sees the kernel's link
(`hosted_open_stat_proc_self_exe_is_guest_binary`). chroot doesn't
change the stash, as on Linux.

### `/proc/<pid>/fd/<n>` reverse translation

readlink of an fd link returns the kernel's host path. When the request
classifies as `/proc/<pid>/fd/<n>` (any pid — sibling tawcroot processes
share the view; `self`, numeric, `task/<tid>/`, and the fd-relative
`readlinkat(<fd of /proc/self/fd>, "<n>")` that `ls -l` uses), an
absolute result is reverse-translated. Out-of-view results (`socket:[…]`,
`pipe:[…]`, memfds, app-private files) pass through: fd links
legitimately point outside the view. Bun-compiled binaries canonicalize
their cwd this way and died on the host path.

### `getcwd` reverse translation

Every host→guest conversion — `getcwd`, relative-path cwd resolution,
dirfd lifts, fd readlinks, the `/proc/self/maps` shadow, socket
addresses — goes through `tawcroot_host_path_to_guest_abs` (path.c):
longest prefix over the rootfs host path and the active bind srcs, ties
to the rootfs. So `getcwd` after `cd /host/etc` under `-b /:/host`
answers `/host/etc`, and a bind src above the rootfs never shadows the
rootfs's own files. An out-of-view cwd is `-ENOENT` rather than a host
path. `readlink("/proc/self/cwd")` uses the same function
(`tawcroot_cwd_to_guest_abs`), so the two can't drift.

### `/proc` magic-link containment

`/proc` is bound into every rootfs, and the kernel resolves
`/proc/<pid>/root` to the real host root, as it does `cwd`, `fd/<n>` and
`map_files/<n>` to host inodes. An ordinary `open()` through that bind
would land anywhere on the host. `tawcroot_path_translate` handles
routes into a `/proc` bind whose suffix matches
`(self|thread-self|<pid>)/(task/<tid>/)?(fd/<n>|map_files/<n>|cwd|root|exe)`
(`tawcroot_proc_magic_link_classify`, proc_shadow.c):

- **Own `root` is rewritten:** `/proc/self/root/X` is re-translated as
  `/X` in the current view — kernel-faithful for a chrooted process,
  composes with emulated chroot. Own `exe` is likewise rewritten to the
  stashed guest exe path (§"`/proc/self/exe`").
- **Resolving through any other link is re-translated:** readlink
  exactly the link, join the remainder, reverse-translate, and translate
  that guest path again, so a guest `..` symlink behind
  `/proc/self/fd/<n>/` or `/proc/self/cwd/` clamps at the view root
  instead of being resolved by the kernel from the host inode. Out of
  view is `-ENOENT`, except behind our own fd/map_files links, where
  the guest holds the fd anyway and the kernel resolves as for a dirfd
  outside the view. Non-path targets (`pipe:[…]`) and unreadable links
  keep the kernel's errno.
- **Our reserved fds are absent:** `fd/<n>` of our own process for a
  reserved `n` (rootfs, bind srcs, link store, …; fdtab.h) is
  `-ENOENT` in every mode — open, stat, lstat, readlink, traversal —
  as for a closed fd, matching their absence from getdents.
- **Bare leaf links:** a FOLLOW of our own `fd/<n>` is the kernel's
  re-open (`/dev/stdin`, `/dev/fd/<n>` and process substitution for
  pipes and sockets); any other leaf link must resolve in view.
- **A bind's links into `/proc`:** host `/dev/fd`, `/dev/stdin`,
  `/dev/stdout`, `/dev/stderr` are absolute links the kernel would
  resolve on the host. When the first component under a bind is one of
  those names, is traversed and links to `/proc[/…]`, its target is
  spliced and re-translated, so `/dev/fd/<n>/x` meets the rules above
  (a real chroot resolves it in the chroot too). Deeper or other-named
  links into `/proc` under a bind are not checked.

Rewrites are bounded at 8 hops, then `-ELOOP`. The policy fires only
when the operation acts on what the link points at (a remainder after
the link, or FOLLOW on the leaf), reserved fds aside: `readlink
/proc/self/root` still answers `/`, as in a real chroot. The same
readlink feeds the RO check (§"Read-only binds"). Residues: an in-view
host path stays reachable through a link (an alias, not an escape);
cross-process bare-link readlinks are verbatim (status.md
§"Accepted syscall-fidelity divergences"); re-translation follows the
target's current path, like a dirfd lift. Tests:
`tests/hosted/test_proc_chroot.c` (`proc_magic_link_classify_table`,
`hosted_proc_self_root_*`, `hosted_proc_other_pid_root_contained`,
`hosted_proc_cwd_link_contained`, `hosted_proc_own_fd_links_not_contained`,
`hosted_proc_magic_link_traversal_stays_in_view`).

### chroot emulation

We lack CAP_SYS_CHROOT, and pacman calls `chroot(handle->root)` before
every scriptlet and hook, so `src/chroot.c` swaps the root view:

- The target is translated `FOLLOW` + READ (symlinks and `..` clamp at
  the current root), opened O_PATH, and reserved as the new
  `tawcroot_rootfs_fd`. The old fd is closed and its slot freed when
  the process has one thread (`/proc/self/status`); otherwise it stays
  reserved, since another thread may be translating on it — one slot
  per such chroot from the 96-slot table (shared with binds, link
  store, socket parents, the IPC broker's fds). A target that is the current root
  (`chroot("/")`) changes nothing and takes no slot.
- `tawcroot_rootfs_host_path` becomes the new root's kernel-canonical
  path.
- Binds re-anchor in **guest** coordinates (they are mount points):
  the new root's guest path `G` in the old view (reverse-translated
  through the bind or rootfs the target routed through, so a host dir
  bound twice or a bind src inside the rootfs keeps the name the guest
  used), then
  `tawcroot_path_binds_reanchor` keeps binds strictly under `G` with
  their tail as the new dst and deactivates the rest. So chroot into a
  bind dst keeps binds nested under it; a root with no guest name drops
  every bind.
- `tawcroot_root_ro` is set when the target routed RO: the whole view
  is then read-only, while an RW bind nested under it stays writable.
- The memo is rebuilt for the new root.

`chroot("/")` is identity; missing or non-directory targets return the
kernel's errno with no state change; chroots nest; a cwd outside the
new view makes getcwd and relative paths `-ENOENT`. The swap runs in a
seqlock write section (`tawcroot_view_write_begin`/`end`, path.c); the
view-reading entry points (translate, reverse translation, the RO
checks) retry a pass that raced it, so another thread sees the old view
or the new one, never a mix (`hosted_chroot_swap_is_atomic_for_readers`).
Readers outside path.c use its accessors, which retry the same way:
`tawcroot_view_snapshot` (the exec ferry), `tawcroot_view_rootfs_fd`
(shm, linkat), `tawcroot_host_path_under_rootfs` (getdents' delink
gate, linkat), `tawcroot_view_fd_host_path` (AF_UNIX rendering). The
writer backs the old view up first, so a fork child that inherits a
write in progress (odd sequence, no writer in `tawc_seq_writers`, as in
`seqlock.h`) rolls it back instead of spinning
(`hosted_chroot_fork_mid_swap_child_rolls_back`).
`pivot_root` stays `-EPERM`.

## Read-only binds

`-b SRC:DST:ro` marks a bind read-only: write-intent translations into
it are `-EROFS`. The rootfs and two-field binds are read/write.
Consumers: `TawcrootMethod.bindSpecs` marks the `LIBHYBRIS_BIND_DIRS`
system-partition binds and the APK-shipped GPU asset dirs
(`assetBinds`, notes/installation.md §"Copy vs bind") `:ro`;
plans/tawcroot-landlock.md reuses the per-bind flag.

No real `mount -o ro` is available, and the bind src fd is only a
starting inode for `openat`, so RO is emulated at the translation layer,
shaped so a missing check can't happen silently:

- **One enforcement point**, at the end of `tawcroot_path_walk`, on the
  final route only (a symlink walk may pass through a bind). An RW bind
  nested under an RO dst wins by longest prefix, like an RW mount under
  an RO one. Handlers only declare intent (`tawcroot_path_intent`).
- **Fail-closed defaults:** the intent enum's zero value is WRITE, and
  the PARENT modes count as writes whatever is declared. The remaining
  mislabel surface is pinned by `tests/hosted/test_ro_binds.c`.
- **The kernel double-covers data writes:** no write-mode fd into an RO
  bind can exist, so `write`, `ftruncate`, shared writable `mmap` etc.
  fail on the fd's access mode.
- **Fd metadata writes** through a read-only fd (`fchmod`, `fchown`,
  `utimensat(fd, NULL/"" + AT_EMPTY_PATH)`, `fchownat` `AT_EMPTY_PATH`,
  `fsetxattr`, `fremovexattr`) check the fd's `/proc/self/fd` link with
  `tawcroot_host_path_in_ro_bind` — stateless, so inherited and
  SCM_RIGHTS fds are covered. `AT_FDCWD` with `""` + `AT_EMPTY_PATH`
  acts on the cwd, like the kernel, and checks the raw `getcwd`. Caveat: it is dst-blind, so a host dir
  bound twice (`:ro` and RW) resolves by longest prefix then bind order.
- **`/proc` magic links:** `open("/proc/self/fd/<n>", O_RDWR)` would
  re-open a read-only fd writable, and `cwd`/`root` resolve through to
  host dirs. Write-intent routes into the `/proc` bind readlink the
  link, join the remainder and RO-check the host path (the same
  readlink as containment).

Intent: stats, readlink, getxattr/listxattr, access without W_OK,
chdir, exec, statfs, read opens, chroot targets and
`connect`/`sendto`/`sendmsg` declare READ; mutations declare WRITE;
openat uses `tawcroot_openat_intent` (O_PATH READ, O_CREAT CREATE,
write accmode or O_TRUNC WRITE).

Errno fidelity:

- `access(W_OK)` → EROFS.
- Missing targets of leaf-must-exist writes (FOLLOW/NOFOLLOW + WRITE)
  → ENOENT/ENOTDIR, via a probe after the walk's EROFS, because the
  kernel looks the target up before `mnt_want_write`. CREATE intent and
  the PARENT modes keep EROFS.
- `open(existing, O_RDONLY|O_CREAT)` without `O_EXCL`/`O_TRUNC`
  succeeds: one retry without O_CREAT in `handle_openat`; ENOENT then
  means EROFS. (A missing *parent* reports EROFS, not ENOENT —
  accepted.)
- `statfs` ORs `ST_RDONLY` into `f_flags` on an RO route. `fstatfs` is
  untrapped, so an fd into an RO bind reports RW.
- `fchmod`/`f*xattr` on an O_PATH fd → the kernel's EBADF (the fd check
  steps aside); `fchown` on one hits the fake-root success.
- `renameat2` with either operand RO → EROFS (the kernel would say
  EXDEV across mounts; equally terminal for `mv`).
- `linkat` source in an RO bind → EXDEV, deliberately, also for
  `AT_EMPTY_PATH`/`/proc/self/fd/N` sources: a same-fs host link would
  hand out a writable name for read-only content. This and statfs are
  the only uses of the result's `ro` bit.
- chroot into an RO bind is allowed (it's a read) and sets
  `tawcroot_root_ro`, ferried across exec; chroot into an RW target
  clears it.

Like all of tawcroot this is accident containment with kernel-shaped
errors; kernel enforcement is plans/tawcroot-landlock.md's territory.
