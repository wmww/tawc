/* Mapper tests: map the test binary's own /proc/self/exe and check
 * /proc/self/maps — the kernel is the oracle for what the mmaps did.
 * Running guests end to end is test_exec_child / test_exec_via_handler.
 */

#include <cleat/test.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

#include "loader_elf.h"
#include "loader_map.h"

/* ------------- helpers ------------- */

/* Open + parse a binary from `path` into `img`. Returns the open fd
 * on success (caller closes), -1 on failure. */
static int open_and_parse(const char *path, struct tawc_loader_image *img)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return -1;
	static uint8_t pbuf[TAWC_LOADER_PHDR_MAX];
	if (tawc_loader_read_image(fd, 4096, pbuf, img) != 0) {
		close(fd); return -1;
	}
	return fd;
}

/* Walk /proc/self/maps and check that the [addr,end) range is fully
 * covered by mapping(s) with the given r/w/x perms. Returns 1 on
 * fully-covered, 0 otherwise.
 *
 * Tolerates splits across multiple adjacent entries: bionic on
 * aarch64 maps a PT_LOAD with filesz < memsz as TWO entries (a
 * file-backed prefix and an anon BSS suffix), which is fine as long
 * as both halves have the same perms and they're contiguous. Glibc
 * usually coalesces these into one — that's why the test was happy
 * on host but split on device. */
static int maps_check_range(uintptr_t addr, uintptr_t end, int want_r,
                            int want_w, int want_x)
{
	FILE *f = fopen("/proc/self/maps", "r");
	if (!f) return 0;
	char line[1024];
	uintptr_t covered_to = addr;
	while (covered_to < end && fgets(line, sizeof line, f)) {
		uintptr_t a, b;
		char r, w, x, p;
		if (sscanf(line, "%lx-%lx %c%c%c%c",
		           &a, &b, &r, &w, &x, &p) != 6) continue;
		/* Need an entry that starts at-or-before our cursor, ends
		 * after it, and matches perms. Adjacent same-perms entries
		 * extend the cursor; gaps or perms mismatches break out. */
		if (a > covered_to) break;          /* gap → not contiguous */
		if (b <= covered_to) continue;      /* entry ends before cursor */
		int gr = (r == 'r'), gw = (w == 'w'), gx = (x == 'x');
		if (gr != want_r || gw != want_w || gx != want_x) break;
		covered_to = b;
	}
	fclose(f);
	return covered_to >= end;
}

/* ------------- tests ------------- */

test(map_real_self_exe_dyn)
{
	struct tawc_loader_image img;
	int fd = open_and_parse("/proc/self/exe", &img);
	test_true(fd >= 0);
	test_int_eq(img.e_type, TAWC_ET_DYN);

	struct tawc_loader_placement pl;
	long rc = tawc_loader_map(&img, fd, &pl);
	test_int_eq(rc, 0);
	test_true(pl.base != 0);
	test_true(pl.entry == pl.base + img.e_entry);
	test_true(pl.phdr_addr != 0);
	test_int_eq(pl.phnum, img.e_phnum);
	test_int_eq(pl.phentsize, img.e_phentsize);

	/* Each PT_LOAD must have the right perms in /proc/self/maps. */
	for (unsigned i = 0; i < img.n_loads; i++) {
		uintptr_t a = pl.base + img.loads[i].vaddr_lo;
		uintptr_t b = pl.base + img.loads[i].vaddr_memhi;
		int want_r = !!(img.loads[i].prot & TAWC_LOADER_PROT_R);
		int want_w = !!(img.loads[i].prot & TAWC_LOADER_PROT_W);
		int want_x = !!(img.loads[i].prot & TAWC_LOADER_PROT_X);
		test_true(maps_check_range(a, b, want_r, want_w, want_x));
	}

	/* The first byte of the first PT_LOAD must equal "\x7fELF" — i.e.
	 * the file is actually mapped, not just reserved. */
	const uint8_t *p = (const uint8_t *)(pl.base + img.loads[0].vaddr_lo);
	test_int_eq(p[0], 0x7f);
	test_int_eq(p[1], 'E');
	test_int_eq(p[2], 'L');
	test_int_eq(p[3], 'F');

	/* AT_PHDR-pointed memory must contain the program-header table.
	 * The first phdr should be a PT_PHDR, PT_INTERP, or PT_LOAD —
	 * binutils ordering varies but it's always one of those. We just
	 * sanity-check the readability + a plausible p_type. */
	const tawc_elf64_phdr *phdrs = (const tawc_elf64_phdr *)pl.phdr_addr;
	uint32_t t0 = phdrs[0].p_type;
	test_true(t0 == TAWC_PT_PHDR || t0 == TAWC_PT_INTERP ||
	          t0 == TAWC_PT_LOAD);

	test_int_eq(munmap((void *)pl.base, img.addr_max), 0);
	close(fd);
}

/* An ET_DYN load bias honours the largest p_align, like the kernel's. */
test(map_dyn_bias_aligned_to_max_p_align)
{
	struct tawc_loader_image img;
	int fd = open_and_parse("/proc/self/exe", &img);
	test_true(fd >= 0);
	img.max_align = 1u << 21;
	struct tawc_loader_placement pl;
	test_int_eq((int)tawc_loader_map(&img, fd, &pl), 0);
	test_int_eq((int)(pl.base & ((1u << 21) - 1)), 0);
	test_int_eq(munmap((void *)pl.base, img.addr_max), 0);
	close(fd);
}

test(map_read_interp)
{
	struct tawc_loader_image img;
	int fd = open_and_parse("/proc/self/exe", &img);
	test_true(fd >= 0);
	test_int_eq(img.interp_present, 1);

	char interp[256];
	long rc = tawc_loader_read_interp(fd, &img, interp, sizeof interp);
	test_int_eq(rc, 0);
	/* The interp path should start with '/' and look like a dynamic
	 * linker. glibc: ld-2.x.so / ld-linux-x86-64.so.2; musl: ld-musl-*;
	 * Android bionic: /system/bin/linker[64]. */
	test_int_eq(interp[0], '/');
	test_true(strstr(interp, "ld-")    != nullptr ||
	          strstr(interp, "ld.so")  != nullptr ||
	          strstr(interp, "ld64")   != nullptr ||
	          strstr(interp, "linker") != nullptr);

	close(fd);
}

test(map_read_interp_static_returns_enoent)
{
	/* Synthesize an image with no PT_INTERP. */
	struct tawc_loader_image img;
	memset(&img, 0, sizeof img);
	img.interp_present = 0;

	char buf[64];
	test_int_eq((int)tawc_loader_read_interp(/*fd*/-1, &img, buf,
	                                         sizeof buf), -2 /* ENOENT */);
}
