# tawcroot — overview & scope

## Language: C, with cleat for tests only

Plain C, compiled with NDK clang for arm64-v8a and x86_64 (gcc for the
host test build). The production tawcroot binary has **no third-party deps**. It links
nothing but the kernel ABI: hand-rolled raw-syscall stubs, hand-rolled
io helpers (`tawc_io_*`), no libc, no cleat, no STC.

[cleat](https://codeberg.org/sphi/cleat) — Sophie's C library that
bundles a unit-test framework and wraps [STC](https://github.com/stclib/STC)'s
generic containers — is used **only by the test runner** (`build/tawcroot-<abi>/tests`, a
hosted-libc binary); cleat / STC code never runs inside
`libtawcroot.so` or `tawcroot-testhost`.

cleat lives in `./deps/cleat/`, pinned in `deps/deps.list` and
`.gitignore`d like the other deps; `build.sh` `dep_ensure`s it whenever
it builds `tests`. Production builds never reference it.

**Containers in production code:** if/when production needs a
container (bind table, BPF generator's program buffer, …), use
hand-rolled fixed-size C arrays / open-coded structures. The
constraints (`-static -nostdlib -ffreestanding`, non-PIE, no malloc,
no glibc) mean STC isn't reachable anyway. The bind table is built
once at init from a flat C array; the handler walks the array
directly. Anything that requires growing-on-demand allocation
belongs out-of-handler and out-of-production: extract a pure
function, test it under cleat, encode the result as a flat C array
in the runtime.

Why C, not C++ or Rust:
- **Rust** is the worst fit for the hot path. The SIGSYS handler
  must be async-signal-safe (no allocation, no unwinding, no Drop
  impls firing on shared state). Rust's hot-path subset is the
  tightest of the three — panics unwind into Drop, the whole
  handler ends up `unsafe`. We also get little of Rust's
  memory-safety value because we already trust the guest. Build
  overhead (cargo + cargo-ndk for one more `.so`) is real friction
  for something this self-contained.
- **C++** would give us nicer toys outside the handler (RAII,
  templates, `string_view`) but adds toolchain weight (libc++
  static-link, `-fno-exceptions -fno-rtti -fno-unwind-tables`,
  watching for hidden allocations / destructors crossing the
  handler boundary) for not much in return. Production tawcroot
  doesn't have a libc to begin with; the bits where C++ would help
  (test scaffolding) live in the cleat-orchestrator process anyway.
- **Plain C** is the simplest thing that works. C is the lingua
  franca of the bits we touch (signal handlers, asm stubs, kernel
  ABI, ELF parsing, BPF), it links cleanly with `-nostdlib`, and
  the things C is bad at (managed strings, regex, generic
  containers) we don't actually need *inside production* — the
  bind table is a flat array, paths are fixed-size buffers, the BPF
  program is a fixed `struct sock_filter[]`. Where we *do* want
  those niceties (test setup, BPF interpretation, table-driven unit
  tests), they live in the cleat test runner.

Constraints baked into the design:
- **Production binary (`libtawcroot.so` / host `tawcroot`):** no
  libc, no malloc, no cleat, no STC, no stdio, no third-party deps
  at all. `-static -nostdlib -nostartfiles -ffreestanding`, ET_EXEC at a
  fixed `--image-base`.
  All syscalls go through the raw stub in `arch/<arch>_stub.S`;
  all formatted output goes through `tawc_io_*`. The seccomp filter
  + handler structure relies on this — see §"Why non-PIE".
- **In the SIGSYS handler specifically:** no allocation, no stdio,
  nothing that takes a lock, no libc calls at all unless we have
  audited the generated code. PATH_MAX buffers come from a lock-free
  scratch pool (`path_scratch.h`), never the stack, which has a
  1 KiB-per-frame cap (sigsys-handler.md §"Handler stack budget"). The
  bind table is a flat C array built at init.
- **Testhost binary (`tawcroot-testhost`):** same constraints as
  production — it's the same `_start`, same raw-syscall stub, same
  filter, same handler. The only difference is `-DTAWCROOT_TESTHOST`
  routes argv-dispatch in `main.c` to `tawcroot_testhost_main()`
  (defined under `tawcroot/tests/testhost/src/`) or the testhost-only
  `--exec-via-handler`. cleat / STC are NOT linked
  here either; the smoke driver uses the same `tawc_io_*` helpers.
- **Cleat test runner (`tests`):** hosted libc binary, fully
  cleat-using. It forks the tawcroot binaries as subprocesses, and also
  links the production sources (with a hosted raw-syscall shim) to
  call handlers in-process (testing.md). This is the *only* place cleat
  / STC code ever runs in this project.
- Flags live in `tawcroot/Makefile` (`TAWC_CFLAGS`/`TAWC_LDFLAGS`;
  build-and-install.md). Android builds are stripped, with no global
  constructors or instrumentation; the host build adds trap-mode UBSan.
  Static linking is mandatory (no dynamic linker may run under the
  inherited filter before `_start`, seccomp-filter.md §"Approach A:
  re-exec into ourselves first"), and so is **non-PIE**
  (sigsys-handler.md §"Why non-PIE").

The "Language" decision is reviewable if the constraints that
produced it stop holding — e.g. we want real ADTs for syscall results
badly enough to pay for a runtime, or the no-libc/no-allocation rule
stops being what the handler needs. Codebase size on its own is not
the trigger; it only ever moves one way. The "C handler core"
decision is less reviewable — the handler shape is what it is.

## Why not just keep proot

Several reasons, all pulling in the same direction:

- **Perf, everywhere.** `notes/proot.md` covers proot's ~5–10× native
  cost on syscall-heavy work. systrap collapses each intercepted
  syscall from "tracee stops, tracer wakes, two `ptrace` syscalls,
  context switch back" to "kernel delivers SIGSYS in-thread, handler
  returns" — typically 1.5–3× native. This shows up as snappier
  shells, faster `pacman`, faster builds, less latency in
  syscall-heavy app paths (Firefox startup, font scans, GTK theme
  loads). It is not a single-workload optimization.
- **Fewer compat hacks.** In-process syscall emulation sidesteps
  several proot corners we currently work around or live with:
  the separate loader-extract binary and the tracer/tracee fork race
  documented in proot's bug tracker. Some compatibility behavior is
  still required — notably `/proc/self/exe` synthesis, hardlink
  emulation, and fake-root uid/stat behavior —
  but those become local syscall handlers rather than ptrace-era
  machinery. The handler runs in the tracee thread with full access
  to its saved registers, so a lot of proot's accidental complexity
  just isn't needed.
- **References, not ports.** Behaviour is checked against the kernel
  (`fs/binfmt_elf.c`, `fs/binfmt_script.c`), musl's
  `map_library` and glibc's startup, and `deps/proot/` for
  Android quirks, but no code is copied: proot is GPLv2 and its
  tracer/tracee architecture doesn't fit a single-process model.
- **A codebase we own.** proot is a vendored Termux fork of an
  upstream that doesn't fit Android well; its code quality is uneven
  and its architecture is shaped by ptrace constraints we don't
  share. A small, idiomatic C implementation built around the
  systrap model is easier to reason about, debug, and extend (e.g.
  if we later want better `/proc` synthesis, optional sandboxing, or
  binder-fd rewriting).
- **No surprise pessimization on hot paths.** ptrace traps *every*
  syscall the tracer asks to see; even with seccomp pre-filtering,
  there's a per-trap fixed cost. RET_TRAP only fires for the syscalls
  we handle (about a hundred numbers, several with argument
  predicates), and untrapped ones skip our filter entirely on 5.11+
  (seccomp-filter.md). There's no equivalent of "proot
  got slower because we taught it about a new syscall."

`pacman -Syu` is the most legible end-to-end benchmark (almost all
syscall-bound); `tawcroot/perf/` has the per-syscall micro-benchmarks
against native and proot (`results.md`).

## Designed for expansion

Scope is the proot-replacement envelope plus what workloads have needed:
path translation with binds and RO binds, fake-root identity and
`CAP_DAC_OVERRIDE` emulation, hardlink emulation (link-emulation.md),
`/proc/self/exe` and `/proc` shadows, `getcwd`/fd reverse translation,
`chroot(2)`, `/dev/shm`, netlink stubs, and the in-process ELF loader.
Add more on demand, not proactively (status.md §"Future work").

What keeps additions cheap:

- **Per-subsystem handler files** (`syscalls_fs.c` and its
  `syscalls_{stat,link,xattr,ioctl,legacy_x86}.c` siblings sharing
  `syscalls_fs_internal.h`, `syscalls_fd.c`, `exec_handler.c`,
  `syscalls_socket.c`, `syscalls_control.c`, `identity.c`, plus
  `chroot.c` / `shm.c` / `linkstore.c` / `rtnl_emu.c` /
  `proc_shadow.c` for the bigger features). Each has a
  `tawcroot_*_register()` that fills its dispatch slots.
- **The dispatch table is a fixed array indexed by syscall number**,
  `NULL` for unhandled. `tawcroot_dispatch_init` fills it at startup,
  and the BPF filter is generated from it (`tawcroot_dispatch_trap_list`
  plus per-number `tawcroot_dispatch_trap_if` predicates), so adding a
  syscall is one registration with no second list to keep in sync.
- **Path translation, ELF loading, bind lookup and metadata decoration
  are separate from dispatch**, so new policy drops in as a decoration
  on a handler, not a rewrite.

The bar for adding something is "is it needed for the workloads we
ship?"; the bar for a design decision is "would this make the
future-needed thing harder?"

## What it explicitly is not

- **Not a sandbox.** No security boundary. Like proot, the rewriter
  trusts the guest. The filter is a routing mechanism, not a
  containment one. Real isolation comes from Android's existing
  `untrusted_app` SELinux domain (which already wraps the whole app
  process).
- **Not a Linux ABI emulator.** Unlike gVisor's Sentry, the host
  kernel still implements almost every syscall. We rewrite arguments
  for syscalls that take rootfs-relative paths, synthesize the small
  fake-root identity surface TAWC needs, and fix up a few syscalls
  Android's stacked filter rejects. Everything else flows straight
  through.
- **Not a full userland-namespace replacement.** We do fake the
  small root identity surface that TAWC already depends on from
  proot's `-0`: `getuid`/`geteuid`/`getgid`/`getegid` report 0,
  `SO_PEERCRED` reports same-uid unix-socket peers as root (so
  peer-cred-authenticating servers like tmux/dbus accept guest
  clients; `SCM_CREDENTIALS` is deliberately not rewritten — see
  the handler comment in `syscalls_socket.c`), `stat`-family
  results are decorated to look root-owned where appropriate, and
  ownership-changing syscalls are treated as compatibility
  operations rather than real privilege changes. We
  do **not** provide pid namespaces, mount namespaces, user
  namespace semantics, or a general-purpose privilege model.

  **CAP_DAC_OVERRIDE is emulated, lazily.** The kernel sees the app
  uid on every real syscall, so a mode that denies the *owner* would
  deny the guest's "root" too — `chmod 555 /` then `mkdir /x` was
  EACCES. proot's `-0` fixed this by chmod-ing every path component
  wide before every path syscall; we do the same thing only on the
  error path. When a handler returns EACCES at virtual euid 0, the
  dispatch wrapper widens the app-owned inodes along the routes the
  translator recorded, re-runs the handler, and restores the old
  modes — so the guest keeps seeing the mode it set (`pacman -Qkk`,
  sudo's 0440 sudoers check, ssh StrictModes all stay clean). See
  path-translation.md §"DAC override" for the rules and limits.

  **The identity is cosmetic in both directions, and that matters
  for multi-user guests.** `set*id` writes a shadow struct
  (`identity.c`); the kernel still sees the app uid, so dropping to
  a guest "user" drops no actual authority — that process can still
  read and write every file in the rootfs, including other users'
  homes and `/etc/shadow`. `SO_PEERCRED` reports 0 for *every* peer
  whose kernel uid is ours, so peer-cred socket auth inside the
  guest authenticates everyone as root. And the shadow lives in
  process memory the guest shares, so it can be rewritten outright.
  Net: **a rootfs is a single security principal.** Guest-side user
  accounts are a compatibility feature, not a boundary. Anything
  that hands a shell to someone you would not give the whole rootfs
  to — sshd, `su` to a service account, a multi-user setup — is
  giving them the whole rootfs (and, via `ando` if enabled, the
  app's Android authority). Say so wherever such a workload is
  documented; do not describe guest uids as isolation.
- **Not a 32-bit emulator.** Android lp32 is being phased out and
  our distros are lp64 only. The seccomp filter `KILL_PROCESS`es
  any 32-bit personality syscall as defense-in-depth.
- **Not a tracer process.** We considered `SECCOMP_USER_NOTIF`
  (kernel delivers traps to a separate supervisor process via
  fd) and rejected it — that puts us back in proot's tracer/
  tracee model and loses the "single process, direct memory
  access, no marshalling" win. If signal-safety bites, the answer
  is "fix the signal-safety bug," not "switch architectures."

So the libhybris / GPU / binder story is unchanged: their ioctls reach
the host kernel untouched. (`ioctl` itself traps unconditionally for the
termios2 and netdevice fallbacks, so each one costs a SIGSYS round-trip
and is forwarded verbatim; see `syscalls_ioctl.c`.)

