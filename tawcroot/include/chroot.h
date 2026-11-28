/* chroot(2) emulation.
 *
 * Real chroot needs CAP_SYS_CHROOT, which the app sandbox lacks, and
 * pacman 6.x chroots unconditionally before every scriptlet. We swap
 * tawcroot's root view instead (rootfs fd + host path, the bind table,
 * the well-known-symlink memo, the RO bit); the kernel root is
 * unchanged. pivot_root stays -EPERM (syscalls_control.c). See
 * notes/tawcroot/path-translation.md §"chroot emulation".
 */

#pragma once

/* Register the chroot dispatch entry (from tawcroot_dispatch_init). */
void tawcroot_chroot_register(void);
