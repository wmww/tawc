# tawcroot: setresgid after setresuid under PR_SET_KEEPCAPS fails

The virtual identity treats privilege as euid == 0 (`identity.c`) and
doesn't model capabilities kept across a uid change. util-linux
`setpriv --reuid=U --regid=G ...` sets `PR_SET_KEEPCAPS`, `capset`s,
calls `setresuid(U)` and only then `setresgid(G)`; Linux allows the
second (CAP_SETGID kept), tawcroot returns EPERM:

    setpriv: setresgid failed: Operation not permitted

(host and emulator, also on main). Modelling KEEPCAPS (keep the fake
root's capability set across the uid change until it is dropped or an
exec clears it) would fix it.

Not a small fix: after the uid change the kernel keeps only the
*permitted* set, and `setpriv` raises the effective one again with
`capset` (strace, util-linux 2.42.4) before `setresgid`. `capget` and
`capset` aren't modelled: they show the app's real, empty sets. Just
honouring `setresgid` after KEEPCAPS isn't safe either: a daemon that
keeps one capability and then checks that it can't get root back would
find it can. It takes virtual permitted/effective sets in `identity.c`,
ferried across exec, and a decision on what fake root's `capget` reports.
