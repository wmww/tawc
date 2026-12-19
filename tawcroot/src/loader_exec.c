/* `--exec-child` driver: map the guest ELF (and its ld.so), build its
 * initial stack and jump. See include/loader_exec.h.
 *
 * Runs only in a fresh incarnation, on tawcroot's own full-size stack,
 * never on a guest thread's stack. */

#include <stddef.h>
#include <stdint.h>

#include "errno_neg.h"
#include "exec_state.h"
#include "ipc.h"
#include "identity.h"
#include "loader_elf.h"
#include "loader_exec.h"
#include "loader_jump.h"
#include "loader_map.h"
#include "loader_stack.h"
#include "path.h"
#include "proctitle.h"
#include "raw_sys.h"
#include "rescue.h"
#include "signal_shadow.h"
#include "stack_budget.h"
#include "supervisor.h"

TAWCROOT_FRAME_CAP_EXEMPT

#define PROT_RW    (TAWC_MM_PROT_READ | TAWC_MM_PROT_WRITE)
#define MAP_PA     (TAWC_MM_MAP_PRIVATE | TAWC_MM_MAP_ANON)
#define SIGSYS_BIT (1ULL << (31 - 1))

#define LOADER_FAIL(code) tawc_exit_group(code)

#if defined(__x86_64__)
# define HOST_PLATFORM "x86_64"
#elif defined(__aarch64__)
# define HOST_PLATFORM "aarch64"
#else
# error "unsupported host arch"
#endif

/* The kernel's auxv for this incarnation (on our initial stack, which
 * stays mapped), forwarded to the guest. Missing HWCAPs once sent
 * Firefox down SIMD paths the CPU lacked; a missing vDSO makes every
 * clock_gettime a trapped syscall. */
static const struct tawc_loader_aux_entry *g_host_auxv;
static size_t g_host_page_size = 4096;

/* Address space left under a finite RLIMIT_AS (0 if unlimited or
 * unknown): the limit less /proc/self/statm's size. */
static size_t as_room(void)
{
	struct { unsigned long long cur, max; } rl;
	if (tawc_getrlimit64(9 /* RLIMIT_AS */, &rl) != 0 ||
	    rl.cur == ~0ULL)
		return 0;
	char buf[64];
	long fd = tawc_openat(-100 /* AT_FDCWD */, "/proc/self/statm",
	                      02000000 /* O_CLOEXEC */, 0);
	if (fd < 0) return 0;
	long n = tawc_read((int)fd, buf, sizeof buf - 1);
	tawc_close((int)fd);
	if (n <= 0) return 0;
	unsigned long long pages = 0;
	for (long i = 0; i < n && buf[i] >= '0' && buf[i] <= '9'; i++)
		pages = pages * 10 + (unsigned long long)(buf[i] - '0');
	unsigned long long used = pages * g_host_page_size;
	return rl.cur > used ? (size_t)(rl.cur - used) : 0;
}

void tawcroot_loader_set_host_auxv(const void *auxv)
{
	g_host_auxv = (const struct tawc_loader_aux_entry *)auxv;
	for (const struct tawc_loader_aux_entry *a = g_host_auxv;
	     a->a_type != TAWC_AT_NULL; a++) {
		uint64_t v = a->a_val;
		/* Keep 4 KiB for a nonsensical AT_PAGESZ. */
		if (a->a_type == TAWC_AT_PAGESZ && v >= 4096 && !(v & (v - 1)))
			g_host_page_size = (size_t)v;
	}
}

size_t tawcroot_host_page_size(void)
{
	return g_host_page_size;
}

/* Load the ELF open at `fd` and jump into it. The exec handler has
 * validated all of this already; the checks here only catch a file
 * that changed underneath (ld.so is still opened by path). */
static __attribute__((noreturn))
void load_and_jump(int fd, const char *exec_path, int argc,
                   const char *const *argv, const char *const *envp)
{
	const size_t PAGE = g_host_page_size;

	struct tawc_loader_image bin_img;
	uint8_t pbuf[TAWC_LOADER_PHDR_MAX];
	if (tawc_loader_read_image(fd, PAGE, pbuf, &bin_img) != 0)
		LOADER_FAIL(61);
	if (bin_img.e_machine != TAWC_EM_HOST) LOADER_FAIL(63);

	struct tawc_loader_placement bin_pl;
	if (tawc_loader_map(&bin_img, fd, &bin_pl) != 0)
		LOADER_FAIL(68);
	/* No PT_PHDR and phdrs outside the first PT_LOAD: no AT_PHDR. */
	if (bin_pl.phdr_addr == 0)
		LOADER_FAIL(73);

	uintptr_t at_base = 0;
	uintptr_t entry   = bin_pl.entry;
	if (bin_img.interp_present) {
		char interp_path[4096];
		if (tawc_loader_read_interp(fd, &bin_img, interp_path,
		                            sizeof interp_path) != 0)
			LOADER_FAIL(64);
		long ld_fd = tawcroot_rescue_open_in_view(interp_path);
		if (ld_fd < 0) LOADER_FAIL(65);

		struct tawc_loader_image ld_img;
		if (tawc_loader_read_image((int)ld_fd, PAGE, pbuf, &ld_img) != 0)
			LOADER_FAIL(66);
		if (ld_img.e_machine != TAWC_EM_HOST ||
		    ld_img.e_type != TAWC_ET_DYN || ld_img.interp_present)
			LOADER_FAIL(67);

		struct tawc_loader_placement ld_pl;
		if (tawc_loader_map(&ld_img, (int)ld_fd, &ld_pl) != 0)
			LOADER_FAIL(69);
		tawc_close((int)ld_fd);

		at_base = ld_pl.base;
		entry   = ld_pl.entry;
	}
	tawc_close(fd);

	uint8_t random16[16];
	if (tawc_getrandom(random16, 16, 0) != 16) LOADER_FAIL(71);
	tawc_identity id;
	tawcroot_identity_get(&id);

	struct tawc_loader_stack_input in = {
		.argc        = argc,
		.argv        = argv,
		.envp        = envp,
		.at_phdr     = bin_pl.phdr_addr,
		.at_phnum    = bin_pl.phnum,
		.at_phent    = bin_pl.phentsize,
		.at_base     = at_base,
		.at_entry    = bin_pl.entry,
		/* The path the guest asked to exec, script or not. */
		.at_execfn   = exec_path,
		.at_platform = HOST_PLATFORM,
		.at_random16 = random16,
		.at_uid      = id.ruid,
		.at_euid     = id.euid,
		.at_gid      = id.rgid,
		.at_egid     = id.egid,
		.host_auxv   = g_host_auxv,
	};

	/* RLIMIT_STACK of usable stack (capped at 1 GiB, so "unlimited"
	 * fits) plus room for the argv/envp/auxv block, mapped up front
	 * (MAP_GROWSDOWN is unreliable). Real programs need the default
	 * 8 MiB: coreutils' wc probes a 256 KiB frame page by page.
	 * Untouched pages cost no RSS. */
	enum { STACK_DEFAULT = 8 << 20, STACK_MAX = 1 << 30 };
	const size_t STACK_MIN = (128 << 10) + PAGE;
	size_t blk = (tawc_loader_stack_bytes(&in) + PAGE - 1) & ~(PAGE - 1);
	size_t usable = STACK_DEFAULT;
	struct { unsigned long long cur, max; } srl;
	if (tawc_getrlimit64(3 /* RLIMIT_STACK */, &srl) == 0)
		usable = srl.cur > STACK_MAX ? STACK_MAX
					     : (size_t)srl.cur & ~(PAGE - 1);
	/* Under a guest-lowered RLIMIT_AS a native stack could only grow
	 * so far: take at most half of what is left (the rest is for
	 * ld.so and the guest). */
	size_t room = as_room();
	if (room && room / 2 < usable) usable = (room / 2) & ~(PAGE - 1);
	/* The kernel's initial 128 KiB, whatever the limits say. */
	if (usable < STACK_MIN) usable = STACK_MIN;
	size_t STACK_SZ = usable + blk;
	long stack_rv = tawc_mmap((void *)0, STACK_SZ, PROT_RW,
				  MAP_PA | 0x4000 /* MAP_NORESERVE */, -1, 0);
	if (tawc_loader_mmap_is_err((uintptr_t)stack_rv) &&
	    usable > STACK_DEFAULT) {
		/* A big reservation is a courtesy, not worth dying for. */
		STACK_SZ = STACK_DEFAULT + blk;
		stack_rv = tawc_mmap((void *)0, STACK_SZ, PROT_RW, MAP_PA,
				     -1, 0);
	}
	if (tawc_loader_mmap_is_err((uintptr_t)stack_rv)) LOADER_FAIL(70);
	void *stack = (void *)stack_rv;
	/* Guard page: overflow is a clean SIGSEGV. */
	if (tawc_mprotect(stack, PAGE, TAWC_MM_PROT_NONE) != 0)
		LOADER_FAIL(70);

	struct tawc_loader_stack_out so;
	if (tawc_loader_build_stack(stack, STACK_SZ, &in, &so) != 0)
		LOADER_FAIL(72);

	tawcroot_proctitle_apply(exec_path, argc, argv);
	tawc_loader_jump(so.sp, entry);
}

void tawcroot_loader_exec_child(int state_fd)
{
	/* lseek SEEK_END is the cheapest size of a memfd. */
	long size = tawc_lseek(state_fd, 0, 2 /* SEEK_END */);
	if (size < 0 || size < (long)sizeof(tawcroot_exec_state_header))
		LOADER_FAIL(80);

	/* Mapped for the life of the load: path/argv/envp point into it. */
	long mrv = tawc_mmap((void *)0, (size_t)size, TAWC_MM_PROT_READ,
	                     TAWC_MM_MAP_PRIVATE, state_fd, 0);
	if (tawc_loader_mmap_is_err((uintptr_t)mrv)) LOADER_FAIL(81);
	tawc_close(state_fd);

	tawcroot_exec_state st;
	if (tawcroot_exec_state_read((const void *)mrv, (size_t)size, &st) != 0)
		LOADER_FAIL(82);
	size_t arr_bytes = ((size_t)st.argc + 1 + (size_t)st.envc + 1) *
	                   sizeof(char *);
	long arr_rv = tawc_mmap((void *)0, arr_bytes, PROT_RW, MAP_PA, -1, 0);
	if (tawc_loader_mmap_is_err((uintptr_t)arr_rv)) LOADER_FAIL(83);
	const char **argv_buf = (const char **)(uintptr_t)arr_rv;
	const char **envp_buf = argv_buf + st.argc + 1;
	tawcroot_exec_state_split(st.argv_strings, st.argc, argv_buf);
	tawcroot_exec_state_split(st.envp_strings, st.envc, envp_buf);

	/* execve reset our SIGSYS handler and our data segment (rootfs
	 * fd, binds, ...); the seccomp filter and no_new_privs carry
	 * over. */
	if (st.rootfs_host) {
		struct tawcroot_supervisor_args sa = {
			.rootfs_host_path = st.rootfs_host,
			.bind_src         = st.bind_src,
			.bind_dst         = st.bind_dst,
			.bind_ro          = st.bind_ro,
			.n_binds          = st.n_binds,
			.store_host_path  = st.store_host,
			.sigmask          = st.sigmask & ~SIGSYS_BIT,
		};
		tawcroot_supervisor_init(&sa);
		if (st.sigmask & SIGSYS_BIT)
			tawc_sigshadow_blocked_set(
				(int)TAWC_RAW(TAWC_SYS_gettid, 0, 0, 0, 0, 0, 0),
				1);
		/* The guest chrooted into an RO bind before this exec. */
		tawcroot_root_ro = (int)st.root_ro;
		tawcroot_set_guest_exe(st.exec_fd, st.path);
	}

	/* After supervisor_init, whose dispatch init resets identity to
	 * root: a guest that dropped privileges stays dropped. */
	if (st.has_identity) tawcroot_identity_load(&st.identity);
	tawcroot_ipc_set_key(st.ipc_key_dev, st.ipc_key_ino);
	if (st.ipc_fd >= 0) tawcroot_ipc_after_exec(st.ipc_fd);

	load_and_jump(st.exec_fd, st.path, (int)st.argc, argv_buf, envp_buf);
}
