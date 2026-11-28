# tawcroot: exec via a symlink to /proc/self/exe misnames the new exe

`execve("/bin/selfexe")` with `/bin/selfexe -> /proc/self/exe` runs the
right binary (path translation substitutes the own-exe link), but the
new image's `readlink("/proc/self/exe")` is wrong: the `--exec-child`
recomputes its guest exe path from the exec path string
(`loader_exec.c` -> `tawcroot_set_guest_exe_path(st.path)`), and in the
fresh image `/proc/self/exe` resolves to libtawcroot, not the guest.

The literal spellings work only because `prepare()` (exec_handler.c)
swaps `/proc/self/exe` / `/proc/<own pid>/exe` (also reached as
`execveat(open("/proc/self"), "exe")`) for the stashed guest exe path
before anything else. That swap is therefore not redundant with
translation: without it a rootfs with no `/proc` bind gets `ENOENT` and
every spelling misnames the exe (`prod_rootfs_execve_proc_self_exe_*`).

Likely fix: ferry the canonical guest path of the opened exec fd
(`tawcroot_fd_to_guest_abs`) in exec_state for the child's exe path,
separate from the exec filename; then the swap can go. After a chroot
into a subdir the stashed guest exe path is also stale (old-view path).
