/* AF_UNIX bind to sun_path = argv[1] (gpg-agent's /run socket), then
 * getsockname must give argv[1] back. 42 ok, 90 + min(errno, 60)
 * socket failed, 160 + min(errno, 60) bind failed, 200 argc < 2,
 * 201 path >= 108 bytes, 205 getsockname mismatch, 206 getsockname
 * failed. */
#include "fixture.h"

struct sun { unsigned short family; char path[108]; };

int fixture(int argc, char **argv, char **envp)
{
	(void)envp;
	if (argc < 2) return 200;
	struct sun a = { 1, { 0 } }, b = { 0, { 0 } };
	size_t i = 0;
	for (; argv[1][i]; i++) {
		if (i >= 107) return 201;
		a.path[i] = argv[1][i];
	}
	long s = sys(__NR_socket, 1 /* AF_UNIX */, 1 /* SOCK_STREAM */, 0);
	if (s < 0) fx_exit_errno(90, s);
	long rv = sys(__NR_bind, s, &a, sizeof a);
	if (rv < 0) fx_exit_errno(160, rv);
	int len = sizeof b;
	if (sys(__NR_getsockname, s, &b, &len) < 0) return 206;
	if (!fx_streq(b.path, argv[1])) return 205;
	sys(__NR_close, s);
	return 42;
}
