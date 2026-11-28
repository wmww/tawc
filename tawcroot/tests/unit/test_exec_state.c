/* exec_state format (tawcroot/src/exec_state.c): what the writer steps
 * produce reads back identically, and the reader rejects corruption.
 * The handler → re-exec → child path is test_exec_child /
 * test_exec_via_handler.
 */

#include <cleat/test.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "exec_state.h"
#include "exec_state_write.h"

static const char **split(const char *region, uint32_t n)
{
	const char **v = malloc((n + 1) * sizeof *v);
	tawcroot_exec_state_split(region, n, v);
	return v;
}

test(exec_state_roundtrip_with_extras)
{
	const char *argv[] = { "/bin/true", "alpha", "beta", NULL };
	const char *envp[] = { "PATH=/bin", "HOME=/root", NULL };
	const char *src[] = { "/host/a", "/host/b" };
	const char *dst[] = { "/a", "/b" };
	const unsigned char ro[] = { 0, 1 };
	const char *shm_names[] = { "moz-ipc-1", "media-buf" };
	const int shm_fds[] = { 1042, 1130 };
	tawc_identity id = { 0 };
	id.ruid = id.euid = id.suid = id.fsuid = 994;
	id.rgid = id.egid = id.sgid = id.fsgid = 994;
	id.ngroups = 2;
	id.groups[0] = 994;
	id.groups[1] = 5;
	tawcroot_exec_state_extras ex = {
		.exec_fd = 7, .rootfs_host = "/host/root", .store_host = "/s",
		.n_binds = 2, .bind_src = src, .bind_dst = dst, .bind_ro = ro,
		.root_ro = 1, .n_shm = 2, .shm_name = shm_names,
		.shm_fd = shm_fds, .identity = &id, .sigmask = 0x1234,
	};

	size_t need = tawcroot_exec_state_estimate_bytes("/bin/true", 3, argv,
	                                                 envp, &ex);
	uint8_t *buf = malloc(need);
	test_int_eq((int)tawcroot_exec_state_write(buf, need, "/bin/true", 3,
	                                           argv, envp, &ex),
	            (int)need);

	tawcroot_exec_state out;
	test_int_eq((int)tawcroot_exec_state_read(buf, need, &out), 0);
	test_str_eq(out.path, "/bin/true");
	test_int_eq((int)out.argc, 3);
	test_int_eq((int)out.envc, 2);
	test_int_eq((int)out.argv_bytes, 21);
	const char **av = split(out.argv_strings, out.argc);
	const char **ev = split(out.envp_strings, out.envc);
	test_str_eq(av[0], "/bin/true");
	test_str_eq(av[2], "beta");
	test_ptr_eq(av[3], NULL);
	test_str_eq(ev[1], "HOME=/root");
	test_ptr_eq(ev[2], NULL);
	test_int_eq(out.exec_fd, 7);
	test_str_eq(out.rootfs_host, "/host/root");
	test_str_eq(out.store_host, "/s");
	test_int_eq((int)out.n_binds, 2);
	test_str_eq(out.bind_src[1], "/host/b");
	test_str_eq(out.bind_dst[1], "/b");
	test_int_eq(out.bind_ro[0], 0);
	test_int_eq(out.bind_ro[1], 1);
	test_int_eq((int)out.root_ro, 1);
	test_int_eq((int)out.n_shm, 2);
	test_str_eq(out.shm_name[1], "media-buf");
	test_int_eq(out.shm_fd[0], 1042);
	test_int_eq(out.has_identity, 1);
	test_int_eq((int)out.identity.fsgid, 994);
	test_int_eq((int)out.identity.groups[1], 5);
	test_true(out.sigmask == 0x1234);
	free(av); free(ev); free(buf);
}

test(exec_state_minimal)
{
	const char *argv[] = { NULL };
	const char *envp[] = { NULL };
	uint8_t buf[2048];
	long w = tawcroot_exec_state_write(buf, sizeof buf, "/x", 0, argv,
	                                   envp, NULL);
	test_true(w > 0);
	tawcroot_exec_state out;
	test_int_eq((int)tawcroot_exec_state_read(buf, (size_t)w, &out), 0);
	test_int_eq((int)out.argc, 0);
	test_int_eq((int)out.envc, 0);
	test_int_eq(out.exec_fd, -1);
	test_ptr_eq(out.rootfs_host, NULL);
	test_int_eq(out.has_identity, 0);
}

test(exec_state_writer_limits)
{
	const char *argv[] = { "long-argument-name", NULL };
	const char *envp[] = { NULL };
	uint8_t small[sizeof(tawcroot_exec_state_header) + 8];
	test_int_eq((int)tawcroot_exec_state_write(small, sizeof small,
	                                           "/usr/bin/some-program",
	                                           1, argv, envp, NULL),
	            -28 /* ENOSPC */);

	const char *names[TAWCROOT_EXEC_STATE_MAX_SHM + 1];
	int fds[TAWCROOT_EXEC_STATE_MAX_SHM + 1];
	for (int i = 0; i < TAWCROOT_EXEC_STATE_MAX_SHM + 1; i++) {
		names[i] = "n";
		fds[i] = 1000 + i;
	}
	tawcroot_exec_state_extras ex = {
		.n_shm = TAWCROOT_EXEC_STATE_MAX_SHM + 1,
		.shm_name = names, .shm_fd = fds,
	};
	static uint8_t buf[16 * 1024];
	test_int_eq((int)tawcroot_exec_state_write(buf, sizeof buf, "/p", 1,
	                                           argv, envp, &ex),
	            -7 /* E2BIG */);
}

/* Every corruption the reader must refuse, one field at a time. */
test(exec_state_reader_rejects_corruption)
{
	enum {
		BAD_MAGIC, BAD_VERSION, TRUNCATED, PATH_OFF, ARGC_HIGH,
		ARGC_LOW, ENVC_ZERO, UNTERMINATED, ENVP_AT_END, ENVP_OVERFLOW,
		NGROUPS, BIND_OFF, N_CASES
	};
	const char *argv[] = { "p", "q", NULL };
	const char *envp[] = { "E=1", NULL };
	const char *src[] = { "/h" }, *dst[] = { "/g" };
	tawc_identity id = { .ngroups = 1 };
	tawcroot_exec_state_extras ex = {
		.n_binds = 1, .bind_src = src, .bind_dst = dst,
		.identity = &id,
	};
	for (int c = 0; c < N_CASES; c++) {
		uint8_t buf[4096];
		long w = tawcroot_exec_state_write(buf, sizeof buf, "/p", 2,
		                                   argv, envp, &ex);
		test_true(w > 0);
		size_t n = (size_t)w;
		tawcroot_exec_state out;
		test_int_eq((int)tawcroot_exec_state_read(buf, n, &out), 0);
		tawcroot_exec_state_header *h = (tawcroot_exec_state_header *)buf;
		switch (c) {
		case BAD_MAGIC:     h->magic = 0xdeadbeef; break;
		case BAD_VERSION:   h->version = 99; break;
		case TRUNCATED:     n = sizeof *h; break;
		case PATH_OFF:      h->path_off = h->string_bytes + 100; break;
		case ARGC_HIGH:     h->argc = 3; break;
		case ARGC_LOW:      h->argc = 1; break;
		case ENVC_ZERO:     h->envc = 0; break;
		/* "p\0q": the count matches only without the final NUL. */
		case UNTERMINATED:  h->argv_bytes -= 1; h->argc = 1; break;
		case ENVP_AT_END:   h->envp_off = h->string_bytes; break;
		case ENVP_OVERFLOW: h->envp_bytes = 0xfffffff0u; break;
		case NGROUPS:
			h->identity.ngroups = TAWC_IDENTITY_NGROUPS + 1;
			break;
		case BIND_OFF:      h->bind_src_off[0] = h->string_bytes; break;
		}
		test_int_eq((int)tawcroot_exec_state_read(buf, n, &out), -22);
	}
}
