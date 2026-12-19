# tawcroot: /proc/self/exe is stale after a chroot

`readlink("/proc/self/exe")` answers the guest path stashed at exec
(`tawcroot_guest_exe_path`). An emulated chroot into a subdirectory
changes what that file is called, but the stash keeps the old-view path,
so the readlink and `execve("/proc/self/exe")` name the wrong file or
none until the next exec.

Likely fix: re-derive it in `chroot.c`'s view swap (stash the host path
and reverse-translate it in the new view; the kernel reports a path
outside the new root relative to the real one).
