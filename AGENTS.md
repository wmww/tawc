Tess's Android Wayland Compositor (TAWC) is an Android app plus rootfs/build scripts for running desktop Linux programs on Android.

## Quick Reference
- Build APK: `scripts/build-app.sh`
- Build/install/launch: `scripts/app-build-install.sh` (`--no-build`, `--no-launch` supported)
- Launch an installed package: `adb shell am start -n <pkg>/me.phie.tawc.MainActivity`. Never launch with `adb shell monkey`: it injects a rotation event that turns the phone's auto-rotate on.
- App IDs: debug/dev iteration uses `me.phie.tawc.dev` ("TAWC (dev)", purple icon), the default for every build/test script; release builds the user signs are `me.phie.tawc`. Don't override with `TAWC_PACKAGE=me.phie.tawc` unless asked. See [notes/building.md](notes/building.md) ("App IDs").
- Compositor Rust check: use the Android build path (`scripts/build-app.sh` or Gradle app tasks). Do **not** run host `cargo check --manifest-path compositor/Cargo.toml`; `ndk-sys` only compiles for Android.
- Run in rootfs: `scripts/rootfs-run.sh '<command>'` or interactive with no command
- Run Firefox: `scripts/rootfs-run.sh 'firefox --no-remote'`
- Run lxterminal: `scripts/rootfs-run.sh 'lxterminal'`
- Integration tests: `scripts/run-integration-tests.sh [filter]` (builds/installs test deps as needed; `--no-build` reuses existing deploy)
- tawcroot tests: `tawcroot/test.sh [--host|--device] [--no-build] [FILTER...]`
- App unit tests: `./gradlew :app:testDebugUnitTest`
- Logs: `adb logcat -s tawc-native` for Rust, `adb logcat -s tawc` for Kotlin
- Screenshot: use `/data/local/tmp/tawc-dev/`; analyze screenshots with a sub-agent, then delete device and host copies.

## Current Project Shape
- Install methods: `tawcroot` is default and the only release-supported method. `proot` and `chroot` are debug-only dev-loop options.
- Supported distros are **Arch Linux ARM** and **Debian sid** (Arch x86_64 stands in for ALARM on the emulator). Manjaro ARM and Void still ship in every build but are dev-only, behind the install form's "Other distros" expander — see [notes/distro-options.md](notes/distro-options.md).
- The debug exec broker is the normal host-to-app command path. Host helper binary: `tests/integration/src/bin/tawc-exec.rs`; wrapper: `scripts/tawc-exec.sh`; protocol notes: [notes/exec-broker.md](notes/exec-broker.md).
- SHM buffers are intentionally tinted magenta by default to expose fallback paths. Do not remove this unless explicitly asked.

## Operating Rules
- Keep docs compact here. Put durable design/build details in `notes/`; start with [notes/README.md](notes/README.md).
- This is an agent-written project. Existing code and notes may be wrong; verify against source/scripts before trusting old prose.
- When `.tawctarget` names a usable device target, verify implemented app/device-facing changes on that target before calling them done.
- If you add or change a build dependency, host package, vendored repo, env var, or toolchain version, update [notes/building.md](notes/building.md) in the same change.
- Use existing scripts instead of one-off adb/chroot commands when possible, if the scripts are broken fix them (or at least open an issue).
- Only commit, amend, tag, or push when explicitly asked. Git push may hang without user approval.
- Do not run formatting tools (`cargo fmt`, `rustfmt`, etc.) unless explicitly asked.
- Do not edit `app/icon.svg` unless explicitly asked — it is the hand-drawn source of truth for the app icon. Every other form of the mark is generated from it by `scripts/gen-icon.sh`; after an asked-for icon change, run that script and commit the SVG plus all four generated files together. See [notes/building.md](notes/building.md) ("App icon").
- Keep prose, comments, errors, and commit messages short unless extra detail is genuinely useful.
- Keep production logging sparse. Do not log per-frame work, per-input events, test-only milestones, or high-volume protocol chatter; prefer explicit query/debug surfaces for tests.
- NEVER write anything to GitHub without explicit instructions. Do not open or comment on GitHub issues or PRs.

## Releases
- Full process: [notes/release.md](notes/release.md). Versions are a plain counter (`1`, `2`, …); `versionName` in `app/build.gradle.kts` is the single source, `versionCode` derives from it.
- The fdroiddata submission MR is fdroid/fdroiddata!49349; read its comments via GitLab's anonymous GraphQL API, not REST or WebFetch. See [notes/building.md](notes/building.md) ("Working on the fdroiddata recipe").
- Release APKs are built in a local copy of F-Droid's buildserver VM setup (`scripts/fdroid/build.sh release`), not directly on this machine, so F-Droid's rebuild of the tag reproduces them byte for byte and ships our signature. See [notes/reproducible-builds.md](notes/reproducible-builds.md).
- When asked to prep a release: bump the version, draft release notes, write the F-Droid changelog and run `scripts/check-version-sync.sh` (nothing else in the repo should name the version statically), commit `release: vN`, run the rig's release build, tag `vN` (no push), then hand off — signing runs as the key-owning user where Claude is unavailable, so `sudo` the unsigned APK into `/home/code/tawc/`, tell the user to sign it there, then `sudo` the signed `tawc-vN.apk` back for the remaining publish steps (see the notes).

## Issues
- Issues live in `issues/`. Do not solve them unless asked or the fix falls out of current work.
- Create/update issues for nontrivial problems discovered during other work.
- Delete confirmed-solved issues; move still-useful context into notes first.
- Issues in the following categories go in issues/dev/
  - Issues with tests that do not relate to production-visible problems
  - Issues with features that are disabled in production builds
  - Issues with development workflow

## Plans
- Future plans live in `plans/`. Do not execute them unless asked.
- Do not write new plans unless asked.
- Like issues, delete them and integrate their contents into your notes when they are complete.

## Device management
- Do not reboot phone/emulator without explicit permission.
- When permission is given to manage the emulator, always use `scripts/emulator.sh start|stop [rooted|rootless]`; never launch qemu/emulator directly.
- The standing device target is `./.tawctarget` (`physical`, `emulator`, or `none`). Never edit it, or override it without permission (other agents may be using other devices). With permission, use `TAWC_TARGET=physical|emulator` or `ANDROID_SERIAL=<serial>` to override the device.
- Missing/`none` target means no device interaction. If a requested task needs a device, ask which target to use.
- If `su` is available on a phone, prefer it over `adb root`.

## On-Device Files
- Rootfs installs live under `/data/data/<app-id>/distros/<id>/rootfs/` (`me.phie.tawc.dev` for dev builds).
- Test/debug scratch outside app-private data may only use `/data/local/tmp/tawc-dev/`, exposed by `scripts/lib/tawc-scratch.sh` and the Rust integration crate. Delete screenshots/debug artifacts when done.
- Production code must not write `/data/local/...` or `/sdcard/...`; app-owned runtime state should live under the app data dir (`/data/data/<app-id>/`) so uninstall removes it.
- Do not clone external repos into `$HOME`. Use `deps/` for vendored/tooling checkouts, and delete temporary checkouts before finishing.

## Vendored Deps
- `deps/deps.list` is the single source of truth for pinned git deps. Build scripts call `dep_ensure <name>` from `scripts/lib/deps.sh`, cloning if missing and erroring if HEAD differs from the pin. Uncommitted edits are tolerated; wrong HEAD is not. Every `dep_ensure` (and the Gradle `verifyDeps` task on `preBuild`) also verifies all *other* existing checkouts against their pins, so any build fails on drift anywhere.
- Dep-artifact Gradle tasks also fingerprint checkout *content* via `ensure-deps.sh --tree-state` (HEAD + tracked-edit hash), so tracked edits — and their later discard — rebuild the artifact. Untracked files are not fingerprinted.
- To follow manifest changes, run `scripts/update-deps.sh [name...]`. It is the only command that should mutate dep checkouts behind your back. On an actual pin move it also `git clean -fdx`s the checkout (untracked WIP included).
- When updating a vendored git dep, update its commit in `deps/deps.list` in the same change. Tarball deps such as `talloc`/`libmd` are versioned by URLs in build scripts, not `deps.list`.

## Cache Proxy
- Always use the dev mirror cache for install/test paths that download distro packages: pass `--arg mirrorProxy=http://127.0.0.1:8080/proxy/` to install actions and equivalent install tests.
- Never start the cache proxy yourself. If `127.0.0.1:8080` is refused, ask the user to run `scripts/cache-proxy.sh run`.
- A `404` from `/` or `/proxy/` means the proxy is up; upstream URLs are appended after `/proxy/`.
- Never wipe `build/cache-proxy/cache/`; ask the user if manual cache cleanup is needed.

## Libhybris Fork
- Fork: https://github.com/wmww/libhybris, pinned in `deps/deps.list`, local checkout `deps/libhybris`, docs in `deps/libhybris/TAWC_FORK.md`.
- Build: `scripts/build-libhybris.sh [--clean]`. Output is packed as `assets/libhybris/arm64-v8a.tar`; runtime extraction plus `LibhybrisInstallProvider` copy it into each rootfs at `/usr/lib/hybris/` as real files.
- Treat post-upstream libhybris history as a clean patch stack, not chronological history. Combine logical changes; old commits may be edited.
- The final libhybris commit is always the `TAWC_FORK.md` commit. Changes to `TAWC_FORK.md` are amended into that final commit, not added as a new commit.
- Only commit to libhybris when asked. After rewriting/amending the fork, bump the `libhybris` pin in `deps/deps.list` in the same change. When updating the fork, tag it `tawc-<DD-Mon-YYYY>-<n>`.
