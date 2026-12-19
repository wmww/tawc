# tawcroot: native shm tests collide between parallel suites

`tests/integration/test_shm_names.c` runs each case natively first, with
fixed names in the host's `/dev/shm` (`tw-*`, `sem.tw-*`). Two
`tawcroot/test.sh` runs from different checkouts can collide, although
notes/tawcroot/testing.md calls that safe. A run that loses the race can
leave a name behind, and then every later run fails (`O_EXCL`) until it is
deleted by hand. Seen 2026-12-19: `shm_names_semopen` got 232 from the
native run, with `/dev/shm/sem.tw-tmp` left over.

Fix: put something per-run in the names, or run the native half in its own
mount namespace.

`signal_waits_connect_abstract_eintr` also failed only while several
suites ran at once; cause not checked.
