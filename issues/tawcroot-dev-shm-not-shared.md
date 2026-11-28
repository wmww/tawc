# tawcroot: /dev/shm names only reach descendants

`shm.c`'s name → memfd table lives in each process's memory. A child
gets it by fork (copied) or exec (`exec_state` ferries it), so a name
is visible only to the creator and to descendants forked or exec'd
after the `shm_open`. Real POSIX shm is system-wide:

- a sibling or unrelated process can't `shm_open` a name another one
  created: `ENOENT`;
- `shm_unlink` in a child doesn't remove the name in its parent, and
  a name created by a child never reaches the parent.

Breaks: PostgreSQL's default `dynamic_shared_memory_type=posix`
(parallel-query workers attach to segments the leader backend created:
"could not open shared memory segment"), Python
`multiprocessing.shared_memory` when the child creates and the parent
attaches, PulseAudio without memfd.

Needs a shared name registry, for example a supervisor-held name → fd
map served over an abstract socket with `SCM_RIGHTS`, or a file-backed
store under the app data dir (the link store's directory). Either has
to keep the Android memfd-reopen handling in
`notes/tawcroot/bootstrap-and-modules.md`.
