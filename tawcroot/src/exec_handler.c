/* Guest execve/execveat. See include/exec_handler.h.
 *
 * Async-signal-safe; uses raw_sys.h for every syscall. */

#include <stddef.h>
#include <stdint.h>

/* Before <ucontext.h> (arch.h): once glibc's headers define __GLIBC__,
 * <linux/stat.h> hides S_ISDIR and friends. */
#include "tawc_uapi.h"

#include "arch.h"
#include "dispatch.h"
#include "errno_neg.h"
#include "exec_handler.h"
#include "exec_state.h"
#include "identity.h"
#include "io.h"
#include "linkstore.h"
#include "loader_elf.h"
#include "loader_exec.h"
#include "loader_map.h"
#include "path.h"
#include "proc_shadow.h"
#include "raw_sys.h"
#include "rescue.h"
#include "shm.h"
#include "signal_shadow.h"
#include "syscalls_fs.h"
#include "tawc_string.h"
#include "usercopy.h"

#define MiB (1024u * 1024u)
/* include/uapi/linux/limits.h ARG_MAX: the budget floor. */
#define KERNEL_ARG_MAX   (128u * 1024u)
#define RLIMIT_STACK_RES 3
#define HDR              sizeof(tawcroot_exec_state_header)
/* getname() rejects PATH_MAX; a dirfd-joined path may be longer. */
#define EXEC_PATH_MAX    4096
#define RESOLVED_MAX     (16 * 1024)
#define SIGSYS_BIT       (1ULL << (31 - 1))

_Static_assert(TAWCROOT_EXEC_STATE_MAX_BINDS == TAWCROOT_MAX_BINDS,
               "exec_state must carry every bind");
_Static_assert(TAWCROOT_EXEC_STATE_MAX_SHM == TAWCROOT_SHM_MAX,
               "exec_state must carry every shm entry");

/* Everything prepare() stages, in a slot claimed per exec (handlers
 * run concurrently on several threads, and a CLONE_VM child shares our
 * memory). The slots are static so an exec maps nothing new: a guest
 * may lower RLIMIT_AS below its current size before execve (glycin
 * does), which native execve doesn't care about. A vfork child's
 * successful execveat never returns to clean up in the memory it
 * shares with its parent, so the slot is released before commit. */
struct exec_scratch {
	char path[EXEC_PATH_MAX];
	char resolved[RESOLVED_MAX];
	/* Pointer arrays and strings, so the walks don't evict each
	 * other's page. */
	struct tawc_guest_reader ptr_reader;
	struct tawc_guest_reader str_reader;
	struct tawc_loader_image img;
	uint8_t pbuf[TAWC_LOADER_PHDR_MAX];
	char interp[EXEC_PATH_MAX];
	char shebang[TAWC_SHEBANG_MAX_DEPTH + 1][TAWC_SHEBANG_BUF];
	struct { const char *interp, *arg; } sb[TAWC_SHEBANG_MAX_DEPTH + 1];
	int n_sb;
	const char   *bind_src[TAWCROOT_MAX_BINDS];
	const char   *bind_dst[TAWCROOT_MAX_BINDS];
	unsigned char bind_ro[TAWCROOT_MAX_BINDS];
	struct tawcroot_view_snap view;
	char          shm_name[TAWCROOT_SHM_MAX][TAWCROOT_SHM_NAME_MAX + 1];
	const char   *shm_name_ptr[TAWCROOT_SHM_MAX];
	int           shm_fd[TAWCROOT_SHM_MAX];
	tawcroot_exec_state_header hdr;
	/* Buffered writes to the state memfd: out[0] lands at out_off. */
	int           out_fd;
	size_t        out_off, out_n;
	uint8_t       out[4096];
};

/* Two slots: an exec on each of two threads (or vfork children) at
 * once. Past that, and for slots a fork child inherited claimed from
 * its parent's other threads, a per-call mapping. */
#define EXEC_SLOTS 2
static struct exec_scratch g_slot[EXEC_SLOTS];
static uint8_t g_slot_busy[EXEC_SLOTS];

/* A prepared exec: the state memfd (complete), the guest argv
 * size commit pads the re-exec's arg region to, and what the re-exec
 * is charged for besides. */
struct exec_prep {
	int     exec_fd;  /* the ELF to load, O_CLOEXEC until commit */
	int     mfd;
	size_t  argv_bytes;
	size_t  envc, envp_bytes;
	size_t  limit;    /* arg_budget() */
};

static void *anon_map(size_t len)
{
	long m = tawc_mmap((void *)0, len,
	                   TAWC_MM_PROT_READ | TAWC_MM_PROT_WRITE,
	                   TAWC_MM_MAP_PRIVATE | TAWC_MM_MAP_ANON, -1, 0);
	return tawc_loader_mmap_is_err((uintptr_t)m) ? (void *)0
	                                             : (void *)(uintptr_t)m;
}

static struct exec_scratch *scratch_get(void)
{
	struct exec_scratch *s = (struct exec_scratch *)0;
	for (int i = 0; i < EXEC_SLOTS && !s; i++) {
		uint8_t z = 0;
		if (__atomic_compare_exchange_n(&g_slot_busy[i], &z, 1, 0,
		                                __ATOMIC_ACQUIRE,
		                                __ATOMIC_RELAXED))
			s = &g_slot[i];
	}
	if (!s) s = (struct exec_scratch *)anon_map(sizeof *s);
	/* A reused slot's readers still cache an old exec's pages. */
	if (s) s->ptr_reader.len = s->str_reader.len = 0;
	return s;
}

static void scratch_put(struct exec_scratch *s)
{
	uintptr_t off = (uintptr_t)s - (uintptr_t)g_slot;
	if (off < sizeof g_slot)
		__atomic_store_n(&g_slot_busy[off / sizeof *s], 0,
		                 __ATOMIC_RELEASE);
	else
		(void)tawc_munmap(s, sizeof *s);
}

/* MAX_ARG_STRLEN: 32 pages, NUL included. */
static size_t max_arg_strlen(void)
{
	return 32 * tawcroot_host_page_size();
}

/* fs/exec.c bprm_stack_limits: the argv+envp budget, read fresh from
 * RLIMIT_STACK on every exec (tawcroot passes it straight through). */
static size_t arg_budget(void)
{
	struct { unsigned long long cur, max; } rl;
	size_t limit = 6 * MiB;   /* _STK_LIM / 4 * 3 */
	if (tawc_getrlimit64(RLIMIT_STACK_RES, &rl) == 0 && rl.cur / 4 < limit)
		limit = (size_t)(rl.cur / 4);
	return limit < KERNEL_ARG_MAX ? KERNEL_ARG_MAX : limit;
}

/* Open an exec target in the view. A view or bind root comes back
 * EISDIR, which execve reports as EACCES like any directory. */
static long exec_open(const char *path)
{
	long fd = tawcroot_open_in_view(path);
	return fd == TAWC_EISDIR ? TAWC_EACCES : fd;
}

/* execve(2)'s file checks: non-regular files (directories included)
 * and, with `need_x`, files with no execute bit at all are EACCES. */
static long check_regular(int fd, int need_x)
{
	struct statx stx;
	long sr = tawc_statx(fd, "", AT_EMPTY_PATH, STATX_TYPE | STATX_MODE,
	                     &stx);
	if (sr < 0) return sr;
	if (!S_ISREG(stx.stx_mode)) return TAWC_EACCES;
	if (need_x && (stx.stx_mode & (S_IXUSR | S_IXGRP | S_IXOTH)) == 0)
		return TAWC_EACCES;
	return 0;
}

/* A noexec mount is EACCES (path_noexec), not a PROT_EXEC mmap
 * failure after commit. Applied to what the loader maps; scripts
 * are only read. */
static long check_exec_mount(int fd)
{
	struct {
		long f_type, f_bsize, f_blocks, f_bfree, f_bavail, f_files;
		long f_ffree;
		int  f_fsid[2];
		long f_namelen, f_frsize, f_flags, f_spare[4];
	} sfs;
	long r = TAWC_RAW(TAWC_SYS_fstatfs, fd, (long)&sfs, 0, 0, 0, 0);
	if (r < 0) return 0;  /* no answer: let the mmap decide */
	return (sfs.f_flags & 8 /* ST_NOEXEC */) ? TAWC_EACCES : 0;
}

/* Read `fd` as an ELF the loader can map for this machine. */
static long probe_elf(struct exec_scratch *s, int fd)
{
	long r = tawc_loader_read_image(fd, tawcroot_host_page_size(),
	                                s->pbuf, &s->img);
	if (r < 0 || s->img.e_machine != TAWC_EM_HOST) return TAWC_ENOEXEC;
	return check_exec_mount(fd);
}

/* The file must be an ELF the loader can run, with its PT_INTERP, as
 * binfmt_elf would check them: bad headers are ENOEXEC (a shell then
 * falls back to `sh file`), a missing ld.so is ENOENT. */
static long classify_elf(struct exec_scratch *s, int fd)
{
	long r = probe_elf(s, fd);
	if (r < 0 || !s->img.interp_present) return r;
	r = tawc_loader_read_interp(fd, &s->img, s->interp, sizeof s->interp);
	if (r < 0) return r;
	long ld = exec_open(s->interp);
	if (ld < 0) return ld;
	r = check_regular((int)ld, 0);
	if (r == 0) r = probe_elf(s, (int)ld);
	/* The loader maps ld.so as a plain ET_DYN. */
	if (r == 0 && (s->img.e_type != TAWC_ET_DYN || s->img.interp_present))
		r = TAWC_ENOEXEC;
	tawc_close((int)ld);
	return r;
}

static long shebang_read(int fd, char *line, const char **interp,
                         const char **arg)
{
	long n = tawc_pread64(fd, line, TAWC_SHEBANG_BUF, 0);
	if (n < 2) return TAWC_ENOEXEC;
	return tawc_shebang_parse(line, (size_t)n, interp, arg);
}

/* Walk the "#!" chain from *fdp like binfmt_script, before the
 * execveat point of no return: anything the loader would only find
 * post-commit kills the caller instead of returning an errno. On
 * return *fdp is the last file opened (the caller closes it); on
 * success it is the ELF to load, and s->sb[0..n_sb) the levels. Each
 * level drops argv[0] and adds the script path, the interpreter and
 * its argument; the kernel charges those against the same budget, so
 * a near-limit script exec is E2BIG. `left` is the budget after the
 * caller's strings, `argv0_bytes` the argv[0] being replaced. */
static long classify_loadable(struct exec_scratch *s, int *fdp,
                              size_t left, size_t argv0_bytes,
                              size_t path_bytes)
{
	s->n_sb = 0;
	for (int depth = 0;; depth++) {
		if (depth > TAWC_SHEBANG_MAX_DEPTH) return TAWC_ELOOP;
		uint8_t magic[2];
		long n = tawc_pread64(*fdp, magic, 2, 0);
		if (n < 0) return n;
		if (n < 2 || !(magic[0] == '#' && magic[1] == '!'))
			return classify_elf(s, *fdp);

		const char *interp, *sarg;
		long pe = shebang_read(*fdp, s->shebang[depth], &interp, &sarg);
		if (pe < 0) return pe;
		s->sb[depth].interp = interp;
		s->sb[depth].arg    = sarg;
		s->n_sb = depth + 1;
		size_t add = tawc_strlen(interp) + 1 +
		             (sarg ? tawc_strlen(sarg) + 1 : 0);
		/* Level 0 swaps argv[0] for the path; deeper levels swap the
		 * previous interpreter for itself. */
		if (depth == 0) {
			left += argv0_bytes;
			if (left < path_bytes) return TAWC_E2BIG;
			left -= path_bytes;
		}
		if (left < add) return TAWC_E2BIG;
		left -= add;

		/* The kernel opens "" as the cwd: a directory, so EACCES. */
		if (!*interp) return TAWC_EACCES;
		long ifd = exec_open(interp);
		if (ifd < 0) return ifd;
		tawc_close(*fdp);
		*fdp = (int)ifd;
		long ck = check_regular(*fdp, 1);
		if (ck < 0) return ck;
	}
}

static long out_flush(struct exec_scratch *s)
{
	for (size_t done = 0; done < s->out_n;) {
		long w = tawc_pwrite64(s->out_fd, s->out + done,
		                       s->out_n - done,
		                       (long)(s->out_off + done));
		if (w < 0) return w;
		if (w == 0) return TAWC_ENOMEM;
		done += (size_t)w;
	}
	s->out_off += s->out_n;
	s->out_n = 0;
	return 0;
}

static long out_put(struct exec_scratch *s, const void *p, size_t n)
{
	const uint8_t *b = (const uint8_t *)p;
	while (n > 0) {
		if (s->out_n == sizeof s->out) {
			long r = out_flush(s);
			if (r < 0) return r;
		}
		size_t k = sizeof s->out - s->out_n;
		if (k > n) k = n;
		memcpy(s->out + s->out_n, b, k);
		s->out_n += k; b += k; n -= k;
	}
	return 0;
}

static long out_emit(void *ctx, const char *str, size_t n)
{
	return out_put((struct exec_scratch *)ctx, str, n);
}

static size_t out_pos(const struct exec_scratch *s)
{
	return s->out_off + s->out_n;
}

/* Later writes land at `off` (a hole past EOF reads as zeros). */
static long out_seek(struct exec_scratch *s, size_t off)
{
	long r = out_flush(s);
	s->out_off = off;
	return r;
}

/* Count a guest pointer array (NULL = empty). Stops with -E2BIG past
 * `max` entries — the pointers alone would already blow the budget. */
static long count_array(struct tawc_guest_reader *rd,
                        const char *const *arr, size_t max, size_t *out)
{
	size_t n = 0;
	if (arr) {
		for (;;) {
			uintptr_t p;
			if (tawc_guest_read(rd, &p, sizeof p, &arr[n]) < 0)
				return TAWC_EFAULT;
			if (!p) break;
			if (++n > max) return TAWC_E2BIG;
		}
	}
	*out = n;
	return 0;
}

/* Copy n guest strings from `arr` to the state, charging each (NUL
 * included) against *left. *first is the first one's size. */
static long collect_strings(struct exec_scratch *s, const char *const *arr,
                            size_t n, size_t *left, size_t *first)
{
	size_t smax = max_arg_strlen();
	for (size_t i = 0; i < n; i++) {
		uintptr_t p;
		if (tawc_guest_read(&s->ptr_reader, &p, sizeof p, &arr[i]) < 0)
			return TAWC_EFAULT;
		/* NULL here means the guest rewrote its array mid-exec. */
		if (!p) return TAWC_EFAULT;
		size_t lim = smax < *left ? smax : *left;
		size_t len = 0;
		for (;;) {
			if (len == lim) return TAWC_E2BIG;
			size_t av;
			const unsigned char *seg = tawc_guest_peek(
				&s->str_reader, (const char *)p + len, &av);
			if (!seg) return TAWC_EFAULT;
			if (av > lim - len) av = lim - len;
			size_t k = 0;
			while (k < av && seg[k]) k++;
			int end = k < av;
			k += (size_t)end;
			long r = out_put(s, seg, k);
			if (r < 0) return r;
			len += k;
			if (end) break;
		}
		*left -= len;
		if (i == 0) *first = len;
	}
	return 0;
}

/* Room left in front of argv[1] for binfmt_script's argv prefix: the
 * path plus one interpreter line (interp and arg) per level. */
static size_t shebang_gap(size_t path_bytes)
{
	return path_bytes + (TAWC_SHEBANG_MAX_DEPTH + 1) *
	                    (TAWC_SHEBANG_BUF + 1);
}

/* Replace the collected argv[0] (`argv0_bytes` at *argv_off, with
 * shebang_gap() of hole before it) with binfmt_script's prefix
 * [i_n-1, a_n-1, ..., i_0, a_0, path], moving *argv_off back. Sets the
 * argv byte and count deltas. */
static long splice_shebang_argv(struct exec_scratch *s, size_t *argv_off,
                                size_t argv0_bytes, const char *path,
                                long *bytes_delta, uint32_t *argc_delta)
{
	size_t path_bytes = tawc_strlen(path) + 1;
	size_t pre = path_bytes;
	uint32_t k = 0;
	for (int d = 0; d < s->n_sb; d++) {
		pre += tawc_strlen(s->sb[d].interp) + 1;
		k++;
		if (s->sb[d].arg) { pre += tawc_strlen(s->sb[d].arg) + 1; k++; }
	}
	if (pre > shebang_gap(path_bytes) + argv0_bytes) return TAWC_E2BIG;
	size_t end = out_pos(s);
	size_t at = *argv_off + argv0_bytes - pre;
	long r = out_seek(s, at);
	for (int d = s->n_sb - 1; d >= 0 && r == 0; d--) {
		r = out_emit(s, s->sb[d].interp,
		             tawc_strlen(s->sb[d].interp) + 1);
		if (r == 0 && s->sb[d].arg)
			r = out_emit(s, s->sb[d].arg,
			             tawc_strlen(s->sb[d].arg) + 1);
	}
	if (r == 0) r = out_put(s, path, path_bytes);
	if (r == 0) r = out_seek(s, end);
	if (r < 0) return r;
	*argv_off    = at;
	*bytes_delta = (long)pre - (long)argv0_bytes;
	*argc_delta  = k;
	return 0;
}

/* Validate the target and serialize the exec request, mirroring
 * execve(2)'s checks and errno order: open + probe the file, then
 * argv/envp against the kernel's limits (fs/exec.c: each string at
 * most MAX_ARG_STRLEN; pointers plus every string within
 * bprm_stack_limits), then the binary format (ENOEXEC, interpreter
 * errors, post-shebang E2BIG). `path` is the untranslated guest path;
 * argv/envp are guest pointer arrays (NULL = empty). */
static long prepare(struct exec_scratch *s, const char *path,
                    int empty_path_fd, const char *const *argv,
                    const char *const *envp, uint64_t sigmask,
                    struct exec_prep *prep)
{
	/* execve("/proc/self/exe") names libtawcroot.so to the kernel;
	 * re-exec the guest binary instead, as readlinkat reports it.
	 * busybox's standalone shell runs most applets this way. Not
	 * left to translation: the child derives its exe from this path
	 * (issues/tawcroot-exec-via-proc-self-exe-symlink.md). */
	if (tawcroot_guest_exe_path_len > 0 && tawcroot_is_proc_self_exe(path))
		path = tawcroot_guest_exe_path;

	/* (1) Like the kernel, lookup and permission errors win over
	 * E2BIG. */
	long probe = exec_open(path);
	/* fexecve of a file with no path in the view (a memfd, an
	 * unlinked file): exec the fd itself, named /dev/fd/N like the
	 * kernel's bprm->filename. */
	if (probe == TAWC_ENOENT && empty_path_fd >= 0) {
		char proc[32];
		long pn = tawc_proc_fd_path(proc, sizeof proc, empty_path_fd, 0);
		if (pn < 0) return pn;
		probe = tawc_openat(AT_FDCWD, proc, O_RDONLY | O_CLOEXEC, 0);
		size_t pos = 0;
		s->path[0] = 0;
		long ar = tawc_str_append(s->path, sizeof s->path, &pos,
		                          "/dev/fd/");
		if (!ar) ar = tawc_str_append_dec(s->path, sizeof s->path,
		                                  &pos, empty_path_fd);
		if (ar < 0 && probe >= 0) { tawc_close((int)probe); probe = ar; }
		path = s->path;
	}
	if (probe < 0) return probe;
	long r = check_regular((int)probe, 1);
	if (r < 0) { tawc_close((int)probe); return r; }

	/* (2) Count, then check the pointer budget (bprm_stack_limits). */
	size_t limit = arg_budget();
	size_t argc = 0, envc = 0;
	r = count_array(&s->ptr_reader, argv, limit / sizeof(void *), &argc);
	if (r == 0)
		r = count_array(&s->ptr_reader, envp, limit / sizeof(void *),
		                &envc);
	if (r < 0) { tawc_close((int)probe); return r; }
	size_t ptrs = ((argc ? argc : 1) + envc) * sizeof(void *);
	size_t path_bytes = tawc_strlen(path) + 1;
	/* Strings budget: the exec filename and, for argc == 0, the ""
	 * the kernel substitutes as argv[0] are charged too. */
	size_t charged = path_bytes + (argc ? 0 : 1);
	if (limit <= ptrs || limit - ptrs < charged) {
		tawc_close((int)probe);
		return TAWC_E2BIG;
	}
	size_t left = limit - ptrs - charged;

	/* (3) Stream into a memfd through pwrite: no mapping, so this
	 * needs no address space. CLOEXEC until commit, like exec_fd: a
	 * sibling thread's fork child must not inherit it. Layout: header
	 * (written last), path, a hole for a shebang prefix, argv, envp,
	 * extras. */
	long mfd = tawc_memfd_create("tawcroot-exec-state", MFD_CLOEXEC);
	if (mfd < 0) { tawc_close((int)probe); return mfd; }
	s->out_fd = (int)mfd;
	s->out_off = HDR;
	s->out_n = 0;
	tawcroot_exec_state_init(&s->hdr);
	r = out_put(s, path, path_bytes);
	size_t argv_off = HDR + path_bytes + shebang_gap(path_bytes);
	if (r == 0) r = out_seek(s, argv_off);
	size_t argv0_bytes = 1, envp0;
	if (r == 0) r = collect_strings(s, argv, argc, &left, &argv0_bytes);
	/* argc 0 runs as argv {""}, as since Linux 5.18. */
	if (r == 0 && argc == 0) { r = out_put(s, "", 1); argc = 1; }
	size_t argv_bytes = out_pos(s) - argv_off;
	if (r == 0) r = collect_strings(s, envp, envc, &left, &envp0);
	size_t envp_bytes = out_pos(s) - argv_off - argv_bytes;

	/* (4) Binary format, after the size checks like the kernel's
	 * search_binary_handler; then the argv the loader installs. */
	int fd = (int)probe;
	if (r == 0) {
		r = classify_loadable(s, &fd, left, argv0_bytes, path_bytes);
		long bd = 0;
		uint32_t ad = 0;
		if (r == 0 && s->n_sb > 0)
			r = splice_shebang_argv(s, &argv_off, argv0_bytes, path,
			                        &bd, &ad);
		argv_bytes = (size_t)((long)argv_bytes + bd);
		argc += ad;
	}

	/* (5) Per-process state --exec-child re-establishes: identity,
	 * signal mask and, in rootfs mode, the view (rootfs, binds, shm,
	 * linkstore). */
	tawc_identity ident_snap;
	tawcroot_identity_get(&ident_snap);
	tawcroot_exec_state_extras extras = {
		.exec_fd  = fd,
		.identity = &ident_snap,
		.sigmask  = sigmask,
	};

	/* One consistent copy: a chroot racing on another thread must not
	 * hand the child a mix of two views. */
	tawcroot_view_snapshot(&s->view);
	if (s->view.host_len > 0) {
		extras.rootfs_host = s->view.host;
		/* The original store path: after a guest chroot the rootfs
		 * is no longer the store's sibling. */
		extras.store_host = tawcroot_store_host_path_len > 0
			? tawcroot_store_host_path : (const char *)0;
		/* Binds a guest chroot deactivated are dropped. */
		uint32_t nb = (uint32_t)s->view.n_binds;
		for (uint32_t i = 0; i < nb; i++) {
			s->bind_src[i] = s->view.binds[i].src;
			s->bind_dst[i] = s->view.binds[i].dst;
			s->bind_ro[i]  = (unsigned char)
				s->view.binds[i].read_only;
		}
		extras.n_binds  = nb;
		extras.bind_src = s->bind_src;
		extras.bind_dst = s->bind_dst;
		extras.bind_ro  = s->bind_ro;
		extras.root_ro  = (uint32_t)s->view.root_ro;

		/* The shm memfds are non-CLOEXEC: the child re-registers
		 * the same fd numbers. */
		size_t shm_n = tawcroot_shm_export_all(s->shm_name, s->shm_fd,
		                                       TAWCROOT_SHM_MAX);
		for (size_t i = 0; i < shm_n; i++)
			s->shm_name_ptr[i] = s->shm_name[i];
		extras.n_shm    = (uint32_t)shm_n;
		extras.shm_name = s->shm_name_ptr;
		extras.shm_fd   = s->shm_fd;
	}

	if (r == 0) {
		tawcroot_exec_state_set_args(&s->hdr, argv_off, (uint32_t)argc,
		                             argv_bytes, (uint32_t)envc,
		                             envp_bytes);
		size_t len = out_pos(s);
		r = tawcroot_exec_state_put_extras(&s->hdr, &len, &extras,
		                                   out_emit, s);
	}
	if (r == 0) r = out_seek(s, 0);
	if (r == 0) r = out_put(s, &s->hdr, sizeof s->hdr);
	if (r == 0) r = out_flush(s);
	if (r < 0) {
		tawc_close(s->out_fd);
		tawc_close(fd);
		return r;
	}
	prep->exec_fd    = fd;
	prep->mfd        = s->out_fd;
	prep->argv_bytes = argv_bytes;
	prep->envc       = envc;
	prep->envp_bytes = envp_bytes;
	prep->limit      = limit;
	return 0;
}

static void prep_release(struct exec_prep *prep)
{
	tawc_close(prep->mfd);
	tawc_close(prep->exec_fd);
}

/* Title pieces are at most this long: MAX_ARG_STRLEN with 4 KiB
 * pages, less than it with bigger ones. */
#define TITLE_PIECE (128u * 1024u)
/* So the re-exec's argv is at most this many pieces of a budget capped
 * at 6 MiB. */
#define TITLE_MAX_PIECES 48

/* TITLE_PIECE - 1 spaces and a NUL: every title piece of n bytes is its
 * last n. Static, like the exec slots, so an exec maps nothing; filled
 * once per process with the same bytes by whichever thread gets there,
 * so threads and CLONE_VM children share it. */
static char g_title[TITLE_PIECE];
static int g_title_ready;

static char *title_buf(size_t n)
{
	if (!__atomic_load_n(&g_title_ready, __ATOMIC_ACQUIRE)) {
		volatile char *v = g_title;
		for (size_t i = 0; i + 1 < TITLE_PIECE; i++) v[i] = ' ';
		v[TITLE_PIECE - 1] = 0;
		__atomic_store_n(&g_title_ready, 1, __ATOMIC_RELEASE);
	}
	return g_title + TITLE_PIECE - n;
}

/* execveat self as `--exec-child <mfd>`, with the guest's own envp
 * (still mapped: this is the guest thread). Returns only on failure,
 * with `prep` released. */
static long commit(struct exec_prep *prep, const char *const *envp)
{
	/* /proc/self/exe always names the running binary, however
	 * tawcroot was invoked. */
	long exe_fd = tawc_openat(AT_FDCWD, "/proc/self/exe",
	                          O_RDONLY | O_CLOEXEC, 0);
	if (exe_fd < 0) {
		prep_release(prep);
		return TAWC_ENOEXEC;
	}

	char fdstr[24];
	int fdlen = tawc_long_to_str(fdstr, sizeof fdstr, prep->mfd);

	/* argv for the re-exec: [t0, "--exec-child", fd, t1, t2, ...].
	 *
	 * The title pieces tN size the new process's kernel arg region
	 * (argv[0] .. argv[argc-1], contiguous) to exactly the guest
	 * argv's bytes, so the loader can overwrite it in place with the
	 * NUL-joined argv (proctitle.h). One kernel string is capped at
	 * MAX_ARG_STRLEN, so a long cmdline spans several pieces. The
	 * protocol args stay in slots 1-2 for classify_entry. Until the
	 * loader's rewrite the title is spaces. Cmdlines shorter than the
	 * protocol args keep a few trailing NULs. */
	size_t overhead = sizeof "--exec-child" + (size_t)fdlen + 1;
	size_t title = prep->argv_bytes > overhead + 1
		? prep->argv_bytes - overhead : 1;
	size_t smax = TITLE_PIECE;
	size_t npieces = (title + smax - 1) / smax;
	/* The kernel charges the re-exec its own filename ("/dev/fd/N")
	 * and argv, which can cost a few bytes more than the guest's exec
	 * did. Near the limit, shorten the title instead (the cmdline loses
	 * its tail) and fail only if that can't make room. */
	char exestr[24];
	size_t charge = (npieces + 2 + prep->envc) * sizeof(char *) +
		sizeof "/dev/fd/" +
		(size_t)tawc_long_to_str(exestr, sizeof exestr, exe_fd) +
		prep->envp_bytes + overhead + title;
	if (charge > prep->limit) {
		size_t over = charge - prep->limit;
		if (title <= over) {
			tawc_close((int)exe_fd);
			prep_release(prep);
			return TAWC_E2BIG;
		}
		title -= over;
		npieces = (title + smax - 1) / smax;
	}
	if (npieces > TITLE_MAX_PIECES || fdlen <= 0) {
		tawc_close((int)exe_fd);
		prep_release(prep);
		return TAWC_ENOMEM;
	}
	char *tb = title_buf(title < smax ? title : smax);
	char *new_argv[TITLE_MAX_PIECES + 3];
	size_t pos = 0;
	for (size_t i = 0; i < npieces; i++) {
		size_t n = title - pos < smax ? title - pos : smax;
		pos += n;
		/* tb is the tail of the title buffer for the longest piece. */
		new_argv[i == 0 ? 0 : i + 2] =
			tb + (title < smax ? title : smax) - n;
	}
	new_argv[1] = (char *)"--exec-child";
	new_argv[2] = fdstr;
	new_argv[npieces + 2] = (char *)0;

	/* The child loads from the probed fd: no re-open by path, so no
	 * window for the file to change. Both fds lose CLOEXEC only here,
	 * so a sibling's fork can catch them only in this window. The
	 * guest's envp makes the kernel's env region (/proc/<pid>/environ,
	 * ps e) the guest's; the new tawcroot reads the copy in the state. */
	long er = tawc_fcntl(prep->exec_fd, F_SETFD, 0);
	if (er == 0) er = tawc_fcntl(prep->mfd, F_SETFD, 0);
	if (er == 0)
		er = tawc_execveat((int)exe_fd, "", new_argv,
		                   (char *const *)envp, AT_EMPTY_PATH);
	tawc_close((int)exe_fd);
	prep_release(prep);
	return er;
}

/* prepare on `s` (which this releases), then commit. */
static long exec_run(struct exec_scratch *s, const char *path,
                     int empty_path_fd, const char *const *argv,
                     const char *const *envp, uint64_t sigmask)
{
	struct exec_prep prep;
	long r = prepare(s, path, empty_path_fd, argv, envp, sigmask, &prep);
	scratch_put(s);
	if (r < 0) return r;
	/* commit() execveats past the dispatch wrapper, which would then
	 * never put back a mode it widened to open the binary (a 4111
	 * sudo). Restore first; no-op when nothing was widened. */
	tawcroot_rescue_restore();
	/* A vfork child's exec never comes back to clear its entry in the
	 * memory it shares with the parent. */
	int tid = (int)TAWC_RAW(TAWC_SYS_gettid, 0, 0, 0, 0, 0, 0);
	if (sigmask & SIGSYS_BIT) tawc_sigshadow_blocked_set(tid, 0);
	r = commit(&prep, envp);
	if (sigmask & SIGSYS_BIT) tawc_sigshadow_blocked_set(tid, 1);
	return r;
}

/* The guest's mask survives execve. The real mask never holds SIGSYS;
 * the guest's own SIGSYS block lives in the shadow. */
static uint64_t guest_sigmask(const ucontext_t *uc)
{
	uint64_t m = *(const uint64_t *)&uc->uc_sigmask & ~SIGSYS_BIT;
	int tid = (int)TAWC_RAW(TAWC_SYS_gettid, 0, 0, 0, 0, 0, 0);
	if (tawc_sigshadow_blocked_get(tid)) m |= SIGSYS_BIT;
	return m;
}

/* Copy the guest path into s->path and, for a dirfd-relative
 * execveat, join it onto the dirfd's guest path in s->resolved. An
 * fexecve-shaped call sets *empty_path_fd to the fd. */
static long exec_path(struct exec_scratch *s, int dirfd,
                      const char *guest_path, int flags, const char **out,
                      int *empty_path_fd)
{
	if (!guest_path) return TAWC_EFAULT;
	long pn = tawc_copy_string_from_guest(s->path, sizeof s->path,
	                                      guest_path);
	if (pn < 0) return pn;
	*out = s->path;
	if (dirfd == AT_FDCWD || s->path[0] == '/') return 0;
	if (s->path[0] == 0 && !(flags & AT_EMPTY_PATH)) return TAWC_ENOENT;
	if (tawc_fcntl(dirfd, F_GETFD, 0) < 0) return TAWC_EBADF;

	long rn = tawcroot_fd_to_guest_abs(dirfd, s->resolved,
	                                   sizeof s->resolved);
	if (s->path[0] == 0) {
		/* No guest path for the fd: prepare execs the fd itself. */
		*empty_path_fd = dirfd;
		if (rn < 0) s->resolved[0] = 0;
		*out = s->resolved;
		return 0;
	}
	if (rn < 0) return rn;
	size_t len = (size_t)rn;
	long ar = 0;
	if (len == 0) return TAWC_EINVAL;
	if (s->resolved[len - 1] != '/')
		ar = tawc_str_append(s->resolved, sizeof s->resolved, &len, "/");
	if (!ar) ar = tawc_str_append(s->resolved, sizeof s->resolved, &len,
	                              s->path);
	if (ar < 0) return ar;
	*out = s->resolved;
	return 0;
}

/* execveat(dirfd, path, argv, envp, flags); execve is dirfd AT_FDCWD.
 * AT_SYMLINK_NOFOLLOW is not emulated: -ENOSYS rather than a silently
 * followed symlink (notes/tawcroot/status.md). */
static long exec_trapped(int dirfd, const char *guest_path,
                         const char *const *argv, const char *const *envp,
                         int flags, ucontext_t *uc)
{
	if (flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)) return TAWC_EINVAL;
	if (flags & AT_SYMLINK_NOFOLLOW) return TAWC_ENOSYS;
	struct exec_scratch *s = scratch_get();
	if (!s) return TAWC_ENOMEM;
	const char *path;
	int empty_path_fd = -1;
	long r = exec_path(s, dirfd, guest_path, flags, &path, &empty_path_fd);
	if (r < 0) {
		scratch_put(s);
		return r;
	}
	return exec_run(s, path, empty_path_fd, argv, envp,
	                guest_sigmask(uc));
}

static long handle_execve(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	return exec_trapped(AT_FDCWD, (const char *)args->a,
	                    (const char *const *)args->b,
	                    (const char *const *)args->c, 0, uc);
}

static long handle_execveat(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	return exec_trapped((int)args->a, (const char *)args->b,
	                    (const char *const *)args->c,
	                    (const char *const *)args->d, (int)args->e, uc);
}

void tawcroot_exec_register(void)
{
	tawcroot_dispatch_install(TAWC_SYS_execve,   handle_execve);
	tawcroot_dispatch_install(TAWC_SYS_execveat, handle_execveat);
}

long tawcroot_exec_handler_perform(const char *path,
                                   const char *const *argv,
                                   const char *const *envp)
{
	/* argv/envp are ours, but prepare reads them as guest memory. */
	if (!tawc_usercopy_works) {
		long u = tawc_usercopy_init();
		if (u < 0) return u;
	}
	struct exec_scratch *s = scratch_get();
	if (!s) return TAWC_ENOMEM;
	return exec_run(s, path, -1, argv, envp, 0);
}
