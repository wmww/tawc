# tawcroot: moving a read-only directory to a new parent

Reproduce the bug, decide whether it has a clean fix, then either fix it
or bring the tradeoff to the user.

A third-party fork has a fix for this. Do **not** look at the fork or its
patch: this is an independent fix, from the description here and our code.

## Problem

Fake root can't move a directory it has no write bit on to a different
parent:

```
mkdir -p a/out b; chmod 555 a/out; mv a/out b/out    # EACCES
```

Real root can. nix hits this: it makes build outputs read-only, then
moves them into its store.

Moving a directory to a new parent changes its `..`, so the kernel wants
write permission on the directory itself as well as on both parents. The
DAC-override rescue (`tawcroot/src/rescue.c`,
[path-translation.md](../notes/tawcroot/path-translation.md) "DAC
override") widens only the parents for renames. It skips the leaf on
purpose: the restore goes by path, and after a successful rename the old
path is gone, so the wide mode would leak to the new name (comment on
`rescue_needs_leaf`).

Seen on the x86_64 host on 2026-12-19 with `renameat2`, comparing
`tawcroot -r /` with real root in a user namespace (`unshare -r`):

| Case | tawcroot | root |
|---|---|---|
| dir mode 0555, 0500 or 0000, same parent | ok | ok |
| same dirs, new parent | EACCES | ok, mode kept |
| `RENAME_EXCHANGE` across parents, only the NEW operand read-only | EACCES | ok |
| replacing an empty read-only dir at the new name | ok | ok |

## 1. Reproduce

No device needed. Run the host binary (`tawcroot/build.sh --abi=host`,
`build/tawcroot-host/tawcroot`) as a normal user; real root never sees
the denial. Recheck the table, using `unshare -r` as the reference, then
add failing tests to `tawcroot/tests/hosted/test_dac_override.c`. If it
no longer reproduces, find out what fixed it, tell the user and stop.

## 2. Clean fix or tradeoff?

Read the rescue code and work out a design before writing it. It needs to
hold up on these:

- **Mode follows the directory.** After success it has its original mode
  at the new name; after any failure, its original mode at the old name.
  Both operands can move under `RENAME_EXCHANGE`.
- **Restore still reaches it**, including when the parents were widened
  too, or one operand's path runs through something that moved.
- **Never chmod the wrong thing:** not through a symlink (emulated
  hardlink names are symlinks), not an inode the app doesn't own, and
  consider another thread swapping the name mid-call.
- **Rescue rules stay as they are:** only after EACCES at virtual euid 0,
  no cost to other syscalls, async-signal-safe, no fd leaks, bounded
  storage.
- **All entry points:** `renameat`, `renameat2`, and x86_64 `rename`.

It is a clean fix if it meets these without new guest-visible wrong
behaviour, added cost on the normal path, or a special case out of
proportion to the bug. A crash mid-call leaving a wider mode is already
accepted for the rescue, so that alone is not a tradeoff.

**If it is a tradeoff, stop and ask the user.** Give the options, what
each breaks or costs, and a recommendation. Do not settle it yourself by
documenting it as an accepted divergence.

## 3. Fix

- **Refactor where needed.** If the fix runs into messy code, clean that
  up as part of the work instead of bolting a special case on. For
  example, if restore-by-path is what makes this awkward, consider
  changing how the rescue tracks widened inodes. Keep refactors to code
  the fix touches, in separate commits if commits were asked for.
- Test every table row, plus: a rename that still fails after widening
  (non-empty target), both parents read-only, a guest that dropped
  euid 0 still getting EACCES, and a symlink operand whose target's mode
  stays put. Check modes at both names.
- Add a case to the testhost smoke only if it needs the real trap path
  (placement rule in [testing.md](../notes/tawcroot/testing.md)).
- Run all of `tawcroot/test.sh`. Run `tawcroot/test.sh --device` too if
  `.tawctarget` names a device; otherwise report that it wasn't run.

## 4. Finish

Update "DAC override" in path-translation.md and the
`rescue_needs_leaf` comment, then delete this plan.
