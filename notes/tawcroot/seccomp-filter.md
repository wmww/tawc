# tawcroot — seccomp filter

## Seccomp filter

Generated cBPF (`filter_build.c`). The list of trapped syscalls is the
runtime dispatch table: `tawcroot_rootfs_init` walks it via
`tawcroot_dispatch_trap_list`, `filter.c` adds each number's argument
predicates (`tawcroot_dispatch_trap_if`) and installs the program. The
dispatch table is the single source of truth shared between handler
routing and the filter. Program structure:

```
load arch (offset 4); != AUDIT_ARCH_<ours>: KILL_PROCESS
load nr (offset 0)
x86_64: nr >= 0x40000000 (x32 ABI): ERRNO(ENOSYS)
binary search over the sorted trap set (JGE + JA per level,
  linear JEQ scan of <= 4 at the leaves); not found: ALLOW
found: predicates, if any (low word of args[i] >= k / == k); none
  holds: ALLOW
tail: instruction_pointer == &tawcroot_raw_syscall_ret (both 32-bit
  halves, offsets 8 and 12): ALLOW, else TRAP
```

Untrapped numbers reach ALLOW having loaded only `arch` and `nr`. On
5.11+ kernels that makes them constant-ALLOW in the seccomp action
cache, so the kernel skips our filter for them entirely (host: an
untrapped `getppid` costs 41 ns under tawcroot, 37 ns native). Without
the cache (5.4, the OnePlus 9) a syscall walks about 2·log2(n) jumps
plus a handful of loads, for n trapped numbers. Inner nodes jump with
`BPF_JA` (32-bit offset), so `jt`/`jf` stay small constants however
large the set grows.

Predicates today: `close` traps only for fds at or above
`TAWCROOT_RESERVED_FD_BASE` (the closefrom loops of fork+exec callers
stay off the handler; fds reserved after install are covered too),
`getsockopt` traps only for option 17 (`SO_PEERCRED`, any level), and
`ioctl` only for the commands `handle_ioctl` acts on
(`include/ioctl_cmds.h`: the four termios2 ones and seven netdevice
gets, compared on the low word like the kernel's `unsigned int cmd`).
Every other ioctl (GPU, binder, tty) runs natively: on the host an
`ioctl(FIONREAD)` went from 620 ns to 65 ns (50 native), and blocking
ioctls answer signals again. `hosted_ioctl_unlisted_cmds_pass_through`
fails if the handler starts acting on a command the list lacks.

x32 numbers share x86_64's audit arch, so without the explicit refusal
they would match no trap and run untranslated on x32-enabled kernels.
32-bit personalities (another audit arch) are KILL_PROCESS: our distros
are lp64 only.

On aarch64 with base 0x2000000000 the stub address's high 32 bits are
non-zero, which is why both halves are compared.

Two filters are active: Android's existing `untrusted_app` filter
(already loaded by zygote before we got control), plus our filter
(installed on top). The kernel evaluates all filters on every
syscall; the result with the highest precedence wins. Precedence is
the kernel-defined seccomp action order, not a rule we invent in
tawcroot:

```
KILL_PROCESS (0x80000000) > KILL_THREAD (0x00000000) > TRAP (0x00030000) >
ERRNO (0x00050000) > USER_NOTIF (0x7fc00000) > TRACE (0x7ff00000) >
LOG (0x7ffc0000) > ALLOW (0x7fff0000)
```

The `androidfilter*` smoke variants stack a synthetic Android-shape
filter under ours to exercise these interactions (testing.md).

Key interactions with Android's filter:
- Android says ERRNO, we say TRAP → **TRAP wins**. E.g. a guest
  `statx` still reaches tawcroot where the kernel lacks it.
- Both filters say TRAP for the same syscall → **one SIGSYS**, with
  `RET_DATA` from the most recently installed filter (ours). No
  double delivery.
- We say ALLOW, Android says TRAP → **TRAP wins**. We cannot
  un-TRAP anything a prior filter TRAPs, so **we receive TRAPs for
  syscalls we didn't ask to trap** (the x86_64 legacy numbers bionic
  never issues, `openat2` on some policies). The handler returns
  `-ENOSYS` for NULL dispatch entries rather than aborting
  (sigsys-handler.md §"SIGSYS handler"), and every argument shape of a
  predicated trap must be handled.
- If Android ever KILL_PROCESSes a syscall, we lose — but that's
  true for any sandbox technique on Android and isn't unique to us.

### Filter installation as non-root

`PR_SET_NO_NEW_PRIVS` lets an unprivileged process install a filter; no
`CAP_SYS_ADMIN`, and no SELinux hook in the path (confirmed from
`untrusted_app`). The top-level entry sets it and installs the filter
once, after `tawcroot_supervisor_init` has the handler up
(`tawcroot_rootfs_init` in `supervisor.c`). Both are kernel state inherited across
`fork` and `execve`, so every guest descendant is filtered.
`--exec-child` never installs another filter: the inherited one is
still correct because the stub's address is a link-time constant
(sigsys-handler.md §"Why non-PIE").

The SIGSYS handler, by contrast, is process memory: kept across `fork`,
**reset to `SIG_DFL` by `execve`**. A post-exec image has the filter but
no handler, and the default SIGSYS action kills.

#### Approach A: re-exec into ourselves first

So every guest `execve` goes through tawcroot. The exec handler writes
the request into an exec-state memfd and `execveat`s its own binary
(opened from `/proc/self/exe`) as `--exec-child <fd>`, with the guest's
envp (architecture.md §"Re-exec state handoff"). `--exec-child` re-runs
`tawcroot_supervisor_init` from the state, installing the handler, and
then manual-loads the real target and jumps to it in-process
(path-translation.md §"execve handling in detail"). Every guest process
is therefore a fresh tawcroot init, at the cost of one host re-exec plus
a manual ELF load per guest exec.

**Bootstrap constraint.** Between that `execveat` and the handler
install, the inherited filter is live with no handler. So everything
tawcroot runs — `_start`, init, the loader — issues its syscalls only
through the raw stub, which the filter allows by IP. tawcroot has no
libc at all (`-nostdlib -ffreestanding`), so there is no startup code
or wrapper that could issue a trapped syscall behind our back. The
binary is `-static` with no `PT_INTERP`, so no dynamic linker runs
before `_start`; the Makefile checks this after every link.

The alternative — keeping handler code mapped across `execve` — cannot
work: `execve` replaces the whole address space.

**Shipping.** The binary must be executable from the app's context, so
it ships as `jniLibs/<abi>/libtawcroot.so` (an ET_EXEC named `lib*.so`;
the jniLib extractor only matches names) and runs from
`nativeLibraryDir` (`apk_data_file`), like proot's loader. The APK sets
`extractNativeLibs="true"` and `useLegacyPackaging`; without extraction
there is no file for the kernel to exec.

Two paths are easy to confuse: `tawcroot_self_host_path` is
libtawcroot.so's real host path (read from `/proc/self/exe` at init, so
the readlink handler can recognise it); `tawcroot_guest_exe_path` is the
guest binary's canonical guest path, which the `/proc/self/exe` readlink
synthesis returns (path.h, path-translation.md §"`/proc/self/exe`").

The Kotlin side rebuilds the argv on every entry
(`TawcrootMethod.rootfsArgv`; `notes/rootfs-sessions.md` for the
single-entry-point invariant).
