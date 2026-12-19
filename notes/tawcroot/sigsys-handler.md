# tawcroot — SIGSYS handler

## SIGSYS handler

Every syscall the filter `RET_TRAP`s lands in `sigsys_handler`
(`src/handler.c`), in the trapping thread, with all signals masked:

1. `si_code != SYS_SECCOMP` (a guest-raised SIGSYS) → exit 159; there
   is no syscall frame to answer.
2. Read nr + six args from the saved registers (`tawcroot_arch_read_args`).
3. `tawc_sigalt_ensure`: a thread's first trap gives it a fallback
   altstack (§"Handler stack budget").
4. `tawcroot_dispatch_call` (`src/rescue.c`): table lookup, run the
   handler; on `-EACCES` at virtual euid 0, retry with the DAC-override
   rescue (path-translation.md §"DAC override").
5. Write the return value into the saved return register; sigreturn
   resumes the guest after its `syscall`/`svc`. A handler that rewound
   or handed the call off (§"Blocking calls") returns
   `TAWCROOT_RV_RESUMED` and the frame is left as it set it up.

Before dispatch, a trap from `tawcroot_handoff_marker_ret` finishes a
handoff, and a trap without our `RET_DATA` tag (only Android's filter
trapped) is `-ENOSYS`.

The table (`src/dispatch.c`) is a flat array indexed by syscall number,
filled once at init by the per-file `*_register` functions; the filter's
trap set is read from the same table (seccomp-filter.md). An empty slot
returns `-ENOSYS`, never aborts: Android's stacked filter can trap
numbers we never asked for (TRAP beats ALLOW across stacked filters),
and `-ENOSYS` is what programs already handle as "fall back".

The handler is installed with `SA_SIGINFO | SA_RESTORER | SA_ONSTACK`,
`sa_mask` = all signals, and our own `rt_sigreturn` trampoline (x86_64
requires `SA_RESTORER`). The full mask matters: a guest handler
interrupting us mid-handler would trap with SIGSYS blocked, which kills
the process (bash's SIGCHLD handler during our `rt_sigprocmask`, in
pacman-key).

### Guest memory access

Guest pointers are in our address space but untrusted. A bad path
pointer, unterminated string or bad output buffer must yield the
kernel's `-EFAULT`/`-ENAMETOOLONG`, not crash tawcroot inside the
handler. So every guest access goes through `tawc_copy_from_guest`,
`tawc_copy_string_from_guest` and `tawc_copy_to_guest`
(`src/usercopy.c`), which issue `process_vm_readv`/`process_vm_writev`
against the current tid: the kernel validates the address and returns
`-EFAULT` without a SIGSEGV. Never `memcpy`/`strlen` a guest pointer.
The tid is re-read per call (a fork child or new thread has its own).

`process_vm_*` against self always passes the ptrace access check
(same thread group) and Android's app policy allows it, so there is no
fallback: `tawcroot_supervisor_init` exits 92 if the probe fails. On a
host, `-EPERM` means a container seccomp profile (Docker's default);
the hosted harness aborts with one message. A SIGSEGV-fixup copy path
was rejected — it would mean owning guest SIGSEGV, which JITs use. If a
fallback is ever needed, prefer the pipe trick (`write(pipe, src, n)`
validates and reports partial counts).

### Reading and writing the saved registers

`include/arch.h` → `include/arch/{x86_64,aarch64}.h`, header-only:
`tawcroot_arch_read_args`, `tawcroot_arch_write_return`,
`tawcroot_arch_sp`, `tawcroot_arch_resume_pc`.

- x86_64 (`uc_mcontext.gregs`): nr in RAX; args RDI RSI RDX R10 R8 R9;
  return RAX; PC RIP.
- aarch64 (`uc_mcontext.regs[]`): nr in x8; args x0–x5; return x0.

Both are needed (phones are aarch64, the emulator x86_64). 32-bit
personalities are not handled: TAWC is lp64 only, and the filter
refuses x32 numbers (seccomp-filter.md).

### Issuing host syscalls from the handler

tawcroot is freestanding (`-nostdlib`, own `_start`); every host
syscall goes through one hand-written stub, `src/arch/<arch>_stub.S`,
so the filter can allow exactly one instruction address. Three labels:

- `tawcroot_raw_syscall` — C-callable, shifts SysV args into syscall
  registers (`TAWC_RAW(...)` in `include/raw_sys.h`).
- `tawcroot_raw_syscall_insn` — on the `syscall`/`svc` itself.
- `tawcroot_raw_syscall_ret` — the instruction after it.

The kernel reports the **post-syscall PC** in both
`seccomp_data.instruction_pointer` and `si_call_addr` (it is
`pt_regs->ip`, already advanced), so the filter allows
`instruction_pointer == &tawcroot_raw_syscall_ret`, not `_insn`
(`src/filter.c`, `src/filter_build.c`, compared as two 32-bit halves).
Any other syscall site is guest code and goes through the trap table.
The symbols are `.hidden`. `tawcroot_raw_syscall_off_stack` reuses the
same `syscall`/`svc` with SP moved off the current altstack (used by
`sigaltstack` and `exit`, §"Handler stack budget").

The contract is pinned by the foundation smoke
(`tests/handler/test_foundation_smoke.c` → `tests/testhost/src/smoke.c`):
stub-IP allowed vs inline-asm trapped, `si_call_addr` and resume PC
checked, every raw syscall the handler and `--exec-child` bootstrap use
issued under the filter, and the trap contract re-run after the
self-`execveat`. Our allowlist only bypasses our own filter; Android's
stacked zygote filter still applies to the stub — next section.

### Never emit a syscall newer than the oldest Android policy

A nested SIGSYS is fatal and silent. SIGSYS is blocked while the handler
runs, so if a raw syscall the handler issues is itself `RET_TRAP`ped by
Android's filter, the kernel force-kills the process — no log, no core.

Rule: **a handler may only issue syscall numbers every supported Android
policy allows.** The app filter comes from bionic's syscall list at the
device's API level, so "in bionic at our minSdk" is the test, not "in
the kernel"; seccomp runs before the kernel's unknown-syscall check.
Init code before `tawcroot_install_handler` is stricter still: there
an Android trap is a plain kill, so anything that might trap (a
feature probe of a new syscall) must come after the install.

Instances:

- `close_range` (NR 436, bionic API 34): emulated over
  `/proc/self/fd` (`handle_close_range`, `src/syscalls_fd.c`), falling
  back to a loop bounded by `RLIMIT_NOFILE` without `/proc`. Re-issuing
  it killed every gpg spawn on an Android 11 device (wmww/tawc#14).
- `faccessat2` (NR 439): answered with `faccessat`; nonzero flags get
  `-ENOSYS` so libc runs its own `AT_EACCESS`/`AT_SYMLINK_NOFOLLOW`
  emulation (`src/syscalls_fs.c`).
- `openat2`, `clone3`, `fchmodat2`, `io_uring_*`: trapped and `-ENOSYS`
  (`tawcroot_deny_enosys`), so libc falls back to the older call we do
  handle. For `clone3` this only works because Android traps or errnos
  it rather than killing.
- x86_64 legacy NRs (`dup2`, `poll`, `select`, `epoll_wait`, `pipe`,
  `getpgrp`, `time`, `alarm`, …): lp32-only in bionic's allowlist, so
  Android traps them; the handler issues the modern sibling
  (`src/syscalls_legacy_x86.c`, `dup2` in `syscalls_fd.c`, the rest in
  `syscalls_control.c`).

Coverage: the synthesized Android filter
(`tests/handler/androidfilter/wrap.c`) `RET_TRAP`s openat2, faccessat2,
clone3, close_range and (with `--include-legacy-x86_64`) the legacy
NRs, so a handler that re-emits one kills the testhost run. The prodenv
layer (`tests/integration/tests/tawcroot_prodenv.rs`) checks the real
policy of whatever API the target runs.

### Why non-PIE

The filter bakes `&tawcroot_raw_syscall_ret` in as a literal. Filters
are inherited across `execve` and can't be removed, only stacked, and
TRAP beats ALLOW. When a guest execs, the handler re-execs tawcroot
(`--exec-child`) under the inherited filter; with PIE the stub would
move, the old filter would trap the new stub's syscalls, and no new
filter could override that. So tawcroot links `-static` at a fixed
`--image-base` and the Makefile checks the result is ET_EXEC with its
entry just above the base: the stub is at the same address in every
re-exec, and `--exec-child` **never installs a filter** — it only
reinstalls the handler (reset by `execve`) and rebuilds the rootfs/bind
state from the exec state.

Bases (Makefile `BASE`): `0x2000000000` aarch64, `0x40000000` x86_64,
`0x10000000` host. On x86_64 non-PIE code uses the small code model's
32-bit absolute relocations, so the image must sit below 2 GiB; 1 GiB
clears the classic `0x400000` ET_EXEC base and is far below where guest
`ld.so` lands. lld wants `--image-base`, not `-Ttext-segment`. No ASLR
for tawcroot itself: it is not a security boundary (overview.md), and
the guest can read `/proc/self/maps` anyway.

Future: `PR_SET_SYSCALL_USER_DISPATCH` (5.11+) allows a PC *range*
outside seccomp's stacking rules and would permit PIE; not usable while
5.4 devices are supported.

### Threading and `vfork` invariants

Handlers run concurrently, one per trapping thread, each on its own
stack, and a `vfork`/`CLONE_VM` child runs them in its parent's memory.
Rules:

- **Per-call state is stack-local** or in a per-call slot
  (`path_scratch.c`, CAS-acquired; exec's static slots).
- **Core view globals** (rootfs fd, rootfs host path, bind table,
  well-known-link memo) are written at supervisor init and otherwise
  only by the `chroot` handler. There is no cached guest cwd:
  `AT_FDCWD` paths derive from the kernel cwd via raw `getcwd`.
- **chroot race.** `handle_chroot` (`src/chroot.c`) swaps the view in
  a sequence-lock write section (path.c); every reader outside path.c
  goes through a path.c accessor that retries across it (translation,
  `tawcroot_view_snapshot` for exec, `tawcroot_view_rootfs_fd`, ...),
  so a thread sees the old view or the new one. The old root fd stays
  reserved because another thread may be mid-translation on it. A fork
  child of a write in progress rolls the view back (path.c).
- **Other mutable process-wide state** must be lock-free and
  handler-safe: the identity and the guest's SIGSYS action are under
  one seqlock pattern (`include/seqlock.h`); the reserved-fd table, the
  per-thread SIGSYS-blocked shadow, rescue slots and altstack slots are
  fixed-size arrays claimed by CAS. Never add a plain mutable global a
  handler reads while another thread can write it.
- **Per-thread entries keyed by tid** must not outlive a `CLONE_VM`
  child's exec, which never runs cleanup in the shared memory: the exec
  path restores and releases rescue state and clears the child's
  blocked-shadow entry before its commit `execveat`; altstack slots are
  found from the kernel's view of `ss_sp`, not the tid
  (`src/sigalt.c` lists its bounded leaks). Pinned by
  `tests/integration/test_spawn_cleanup.c`.
- No libc with hidden state (there is no libc; see below).

### Guest signal/seccomp control

tawcroot owns SIGSYS and the seccomp stack. A guest that installs a
SIGSYS handler, blocks SIGSYS, or stacks a filter would break tawcroot
with ordinary syscalls, so `src/syscalls_control.c` virtualizes them:

- **`rt_sigaction(SIGSYS)`**: reads and writes hit a process-wide
  shadow (`src/signal_shadow.c`); the kernel disposition stays ours,
  whatever the guest sets (`SIG_DFL`, `SIG_IGN`, a handler).
- **`rt_sigaction(other)`**: forwarded with SIGSYS cleared from
  `sa_mask`; a per-signal bitmap ORs it back into `oldact` readback. A
  guest handler running with SIGSYS really blocked is killed by its
  first trapped syscall — OpenSSL-style SIGILL probes run with a full
  mask and `siglongjmp` into a trapped `rt_sigprocmask`.
- **`rt_sigprocmask`**: SIGSYS is stripped from the new mask and kept
  in a per-thread shadow that readback ORs in. The change is written to
  `uc->uc_sigmask`, not issued: sigreturn restores the mask from there,
  so a real `rt_sigprocmask` inside the handler would be undone.
- **`execve`**: the guest's mask (with the shadow SIGSYS bit) travels
  in the exec state, and `--exec-child` restores it after reinstalling
  the handler; the real mask never holds SIGSYS. The top-level entry
  starts with an empty mask instead, because the JVM that spawns us
  blocks SIGCHLD/SIGPIPE/SIGSYS and later daemons would inherit that.
- **`sigaltstack`**: virtualized; §"Handler stack budget".
- **`exit`**: trapped to drop the thread's blocked-shadow entry and
  altstack slot before the tid can be reused.
- **`seccomp(SET_MODE_*)` / `prctl(PR_SET_SECCOMP)`**: fake-accept.
  Arguments get the kernel's `EFAULT`/`EINVAL` shapes (NULL-fprog
  probes must still see `-EFAULT`; the insn array is checked for
  readability, not verified), then nothing is installed and 0 is
  returned. A real stacked filter could kill our stub or pre-empt our
  traps; `-EPERM` broke sshd, which treats sandbox failure as fatal
  since openssh-portable `7ab700f170`. `SECCOMP_FILTER_FLAG_NEW_LISTENER`
  is still `-EPERM` (we can't mint a notif fd). Read-only ops
  (`SECCOMP_GET_ACTION_AVAIL`, …) and `PR_GET_SECCOMP` (truthfully 2)
  pass through.

Coverage: hosted `tests/hosted/test_control_handlers.c` and the testhost
rootfs smoke (real SIGSYS delivery) check path translation still works
after `SIG_DFL`, blocking SIGSYS, and a guest filter install.

### Why the handler is async-signal-safe

The binary has no libc: `-nostdlib -ffreestanding`, own `_start`, every
syscall raw through the stub, raw syscalls return `-errno` (no `errno`).
Nothing in the handler allocates, locks, or uses stdio; shared state
follows the rules above. Flags keep compiler-inserted runtime
dependencies out (`-fno-stack-protector`, no unwind tables; aarch64
`-mno-outline-atomics` because `-nostdlib` drops compiler-rt). The host
build adds trap-mode UBSan, which needs no runtime. This matters
because guest glibc and `ld.so` are loaded into the same address space
by our own loader.

`SA_NODEFER` is off and `sa_mask` is full, so a stub syscall that
wrongly traps (say a broken IP allowlist) is a clean kill rather than
unbounded handler recursion.

Diagnostics (`tawc_io_*`, `src/io.c`) go to fd 2, never stdout: guest
stdout is often captured by `$(...)`.

### Handler stack budget

SIGSYS is `SA_ONSTACK`, so the handler runs:

- **on the thread's sigaltstack, when it has one.** This is what makes
  Go work: goroutine stacks start at 2 KiB, but every M has a 32 KiB
  altstack. Without `SA_ONSTACK`, traps wrote ~6 KiB below goroutine
  stacks and killed every Go program in the GC (GitHub issue #6).
- **otherwise on the thread's own stack** — only ever for a thread's
  first trap, because that trap claims a fallback slot (below). The
  supported floor is a 16 KiB thread stack, pinned by
  `static_small_stack_open_argv1`.

Measured on the OnePlus 9 (no SVE): a trapped `getpid` writes ~4.7 KiB
below SP, a path-resolving `openat` ~6.2 KiB — ~4.5 KiB kernel
`rt_sigframe` (more with SVE / x86 xsave) plus ~1.4 KiB of handler.

**Altstack virtualization** (`src/sigalt.c`, `include/sigalt.h`):

- A guest altstack under `TAWC_SIGALT_MIN` (12 KiB aarch64, 8 KiB
  x86_64 — common `SIGSTKSZ` values pass) is replaced by a 16 KiB slot
  from a 256-slot BSS slab; readback reports the guest's own
  `ss_sp`/`ss_size`. Slab exhausted → the guest's stack is used as-is.
- A thread with no altstack (never set, or `SS_DISABLE`) holds a
  *fallback* slot that reads back as `SS_DISABLE`; the handler claims
  one at a thread's first trap. Reason: musl's detached-thread exit
  unmaps the stack SP is on and then calls `exit(2)` (trapped), and
  Rust threads disable + unmap their altstack before exiting; a frame
  pushed onto that dead stack is a forced SIGSEGV. Pinned by
  `static_unmapped_stack_exit`. Side effect: a guest `SA_ONSTACK`
  handler on such a thread runs on the 16 KiB fallback.
- A slot replaced while our frame still sits on it is retired and
  freed at the thread's next `sigaltstack` or `exit`. `SS_AUTODISARM`
  is carried onto a substituted slot.
- `sigaltstack` can't be forwarded from the handler (the kernel EPERMs
  while on the altstack), and editing `uc->uc_stack` for sigreturn is
  dropped by x86_64 kernels when the handler ran on the altstack. So
  `handle_sigaltstack` replicates `do_sigaltstack`'s validation (guest
  SP decides on-stack-ness) and issues the call through
  `tawcroot_raw_syscall_off_stack` with SP on a static slot, setting
  `uc_stack` to match. `exit(2)` uses the same path, and its slot
  release is the last store before the exit instruction.
- Pinned by `static_sigaltstack{,_small}_open_argv1`,
  `static_sigaltstack_swap_argv1` and `tests/unit/test_sigalt.c`.

**Frame cap.** Every production object builds with
`-Wframe-larger-than=1024 -Werror` (Makefile `TAWC_CFLAGS`). Rules
(`include/stack_budget.h`):

- `PATH_MAX`-sized or guest-sized buffers come from the
  `path_scratch.c` pool (128 slots × 4 × 4 KiB, CAS acquire).
- Fixed buffers under ~256 bytes may live on the stack.
- Recursion keeps per-level frames minimal; the deepest is exec's
  shebang classification (`classify_loadable`, depth ≤
  `TAWC_SHEBANG_MAX_DEPTH` = 5), whose line buffers live in the exec
  scratch.
- Larger per-call staging goes in a CAS-claimed slot, never plain
  statics (concurrent handlers, shared `CLONE_VM` memory): exec claims
  one of two static `struct exec_scratch` slots (a per-call mapping when
  both are busy; static so a guest-lowered `RLIMIT_AS` can't fail it);
  argv/envp are `pwrite`n into the state memfd. The slot is released
  before the re-exec, which a vfork child never returns from
  (architecture.md §"Re-exec state handoff").
- Code that never runs on a guest stack (supervisor init, filter
  install, the loader before the jump) may opt out with
  `TAWCROOT_FRAME_CAP_EXEMPT`. Never anything reachable from dispatch.

The testhost build passes `-Wno-frame-larger-than` for its drivers; the
production objects are the gate.

### Handler coding conventions

- **Fetch once.** A handler copies the guest path at most once
  (`tawcroot_fs_fetch_path`), classifies intercepts (`/dev/shm`,
  `/proc` shadows, `/proc/self/exe`) on that copy, and translates the
  same bytes (`tawcroot_fs_translate_local`). Re-reading the guest
  pointer would let a racing thread swap the string. Handlers without
  intercepts use `tawcroot_fs_translate_at` (fetch + translate).
- **`struct fs_path`** (`include/syscalls_fs_internal.h`) is the
  translation result: `{fd, is_root, ro, path}`. Pass `fd` and
  `tawcroot_fs_arg(&t)` (`"."` for a root, so the kernel itself answers
  `EEXIST`/`EBUSY`/`EISDIR` on `/` or a bind root) to the `*at` call.
- **Legacy x86_64 syscalls are `via_at` shims** that rebuild the args
  and call the modern handler (nr preserved for nr-sensitive handlers).
- **Bounded strings** via `tawc_str_append`, `tawc_str_append_dec`,
  `tawc_str_copy`, `tawc_proc_fd_path` (`include/io.h`).
- **Trapped-and-denied** syscalls register `tawcroot_deny_enosys` or
  `tawcroot_deny_eperm` with the reason at the registration site.
- **No unbounded waits in the handler** (§"Blocking calls"): a call
  that can wait on another process, peer or device is untrapped,
  rewound or handed off; `test_blocking_audit.c` lists the rest.
- **`/proc` shadows** live in `src/proc_shadow.c`: a new shadow file is
  one classifier kind, one synthesizer and one line in
  `tawcroot_proc_shadow_open`. Open, access and the stat pipeline all
  classify through `tawcroot_fs_proc_shadow`, and stat
  answers come from the kind, never by building the content. Every kind
  that opens must also stat; `hosted_proc_shadow_open_stat_lockstep`
  enforces it.

### Blocking calls

The handler runs with every signal masked, so a call it completes
itself can't be interrupted, stopped or cancelled; and a guest wait mask
holding SIGSYS would let a handler run with our trap blocked, which the
kernel turns into a kill (wmww/tawc#27). Two invariants:

1. **The handler never waits on another process, peer or device.** A
   call that can wait without bound runs in guest context, with the
   guest's mask and stack, so the kernel's own EINTR, restart,
   stop/continue, nesting and `siglongjmp` semantics apply.
2. **No guest sigset with SIGSYS set becomes a blocked set in the
   kernel** (`rt_sigprocmask`, `sa_mask` and every wait mask).

Waits bounded by the kernel or by another handler's critical section
(page cache, `/proc` reads, the link store lock, the broker's reply)
stay in the handler. `tests/unit/test_blocking_audit.c` counts every
raw syscall in `src/` that can wait, per file, against an audited list
with each one's reason; a new one fails until it moves to guest context
or is justified there.

Three mechanisms, simplest first (`src/resume.c`, `include/resume.h`):

- **Don't trap it.** Filter predicates (seccomp-filter.md) keep calls
  the handler has nothing to do for off it: `fcntl` traps only for
  reserved fds and the seal commands, `ioctl` only for its table,
  `accept4` not at all (its peer address is the kernel's, like
  `recvfrom`'s; `getpeername` still reverse-translates).
- **Rewind.** For `ppoll`, `pselect6`, `epoll_pwait{,2}`,
  `rt_sigsuspend` and `io_pgetevents` (`syscalls_wait.c`), which trap
  only for a non-NULL mask (or `{mask, size}` pack) pointer outside
  `g_masks`: the handler copies the mask, clears SIGSYS, points the
  argument register at an entry of the immutable, deduplicated table
  and moves the PC back onto the guest's own syscall instruction
  (seccomp's rollback already restored the number and first argument).
  The guest re-executes its call at its own PC, which the filter now
  allows, so cancellation works natively too. **Register rule:** only
  argument registers within the call's arity change, and only to point
  at memory equal to the guest's but for SIGSYS; the table page is
  read-only except while an entry is appended. A full table (127
  masks) or an unreadable instruction falls back to a handoff.
- **Handoff.** For calls that need a post phase or rewritten memory:
  the handler claims a slot (tawcroot memory, never the guest stack —
  a native syscall writes nothing below SP, and Go guarantees only
  ~128 bytes there), saves the guest's registers and arguments in it,
  loads the call into the syscall registers and the slot's token into
  a spare register (r12 / x9), and points the PC at
  `tawcroot_handoff_insn` in the stub, a second allowlisted IP. The
  call runs there in guest context; restarts rewind onto the same
  instruction. Then a marker (`getuid`, which the filter traps
  unconditionally, from an IP it doesn't allow) traps back, and
  `tawcroot_handoff_finish` restores the registers, runs the post
  phase (which may chain another handoff) and returns the result at
  the guest's resume PC.

Handoff users: x86 legacy `poll`/`select`/`epoll_wait`/`pause`/`accept`
(as `ppoll`/`pselect6`/`epoll_pwait`/`ppoll`/`accept4`; `select`'s post
phase writes the remaining time back), `connect`/`sendto`/`sendmsg` on
blocking sockets without `MSG_DONTWAIT` (translated address in the
slot's scratch; a tier-3 parent fd is kept in `sock_parents`), opens of
FIFOs and char devices other than memory devices (one `fstatat` probe
per eligible open), termios2 sets (drains; SIGTTOU for background
jobs), `fcntl` lock waits on guest fds above the floor, fork-like
`clone` (ipc-broker.md) and the SysV waits.

Rules:

- **Nothing tawcroot owns lives across the wait but the slot.** A
  guest handler may `siglongjmp` away, fork or exit the thread during
  the call. An abandoned slot is bounded: at most 8 per thread (the
  oldest goes; legitimate nesting, a handler interrupting a wait
  making a blocking call itself, is shallow), and slots of exited
  threads are reclaimed when the 256-slot pool runs out. A fork child
  adopts the forking thread's slots and drops the others'.
- **No slot** (pool exhausted) or a **DAC-override rescue** in
  progress (its widened modes last only while the handler runs): calls
  with side effects complete in the handler as before; pure waits
  return `-EINTR`, which a wait may always do. A handed-off call that
  fails `-EACCES` at virtual euid 0 is re-run through the rescue from
  its post phase.
- **Stacked filter:** our TRAPs carry `TAWCROOT_TRAP_DATA` in
  `si_errno`; a trap without it only came from Android's filter, which
  would trap the call from our stub too, so it gets `-ENOSYS` — that
  also stops a rewound or handed-off call Android traps from looping.

Divergence inherent to handoffs: during the wait, the guest's async
handlers see a tawcroot PC and registers, so `pthread_cancel` of a
thread blocked in a handed-off call (glibc ≥ 2.41 and musl act only
when the PC is inside their syscall bridge) acts when the call
returns. Rewound and untrapped calls don't have it.
