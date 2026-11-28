/* Rootfs syscall smoke: `tawcroot-testhost -r ROOTFS [-b SRC:DST[:ro]]...`.
 * Returns 0 when every case passed. See src/rootfs_smoke.c. */

#pragma once

int tawcroot_rootfs_smoke_main(int argc, char **argv);
