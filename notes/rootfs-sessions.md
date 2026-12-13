# Rootfs session invariant

**Every entry into a rootfs must run in its own session/process group.**
This is the contract — true for all install methods (chroot, proot,
tawcroot). Each launch is logically a fresh job — like a fresh login
or a `cron` invocation — and must not inherit the launcher's job-control
context.

Consequences if violated:
- Daemons spawned inside (notably gpg-agent under `pacman-key`) inherit
  whatever signal mask / pgrp the launcher had, and misbehave: gpg-agent
  spins at 100% CPU in its main loop instead of cleanly daemonising.
- Controlling-tty inheritance (rare on Android, but the same model).

## Single Kotlin entry point

There is exactly one place that knows how to enter a rootfs:
[InstallationMethod.startInside]. All callers route here:

| Caller | Path |
|---|---|
| In-app installer (Installer pipeline) | `method.runInside` → `MethodRunHelper.runInside` → `method.startInside` |
| In-app launcher (AppsPane) | `UserRootfsSession.runInside` → `method.startInside` |
| In-app command runner (home ⋮ Run command, `RunCommandOp`) | `UserRootfsSession.startInside` → `method.startInside` |
| Host scripts (`rootfs-run.sh`, `run-integration-tests.sh`) | broker `RUNINSIDE` request → `UserRootfsSession.startInside` → `method.startInside` |
| Integration tests (`rootfs_run`, `rootfs_spawn`) | same broker path |

`startInside` upholds the session invariant — tawcroot's `-s` calls
`setsid()` itself; proot's spawn uses `/system/bin/setsid`; chroot's
`su` provides one implicitly. Not toybox `setsid` for tawcroot: 0.8.3–
0.8.5 (Android 11/12) `setpgid(0,0)`s first, so `setsid()` always
fails, it forks, and the parent exits 0 at once — the caller sees an
instant success and the orphaned guest is lost. `-w` would wait, but
Android 10's toybox 0.8.0 rejects it. proot (debug-only) still has
this on Android 11/12.
There is no other path that enters a rootfs.

There is no on-disk `enter.sh` for any method. All bind-table /
mount / env injection / chroot logic lives in Kotlin
(`TawcrootMethod`, `ProotMethod`, `ChrootMethod` +
`ChrootMounter.mountScript`, plus `RootfsEnv` for the in-rootfs env
applied via `/usr/bin/env -i`).

## Session bus

`SessionBus` gives each rootfs one D-Bus session bus at
`unix:path=/tmp/bus` (`$XDG_RUNTIME_DIR/bus`; `RootfsEnv` also exports
`DBUS_SESSION_BUS_ADDRESS`). Firefox needs it: a second launch hands off
to the running instance over D-Bus, and without a bus it reports
"already running, but is not responding". Settings → Compatibility →
"D-Bus session bus" (`Settings.sessionBus`, default on) gates it: off,
`ensure` does nothing and the address isn't exported, so scripts that
check for it start their own bus. A bus already running stays until
`stopIfIdle`.

- **Start:** `UserRootfsSession.startInside` (after taking its hold),
  terminal spawns (on a thread, after the tab took its hold) and remote
  access (`RemoteSession.start`, after its `Reason.Remote` hold; its
  logins get the address too) call `ensure`. The first call in an app process spawns `dbus-daemon --nofork
  --print-address=3` through `method.startInside` and waits up to 3 s for
  the address line (only the address reaches the app's pipe; activated
  services inherit /dev/null). A bus that already answers (one left by a previous
  app process) is adopted, not replaced: `GetConnectionUnixProcessID` on
  the bus driver names its pid. No `dbus-daemon` in the rootfs, or a bus
  that didn't come up: skipped, retried after a minute.
- **Identity:** the bus runs in its own session (`startInside` setsids),
  so the bus and the services it activates are the processes in that
  session id. The leader's start time is kept, so a later process that
  reuses its pid is not taken for the bus.
- **Stop:** the session service's stray watch does not count those
  processes. Once nothing else runs, `stopIfIdle` SIGKILLs the session
  before the service stops and deletes `/tmp/bus`. It never stops while
  a hold exists, and every spawn takes its hold before `ensure`. Exit
  kills it like any other guest; the next spawn starts a new one.
- **tawcroot:** GDBus authenticates by sending `SCM_CREDENTIALS`, which
  tawcroot rewrites from virtual root to the real ids
  ([tawcroot/path-translation.md](tawcroot/path-translation.md)).

## Wire protocol

The broker accepts a `RUNINSIDE <install-id>` header (optionally
followed by `CMD <command>`); see notes/exec-broker.md. The host
helper exposes this as `tawc-exec --in-rootfs <id> [-- CMD]`.

## Test cleanup

Integration test cleanup is app-side. The broker `test-init` action
uses `ProcessScanner.killAllInRootfs` for the selected install instead
of host pidfiles, PGID reads, `ps`, or `kill -- -PGID`.
