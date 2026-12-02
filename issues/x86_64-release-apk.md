# Ship an x86_64 release APK alongside arm64

Releases are arm64-v8a only. x86_64 already builds (the emulator dev
loop uses it): compositor, tawcroot, Xwayland, sftp-server and
libxkbcommon all have x86_64 builds, the app picks x86_64 distro images
(Arch x86_64, Debian amd64) by host arch, and the build skips
libhybris for x86_64. The audience is Chromebooks and Android-on-PC.
32-bit ABIs aren't worth it: the distros and tawcroot are 64-bit only.

## What's needed

- **Per-ABI versionCodes.** F-Droid wants one build entry per ABI with
  distinct versionCodes. Compute `10*N + abi` in `app/build.gradle.kts`
  from `tawcAbis` (arm64 = 1, x86_64 = 2, so x86_64 wins on devices
  that run both); v8 ships as 81/82, above 7, so upgrades work.
- **libhybris flag per ABI (bug, would bite first).**
  `GRAPHICS_LIBHYBRIS_ENABLED` comes from `tawcGraphics` alone, and
  `GraphicsBackend` defaults to `LIBHYBRIS`. An x86_64 APK built with
  the release set `libhybris,cpu` would claim libhybris with no blob
  shipped. Gate the flag on arm64 being in `tawcAbis`, and make the
  default fall back to the first backend the APK ships.
- **Release mechanics.** Two rig builds, signatures and GitHub assets
  per release. `Binaries:` pattern keyed on versionCode (e.g.
  `tawc-%c.apk`). F-Droid reads one changelog per versionCode, so
  `changelogs/81.txt` and `82.txt` (or one pointing at the other).
  Update `scripts/check-version-sync.sh`, `scripts/fdroid/build.sh`
  (ABI choice), `scripts/build-release-apk.sh` and `notes/release.md`.
- **Recipe.** fdroiddata MR adding the second build entry and a
  `VercodeOperation` so `checkupdates` emits both per tag.
- **Verification.** One rig reproduce run per ABI before the first
  release (the x86_64 native stack has never been checked for
  determinism), and a smoke test of the x86_64 *release* APK on the
  emulator or a Chromebook: install, distro install, run an app.
