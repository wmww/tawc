# Release Process

Releases are signed APKs published as GitHub release assets; F-Droid
rebuilds each tag and ships the same signed APK.

Release APKs are **built in F-Droid's buildserver image, not on a dev
machine** — that is what lets F-Droid rebuild the tag, get a byte-identical
result, and distribute the maintainer-signed APK instead of one signed with
their own key. One signing lineage means nobody ever has to uninstall (which
would delete their distros) to switch channels. The container build needs no
keys, so the agent runs it; the maintainer only signs. See
[reproducible-builds.md](reproducible-builds.md) and
[building.md](building.md) ("F-Droid buildserver rig").

## Versioning

- Plain release counter: versions are `1`, `2`, `3`, … No semver — the app has no breaking/non-breaking distinction for users; every release is expected to migrate existing installs forward.
- `versionName` in `app/build.gradle.kts` is the single source of truth; `versionCode = versionName.toInt()`, so Android's monotonic-versionCode upgrade requirement is satisfied automatically.
- Each release commit is tagged `vN` (annotated).

Everything else derives the version rather than repeating it: the app reads
it from `PackageManager` at runtime, and `build-release-apk.sh` reads it
back out of the built APK with aapt2. Only one thing in the repo names a
version statically, because its format demands it:

| File | Why | On bump |
|------|-----|---------|
| `fastlane/metadata/android/en-US/changelogs/<versionCode>.txt` | F-Droid reads one changelog file per version code | add a new file; old ones stay |

`scripts/check-version-sync.sh` verifies it against
`app/build.gradle.kts`. The F-Droid recipe lives in fdroiddata, whose
`checkupdates` adds each new tag itself.

## Prep steps (agent)

When asked to prep a release:

1. Bump `versionName` in `app/build.gradle.kts` to the next integer.
   Also check the shipped archive keyrings: none of the keys in
   `app/src/main/res/raw/debian_archive_keyring.asc` may be nearing
   expiry (currently 12/bookworm expires 2031, 13/trixie 2035), and if
   Debian has published a new suite key (14/forky…), add it — obtain
   from two independent origins and diff, per notes/installation.md
   "Bootstrap integrity". `ShippedPgpKeysTest` pins the expected
   fingerprints.
2. Re-run `scripts/gen-third-party-licenses.sh` and commit any change to
   `app/src/main/assets/licenses.json`. The APK is GPLv3 and
   carries permissive third-party notices, so the in-app attribution
   text must match what the release actually ships — see
   [licensing.md](licensing.md).
3. Draft release notes from `git log <last-tag>..` (first release: summarize the feature set instead). Keep them user-facing: features, fixes, known limitations.
4. Write the F-Droid changelog for this release:
   `fastlane/metadata/android/en-US/changelogs/<N>.txt`, a condensed
   version of the notes from step 3 (max 500 characters — F-Droid
   truncates past that). Then run `scripts/check-version-sync.sh` and fix
   anything it reports.
5. Commit as `release: vN` (the prep request counts as the explicit ask to commit/tag; do not push).
6. Build the release APK in F-Droid's image, from that commit:

       scripts/fdroid/prepare.sh release
       scripts/fdroid/run.sh

   `release` mode refuses a dirty tree and re-clones the mirror, so what
   it builds is exactly what the tag will name. It builds fdroiddata's
   current recipe with the entry `checkupdates` will add for this tag. The unsigned APK lands in
   `app/build/outputs/apk/release/me.phie.tawc_N-unsigned.apk`. Build it
   close to publishing: the rig `dist-upgrade`s inside the container, so a
   trixie package update between this build and F-Droid's rebuild is the
   one thing that can break reproducibility.
7. Spot-check determinism: run it a second time with `--fresh-cache` (and
   optionally `--cpuset-cpus 0-5`) and compare:

       scripts/fdroid/compare-apks.py <first> <second>

   Anything other than "all entries identical" means a new
   non-determinism crept in — find it before tagging, not after F-Droid
   refuses to publish.
8. Tag `vN` (annotated) on the release commit. Do not push.
9. Hand off: `sudo` the unsigned APK into the signing user's handoff
   directory and give it to that user:

       sudo sh -c 'mv app/build/outputs/apk/release/me.phie.tawc_N-unsigned.apk /home/code/tawc/ && chown code:code /home/code/tawc/me.phie.tawc_N-unsigned.apk'

   Then print the human steps below with the concrete version filled in
   and the drafted notes (a `--notes-file` in scratch, or inline). After
   signing, fetch `tawc-vN.apk` back with `sudo` for the remaining steps
   (step 2's reproduce check, `gh release create`).

Signing cannot be run by the agent: the keystore lives in a different
user account (`code`) where Claude does not run. Use `sudo` only for these
two transfers; each call prompts the user.

## Publish steps (human, as the key-owning user)

1. Sign the container's APK — not a fresh local build, which would not
   reproduce. From `/home/code/tawc` (the signing user's checkout), where
   the agent left it:

       scripts/build-release-apk.sh --apk me.phie.tawc_N-unsigned.apk

   It checks the APK is already aligned, signs it with v2/v3 only, and
   gates on `apksigcopier compare`, which is the same check F-Droid runs.
   The signed `tawc-vN.apk` lands next to the APK passed in, i.e. in
   `/home/code/tawc/`, where the agent fetches it with `sudo`. Needs
   `apksigcopier` and build-tools 35+.
2. Optionally run F-Droid's own verification end to end before anything is
   public (no key needed, so the agent can do this given the signed APK):

       scripts/fdroid/prepare.sh reproduce --apk <tawc-vN.apk> --commit vN
       scripts/fdroid/run.sh

3. Smoke-test that exact APK on the physical phone: fresh install + launch + distro install + run an app (e.g. lxterminal); for later releases also install *over* the previous release to catch signing/versionCode upgrade breakage. The release build differs from the dev loop (no debug methods, production graphics set), so dev-loop testing does not cover it.
4. Push `main` and the tag, then immediately
   `gh release create vN tawc-vN.apk --title "TAWC vN" --notes-file <notes>`.
   F-Droid's `checkupdates` picks up the tag on its own and pins its
   commit hash; its build then fetches the asset.
   The asset name must be exactly `tawc-vN.apk` — the recipe's `Binaries:`
   URL pattern depends on it. **Never replace a published asset:** F-Droid
   pins the binary it verified, and swapping it out breaks that pin.
5. Close out any upstream issues the release fixes. Watch
   `https://monitor.f-droid.org/builds/log/me.phie.tawc/N` for F-Droid's
   build; a reproducibility failure names the differing APK entry.

## Debuggability over size

Release builds run R8 (shrink + optimize, `isMinifyEnabled`/`isShrinkResources` in `app/build.gradle.kts`) because F-Droid review asked for it; the APK drops ~29 → ~15 MB. `proguard-rules.pro` sets `-dontobfuscate` and keeps `LineNumberTable`, so user-reported Java traces stay readable without mapping.txt (inlined frames may need `retrace` with the build's mapping to expand). Native libs still ship unstripped (`packaging.jniLibs.keepDebugSymbols`) so device tombstones come out symbolized. New JNI/reflection entry points need keep rules in `proguard-rules.pro`.

## Keystore

- The signing key is load-bearing: every release must be signed with the same key or users cannot upgrade without uninstalling — which deletes their app-private distro installs (real data loss).
- Keystore lives at `$KEYSTORE_PATH` (default `~/Android/keystore.jks`) in the key-owning user's account. Keep it and its password backed up somewhere durable.

## Release notes

Changelogs are the agent's job, not the maintainer's: the agent writes and
maintains every `changelogs/<N>.txt` (and any future changelog) without
being asked, as part of release prep. Descriptions and screenshots stay
maintainer-written.

No in-repo `CHANGELOG.md`; GitHub release notes are the changelog. Revisit if another distribution channel appears.
