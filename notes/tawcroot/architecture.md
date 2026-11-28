# tawcroot — architecture & process layout

## Architecture overview

One process, one address space. Three layers:

```
+----------------------------------------------------------+
|  guest program (bash, pacman, firefox, …)                |
|  normal libc; some of its syscalls trap                  |
+----------------------------------------------------------+
|  SIGSYS handler                                          |
|  reads args from the ucontext, emulates the syscall via  |
|  the raw stub, writes the return value back              |
+----------------------------------------------------------+
|  bootstrap                                               |
|  parses argv, sets up the view, installs handler and     |
|  filter, re-execs itself as --exec-child, loads the guest |
+----------------------------------------------------------+
```

The raw stub (`src/arch/<arch>_stub.S`) is the one syscall instruction
the seccomp filter always allows, by instruction pointer
(sigsys-handler.md §"Issuing host syscalls from the handler"). Every
syscall tawcroot itself issues goes through it, so the filter never
recurses.

### Why one process is correct here

Under ptrace the tracer's memory and handlers aren't in the tracee.
systrap runs the handler in the trapping thread, with direct access to
its registers (`ucontext`) and to tawcroot's globals: no marshalling,
no `PTRACE_GETREGS`, and no "tracee forks while the tracer is
mid-syscall" race.

## Process layout

A `tawcroot` invocation is one Linux process:

1. **Parse argv** — `tawcroot [-s] -r ROOTFS [-b SRC:DST[:ro]]... -- CMD
   [ARGS...]` (`main.c`; `-s` calls `setsid()` first). The top-level
   entry also arms `PDEATHSIG` against its launcher and resets SIGHUP to
   default: Android apps inherit it ignored from zygote, which would
   make every guest immune to hangups. `--exec-child` keeps whatever the
   guest set (`nohup`).
2. **`tawcroot_supervisor_init`** (`supervisor.c`, shared with
   `--exec-child`): open the rootfs `O_PATH|O_DIRECTORY` and reserve the
   fd (below), canonicalise its host path through `/proc/self/fd`, probe
   usercopy, open each bind source, re-register an inherited `/dev/shm`
   table, configure the link store, memoise well-known links, fill the
   dispatch table, install the SIGSYS handler, set the signal mask, and
   stash our own `/proc/self/exe`. Failures exit 90–95.
3. **`PR_SET_NO_NEW_PRIVS`**, then **the seccomp filter**, generated
   from the dispatch table (seccomp-filter.md). Both survive `execve`, so
   only the top-level entry does this.
4. **Run CMD exactly like a guest `execve`**
   (`tawcroot_exec_handler_perform`): probe the target, write an
   exec-state memfd, `execveat` ourselves as `--exec-child <fd>`. The
   child runs step 2 again, then manual-loads the guest ELF and its
   interpreter and jumps to it (path-translation.md §"execve handling in
   detail"). There is no direct `execve` into the guest because caught
   signal handlers reset across `execve`. An unrunnable CMD exits 127
   (not found) or 126.

After the jump the guest runs in tawcroot's address space; the handler,
bind table and rootfs fd are tawcroot globals the handler reads on every
trap.

**FD inheritance rule.** fds tawcroot opens for itself (rootfs, bind
sources, link-store dirs, the `/proc/self/exe` fd used for the re-exec)
are `O_CLOEXEC`; `--exec-child` re-opens them from the exec state. Two
deliberate exceptions survive the re-exec: the exec-state memfd and the
probed ELF fd (the child loads from it, so the file can't change between
probe and load), plus the `/dev/shm` memfds, which keep their numbers.
The guest's own fds are not tawcroot's to mark; its `O_CLOEXEC`
discipline decides what survives.

**Internal fd protection rule.** After the jump the guest shares our fd
table, and many runtimes close every unknown fd after fork. So
tawcroot's long-lived fds are reserved (`include/fdtab.h`):

- Each is duped to at or above `TAWCROOT_RESERVED_FD_BASE` (1000) and
  recorded in `tawcroot_reserved_fds[]`. The base is a placement floor
  and a BPF fast-path floor, **not** a range we own: guests may hold
  fds above it, so every decision is an exact membership test. The
  kernel keeps the two sets disjoint by never handing out an open
  number.
- `close`, `close_range`, `dup`, `dup2`, `dup3`, `fcntl`, `fchdir` and
  `getdents*` are trapped (`close` only for fds ≥ the base, via a filter
  predicate). Guest operations on a reserved fd behave as if it did not
  exist (`-EBADF`); `close` of one fakes success and leaves it open.
  `dup2`/`dup3` onto a reserved number are `-EBADF`; `F_DUPFD*` needs no
  guard.
- `close_range` is **emulated**: the handler walks `/proc/self/fd` and
  closes (or `F_SETFD`s, for `CLOSE_RANGE_CLOEXEC`) each guest fd in
  range, skipping ours. Re-issuing NR 436 is fatal on Android below
  API 34 (sigsys-handler.md §"Never emit a syscall newer than the oldest
  Android policy").
- `getdents64` on `/proc/<pid>/fd` and `/proc/<pid>/task/<tid>/fd` hides
  reserved fds, which is what lets glibc's `closefrom` fallback loop
  terminate.
- A number tawcroot stops using leaves the table before its fd is
  closed (`tawcroot_fd_forget_reserved`), or we would lie about a
  recycled guest descriptor.

This is a correctness requirement: a shell that runs
`close_range(3, ~0U, 0)` must not destroy the rootfs fd under the next
translated `openat`.

**Re-exec state handoff.** The exec handler writes the request into a
memfd (`include/exec_state.h`): a fixed versioned header,
then a string pool with the exec path, a zero hole the shebang argv
prefix is written back into, the final argv and envp back to back
(regions, so nothing caps argc/envc), and the extras — rootfs and
store host paths, every bind (src, dst, ro), the `/dev/shm` table, the
virtual identity, the probed ELF fd, and the guest's signal mask with
SIGSYS as a shadow bit. Writer and reader are the same binary, so there
is no back-compat; bump the version on any change. The memfd and the probed
ELF fd stay CLOEXEC until just before the `execveat`, so a sibling
thread's fork child does not carry them into its own exec. They are not
reserved fds: a sibling that closes or `dup2`s onto one in that window
still breaks the exec.

The re-exec argv is `[t0, "--exec-child", "<fd>", t1, t2, ...]`: the
title pieces `tN` size the kernel arg region to exactly the guest's
NUL-joined argv, so the loader can overwrite it in place before the jump
and `/proc/<pid>/cmdline` (and `comm`, via `PR_SET_NAME`) are
kernel-truthful (`include/proctitle.h`). `classify_entry` only reads
`argv[1]`/`argv[2]`. The re-exec envp is the guest's own envp array, so
`/proc/<pid>/environ` shows the guest environment; the state copy is
what the loader puts on the guest stack.

**Nothing per exec outlives a successful `execveat`.** A `CLONE_VM`
child (vfork, posix_spawn) execs in its parent's memory and never runs
again there, so the exec scratch slot is released before the re-exec,
the argv pointer array is on the handler stack, and every title piece
points into one static buffer of spaces. `dynamic_spawn_cleanup` checks
that 400 spawns leave `/proc/self/maps` unchanged.

**An exec maps nothing before the re-exec.** A guest may set
`RLIMIT_AS` below its current size before `execve` (glycin does, from
available RAM, before spawning `bwrap`); native exec only charges the
new mm. So the scratch comes from two static CAS-claimed slots
(an `mmap` only when both are busy, or leaked claimed into a fork
child), the state is `pwrite`n into the memfd from a small buffer, and
the title buffer is static. Checked by `exec_limits_match_kernel`'s
`glycin_as*` cases.

**Environment rule.** tawcroot never reads its own configuration from
`environ`. Internal state travels through the initial CLI or the
exec-state fd, which is what lets the guest environment pass through
verbatim.
