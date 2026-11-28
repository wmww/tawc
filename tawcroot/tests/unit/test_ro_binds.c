/* Read-only bind plumbing outside the translator: the openat
 * flags→intent classifier, the `-b src:dst:ro` spec parser and the
 * exec_state bind_ro/root_ro ferry. Enforcement itself is covered by
 * tests/hosted/test_path_translate.c and test_ro_binds.c. */

#include <cleat/test.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <fcntl.h>

#include "exec_state.h"
#include "exec_state_write.h"
#include "path.h"
#include "supervisor.h"
#include "syscalls_fs.h"
#include "tawcroot.h"

/* ----- openat flags→intent classifier ------------------------------ */

test(openat_intent_classifier_table)
{
	static const struct { int flags; tawcroot_path_intent want; } T[] = {
		{ O_RDONLY,                     TAWCROOT_PATH_INTENT_READ  },
		{ O_WRONLY,                     TAWCROOT_PATH_INTENT_WRITE },
		{ O_RDWR,                       TAWCROOT_PATH_INTENT_WRITE },
		{ O_ACCMODE,                    TAWCROOT_PATH_INTENT_WRITE }, /* accmode 3 fails closed */
		{ O_RDONLY | O_TRUNC,           TAWCROOT_PATH_INTENT_WRITE },
		{ O_RDONLY | O_CREAT,           TAWCROOT_PATH_INTENT_CREATE },
		{ O_RDONLY | O_CREAT | O_EXCL,  TAWCROOT_PATH_INTENT_CREATE },
		{ O_RDONLY | O_APPEND,          TAWCROOT_PATH_INTENT_READ  }, /* kernel allows RDONLY|APPEND on RO fs */
		{ O_RDONLY | O_NOFOLLOW,        TAWCROOT_PATH_INTENT_READ  },
		{ O_RDONLY | O_DIRECTORY,       TAWCROOT_PATH_INTENT_READ  },
		{ O_PATH,                       TAWCROOT_PATH_INTENT_READ  },
		{ O_PATH | O_RDWR,              TAWCROOT_PATH_INTENT_READ  }, /* kernel ignores accmode with O_PATH */
		{ O_PATH | O_CREAT,             TAWCROOT_PATH_INTENT_READ  },
		{ O_WRONLY | O_CREAT | O_TRUNC, TAWCROOT_PATH_INTENT_CREATE },
	};
	for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
		test_int_eq((int)tawcroot_openat_intent(T[i].flags),
			    (int)T[i].want);
	}
}

/* ----- -b spec parser ---------------------------------------------- */

test(parse_bind_spec_two_fields_is_rw)
{
	char src[64], dst[64];
	int ro = -1;
	test_int_eq(tawcroot_parse_bind_spec("/a:/b", src, sizeof src,
					     dst, sizeof dst, &ro), 0);
	test_str_eq(src, "/a");
	test_str_eq(dst, "/b");
	test_int_eq(ro, 0);
}

test(parse_bind_spec_ro_suffix)
{
	char src[64], dst[64];
	int ro = -1;
	test_int_eq(tawcroot_parse_bind_spec("/a:/b:ro", src, sizeof src,
					     dst, sizeof dst, &ro), 0);
	test_str_eq(src, "/a");
	test_str_eq(dst, "/b");
	test_int_eq(ro, 1);
}

test(parse_bind_spec_bad_third_field_rejected)
{
	char src[64], dst[64];
	int ro = -1;
	test_int_eq(tawcroot_parse_bind_spec("/a:/b:rw", src, sizeof src,
					     dst, sizeof dst, &ro), -22);
	test_int_eq(tawcroot_parse_bind_spec("/a:/b:", src, sizeof src,
					     dst, sizeof dst, &ro), -22);
	test_int_eq(tawcroot_parse_bind_spec("/a:/b:ro:x", src, sizeof src,
					     dst, sizeof dst, &ro), -22);
	test_int_eq(tawcroot_parse_bind_spec("/a:/b:RO", src, sizeof src,
					     dst, sizeof dst, &ro), -22);
}

test(parse_bind_spec_missing_dst_rejected)
{
	char src[64], dst[64];
	int ro = -1;
	test_int_eq(tawcroot_parse_bind_spec("/a", src, sizeof src,
					     dst, sizeof dst, &ro), -22);
	test_int_eq(tawcroot_parse_bind_spec("/a:", src, sizeof src,
					     dst, sizeof dst, &ro), -22);
}

/* ----- exec_state v6 ferry ----------------------------------------- */

test(exec_state_carries_bind_ro_and_root_ro)
{
	const char *argv[] = { "/bin/x", NULL };
	const char *envp[] = { NULL };
	const char *bind_src[] = { "/host/a", "/host/b" };
	const char *bind_dst[] = { "/a", "/b" };
	const unsigned char bind_ro[] = { 1, 0 };
	tawcroot_exec_state_extras ex = {
		.rootfs_host = "/host/root",
		.n_binds  = 2,
		.bind_src = bind_src,
		.bind_dst = bind_dst,
		.bind_ro  = bind_ro,
		.root_ro  = 1,
	};

	size_t need = tawcroot_exec_state_estimate_bytes("/bin/x", 1, argv,
							 envp, &ex);
	uint8_t *buf = malloc(need);
	test_nonnull(buf);
	long w = tawcroot_exec_state_write(buf, need, "/bin/x",
					   1, argv, envp, &ex);
	test_true(w > 0);

	tawcroot_exec_state out;
	test_int_eq((int)tawcroot_exec_state_read(buf, (size_t)w, &out), 0);
	test_int_eq((int)out.n_binds, 2);
	test_int_eq(out.bind_ro[0], 1);
	test_int_eq(out.bind_ro[1], 0);
	test_int_eq((int)out.root_ro, 1);
	free(buf);
}

test(exec_state_defaults_rw_without_flags)
{
	const char *argv[] = { "/bin/x", NULL };
	const char *envp[] = { NULL };
	const char *bind_src[] = { "/host/a" };
	const char *bind_dst[] = { "/a" };
	tawcroot_exec_state_extras ex = {
		.rootfs_host = "/host/root",
		.n_binds  = 1,
		.bind_src = bind_src,
		.bind_dst = bind_dst,
		/* bind_ro NULL, root_ro 0 */
	};

	size_t need = tawcroot_exec_state_estimate_bytes("/bin/x", 1, argv,
							 envp, &ex);
	uint8_t *buf = malloc(need);
	test_nonnull(buf);
	long w = tawcroot_exec_state_write(buf, need, "/bin/x",
					   1, argv, envp, &ex);
	test_true(w > 0);

	tawcroot_exec_state out;
	test_int_eq((int)tawcroot_exec_state_read(buf, (size_t)w, &out), 0);
	test_int_eq(out.bind_ro[0], 0);
	test_int_eq((int)out.root_ro, 0);
	free(buf);
}
