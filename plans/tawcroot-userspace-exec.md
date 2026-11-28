# tawcroot userspace exec

Handle a guest `execve` inside the trapping process, with no host
`execveat`: tear down the guest's address space and per-exec kernel
state by hand, keep tawcroot mapped, and jump into the existing loader.
The current re-exec path stays as the fallback for the cases this can't
cover.

**Status: plan, not started.**

## Why

- **Perf.** `fork_exec_wait` is the one benchmark where tawcroot loses
  to proot (408µs vs 380µs, native 165µs; `tawcroot/perf/results.md`).
  Each guest exec currently pays for a host exec of `libtawcroot.so`, a
  memfd state handoff, `supervisor_init` (rootfs/bind/store fds, shm
  table, dispatch init) and then the guest load. Userspace exec skips
  everything except the guest load. dpkg/apt, pacman hooks and
  configure scripts are exec-bound.
- **ColorOS kill (wmww/tawc#36,
  `issues/coloros-secureguard-kills-guest-processes.md`).** If the
  logs confirm the OPlus `execve_report` hook is the trigger, removing
  the kernel exec from the common path removes most of the events. This
  motivation only holds once the cause is confirmed. The perf case
  stands on its own.
- **It fits.** The loader (`loader_exec.c`, `loader_elf.c`) already
  maps guest ELFs, interpreters, shebang chains and builds the stack and
  auxv. tawcroot stays at its fixed base, so the seccomp PC allowlist is
  unaffected. That's what rules out exec'ing through
  `/system/bin/linker64`.

## Fast path vs fallback

Take the userspace path only when the process privately owns its mm
and has a single thread. Otherwise use today's re-exec.

- **Shared mm (vfork, `posix_spawn`, bare `CLONE_VM`).** The parent
  uses the same memory, so nothing can be unmapped. `clone` isn't
  trapped, so detect this without a trap. Keep a `MADV_WIPEONFORK` page
  holding the owner tgid:
  - 0 means this is a fresh fork child, so claim it.
  - `getpid()` means the mm is private.
  - Anything else means the mm is shared, so fall back.

  If `madvise` fails, the fast path is disabled. (Alternative:
  `kcmp(KCMP_VM)` against the parent, if Android's app seccomp policy
  allows it.)
- **More than one thread.** The kernel kills the sibling threads during
  exec. Reproducing that (tgkill plus waiting for the threads to exit)
  is possible but racy. Start by falling back when `/proc/self/task`
  has more than one entry. Revisit only if measurements show threaded
  exec'ers are common (unlikely: shells, dpkg, make).
- **Anything not yet modeled.** Fall back from any pre-teardown
  validation failure that the kernel would not have reported as an
  errno.

This means `posix_spawn` callers (glibc `system()`, Firefox, many
runtimes) keep the slow path. That's fine for perf. For #36 it may not
be enough. Measure how many execs fall back on a dpkg run before
judging it. Rewriting vfork into fork is a possible follow-up, but it
breaks glibc's `posix_spawn` error reporting through shared memory, so
it isn't part of this plan.

## Sequence

All of this runs in the `execve` SIGSYS handler.

1. **Validate (still returns errno).** Do what `prepare()` does today:
   copy the path, argv and envp out of guest memory (E2BIG/EFAULT
   rules), resolve the path, run `classify_loadable` and the shebang
   chain. In addition, open and parse the final ELF plus its `PT_INTERP`
   so that no load failure can happen after teardown. Copy argv/envp
   into a tawcroot-owned anon buffer; guest memory is about to go
   away.
2. **Switch stacks.** The handler frame may sit on a guest-owned
   altstack (`notes/tawcroot/sigsys-handler.md`, altstack section). Move
   to a tawcroot BSS exec stack before unmapping anything. Save the
   guest signal mask from `uc_sigmask`.
3. **Point of no return.** From here, any failure kills the process
   with SIGKILL, the way the kernel handles a failure after flushing the
   old image.
4. **Reset kernel per-exec state** (mirrors `begin_new_exec` and
   `flush_old_exec`):
   - close CLOEXEC fds (walk `/proc/self/fd` on a reserved fd, check
     `F_GETFD`, skip tawcroot's reserved range)
   - reset caught signal handlers to SIG_DFL, keeping ignored ones;
     update the shadow disposition state as well
   - drop the guest altstack and free its `sigalt.c` slot
   - `set_tid_address(NULL)` and `set_robust_list(NULL, len)`, after
     doing the robust-list walk the kernel does at exec
   - unregister rseq: trap `rseq` (once per thread, cheap) to record
     the area pointer, length and signature
   - delete POSIX timers: trap or track `timer_create` (itimers survive
     exec, so leave those)
   - detach SysV shm (`shm.c` already emulates it)
   - clear `mlockall(MCL_FUTURE)`
   - `PR_SET_NAME` to the new basename
5. **Tear down mappings.** Read `/proc/self/maps` and `munmap`
   everything except:
   - tawcroot's image, bss and data
   - tawcroot-owned mappings (needs a small registry, not
     name-matching: sigalt slab, linkstore, shm, the exec stack, the
     argv buffer)
   - `[vdso]` and `[vvar]`

   Shrink brk back to its original start.
6. **Update tawcroot state** that the re-exec rebuilds today: the
   guest exe path (`tawcroot_set_guest_exe_path`). Identity, rootfs
   view, cwd and binds carry over as they are. No `supervisor_init`.
7. **Load and jump.** Call the loader with the copied argv/envp. It
   builds the new stack and auxv. Restore the saved signal mask (the
   kernel keeps the mask and pending signals across exec), then branch
   to the entry point. A signal arriving between unmask and jump hits
   default dispositions, which matches post-exec semantics.

## Known divergences to handle or accept

- **`/proc/self/cmdline`.** `proctitle.c` rewrites the kernel argument
  region in place. Today the re-exec sizes that region to the guest
  argv. With userspace exec it stays sized to the first tawcroot
  command line, so long command lines get cut off. Options:
  - start tawcroot with a padded argv to reserve room (cheap, bounded)
  - have `proc_rewrite` synthesize the guest's own `/proc/self/cmdline`
    (doesn't help `ps` reading other processes)
- **`/proc/self/maps` and `/proc/self/exe`.** No change from today. exe
  is already synthesized.
- **ASLR.** The guest isn't re-randomized per exec. The loader's mmap
  hints decide placement; acceptable.
- **`/proc/<pid>/stat` start time, `AT_RANDOM`.** The loader already
  synthesizes auxv; check that `AT_RANDOM` gets fresh bytes each time.
- **The `exec_state` memfd path** is still needed for the fallback.
  Don't delete it.

## Code shape

- Split the loader. `tawcroot_loader_exec` currently assumes it runs
  post-`execveat` on a fresh process stack (`TAWCROOT_FRAME_CAP_EXEMPT`).
  Factor it into a validate/open step (usable before teardown, under the
  handler stack budget or on the exec stack) and a map-and-jump step.
- New `exec_inproc.c` holds the eligibility checks, the reset list and
  the teardown. `exec_handler.c` picks between that and the existing
  prepare/commit path.
- Environment kill switch (`TAWCROOT_EXEC=reexec`) so it can be
  bisected on device without a rebuild.

## Tests

- tawcroot handler/integration tests, run on the host and on the device,
  covering both paths (force each with the kill switch):
  - CLOEXEC vs inherited fds
  - signal dispositions: caught→default, ignored stays, mask and
    pending signals preserved
  - altstack dropped
  - rseq: a glibc guest exec'ing a glibc guest, repeatedly
  - POSIX timer gone, itimer kept
  - robust futex list
  - shebang chains
  - `/proc/self/{exe,cmdline,comm}`
  - exec failure after validation can't happen; errno before it
  - deep exec chains (bash → env → sh → exec …) for leaked mappings:
    compare `/proc/self/maps` against a fresh start
- Fallback coverage: vfork/`posix_spawn` and a threaded exec'er must
  take the re-exec path and still pass.
- Integration: a full Debian and Arch install plus the usecase tests
  with the fast path on.

## Measurement

- Before starting: run `fork_exec_wait` on the phone (the current
  numbers are host only) and time a fixed dpkg/pacman workload.
- After: the same numbers, plus a count of fast-path vs fallback execs
  on that workload (a debug counter, not production logging).

## Done when

The fast path is the default, the tests above pass on host and device,
exec perf is measured and recorded in `tawcroot/perf/results.md`, the
notes (`architecture.md`, `seccomp-filter.md` "execve handling") describe
both paths, and #36 is either fixed or shown to need more than this.
