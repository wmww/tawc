# ColorOS secureguard kills guest processes during install

wmww/tawc#36: on an Oppo Reno 12 5G (`CPH2625_16.0.2.400`, ColorOS 16)
a Debian sid install fails in `PKG_INSTALL`. ColorOS shows "Security
warning: An attempt by a malicious app to damage the system has been
stopped", and dpkg reports SIGKILLed children: apt's preinst exits with
137, and another process was killed earlier in the same run. The reporter
says proot fails the same way and closed-source proroot works.

apt's preinst is just `dpkg-maintscript-helper rm_conffile`, so the
trigger is how processes run under tawcroot, not anything Debian does.

## What kills it

OPlus kernels ship `oplus_secure_guard`(`_new`). Published source:
OnePlusOSS `android_kernel_modules_and_devicetree_oneplus_mt6993`, branch
`oneplus/mt6993_b_16.0_ace_6_ultra`, under
`vendor/oplus/kernel/secureguard/gki2.0/rootguard_new/`. Most of its
hooks only report to a userspace daemon over netlink, and that daemon
decides whether to kill and shows the dialog. The device's module may
differ from this source.

Checked against tawcroot:

- **Real uid/gid drop across a non-setuid syscall** (`oplus_root_hook.c`,
  kernel kill). Ruled out: tawcroot emulates identity
  (`src/identity.c`), so the kernel never sees a cred change.
- **setxattr burst** ("heapspray"). Ruled out: tawcroot only passes guest
  xattr calls through, and the hook was removed on newer kernels.
- **`execve_report`** (`oplus_exec_hook.c` / `do_execveat_common`
  kretprobe). The likely trigger. Every `execve` by a process whose own
  executable is under `/data` gets reported. Every guest exec under
  tawcroot is an `execveat` re-exec of `libtawcroot.so` from
  `/data/app/...`, so dpkg runs generate many of these reports.

Termux hit the same thing with proot (termux/termux-app#4219). Its
maintainers attribute it to exec from the app data dir, and Termux
avoids it by exec'ing through `/system/bin/linker64`. OnePlus relaxed
the check in Nov 2024 builds; ColorOS 16 has it again, or a stricter
version.

## Unconfirmed

We haven't seen the device's logs. We need the following from the
reporter or another OPlus device:

```
adb shell getprop ro.build.date
adb logcat -d -b all | grep -iE "kevent|secureguard|root_check|execve_report|heapspray"
```

## Options

- **linker64 trampoline.** Doesn't fit. tawcroot is a static non-PIE
  binary at a fixed base, and the inherited seccomp filter only allows
  syscalls from that base. A randomized linker64 would be killed by our
  own filter before tawcroot's handler is up.
- **Userspace exec.** No host exec for most guest execs; see
  `plans/tawcroot-userspace-exec.md`. vfork/`posix_spawn` and threaded
  callers still re-exec, so check how much that leaves before calling
  it a fix.
- **Better failure message.** Detect SIGKILLed install steps on OPlus
  devices and explain that ColorOS killed them, instead of showing
  "exit=100". Cheap, worth doing regardless.
