# Reproducible Builds

F-Droid rebuilds each `vN` tag from source, checks the result against
`tawc-vN.apk` on GitHub, and distributes *that* APK, signed with the
maintainer's key. First done for v3; fdroiddata CI confirmed the match
on its own runner.

Why: F-Droid never changes an app's signing key after it has shipped one.
Two signing lineages would force users to uninstall to switch channels,
and uninstalling deletes their distros. One lineage removes that trap.

Process: [release.md](release.md). Rig: [building.md](building.md)
("F-Droid buildserver rig").

## Approach: F-Droid's own buildserver, run locally

Release APKs are built by `scripts/fdroid/build.sh release`, which runs
F-Droid's production build setup on this machine: a Debian trixie VM set
up as their buildserver host, running fdroidserver master's
`makebuildserver` and `fdroid build --server` on fdroiddata's recipe. The
build happens in the nested libvirt builder VM, restored from a clean
snapshot, at their path (`/home/vagrant/build/me.phie.tawc`). Build paths
and toolchains then match by construction, with no `-ffile-prefix-map` /
`--remap-path-prefix` plumbing through ~25 autotools/meson/cargo builds.
Unstripped native libs are fine for the same reason.

Production's setup is public: `gitlab.com/fdroid/fdroid-bootstrap-buildserver`
(ansible; `group_vars/production/public.yml` and the dependency roles it
pins) plus fdroidserver's `buildserver/`. `scripts/fdroid/provision.sh`
follows it. Known deviations, all believed not to affect output:

- builder memory 32 GB, not 65536 MB (`FDROID_BUILDER_MEMORY_MB`); the
  30 vCPUs match
- CPU model: production's hardware is unknown; ours passes the host CPU
  through to both VM layers
- network: our IP, not theirs, so a host that blocks or drops F-Droid's
  builders won't show here
- timing: production rebuilds the builder weekly; `release` rebuilds it
  when over a day old, so packages can differ by days

First check (2026-12-02): v7 rebuilt here matched the published
`tawc-v7.apk` (1261/1261 entries, `apksigcopier compare` passes), so its
F-Droid failure was only the download.

v4–v7 were built in a podman container running F-Droid's buildserver
*image* on the dev host instead. It shared the host kernel, which is how
v6 broke (below), and it never ran the `--server` path.

Dev-machine builds are deliberately not reproducible. Before this,
an Arch build vs an F-Droid-image build (v2) differed in 39 of 1359
entries, all native: embedded build dirs (RUNPATHs, debug info, panic
paths, X11 `Compose` includes), tar metadata, and GCC 16 vs Debian's 14.
v1 and v2 can never reproduce.

The rig needs no keys, so the agent runs it; the maintainer only signs.
F-Droid's independent rebuild is the check that the signed binary
matches the tagged source.

## What makes it deterministic

- `scripts/lib/repro.sh` is the single source of `SOURCE_DATE_EPOCH`
  (HEAD's commit time, 0 outside git) and the tar flags (`repro_tar`:
  fixed order, owner, modes, mtime). Gradle exports the epoch onto every
  `Exec` task and uses the flags for `packDebootstrap`, `packLibhybris`
  and `packXwaylandShare`. Runtime extractors read only names, link
  targets and the exec bit, so normalising the rest is safe.
- `fdroid build` runs `git clean -dffx`, so every run builds the whole
  native stack from scratch.
- Checked 2026-09-18 in the old container rig: cold vs warm caches and
  6 vs 24 cores (CPU affinity only) gave byte-identical APKs. None of
  the usual suspects (`__DATE__`, hostname, parallel link order, AGP
  packaging order, Rust) showed up.
- v6 failed F-Droid's check because the dev host's qemu-aarch64 binfmt
  leaked into the container and ran the static sftp-server's configure
  test programs, so configure decided it was not cross compiling. The VM
  rig has its own kernel, so this can't recur there, but autotools
  builds should still pass `--build` so they always take the cross path,
  and preset any `AC_RUN_IFELSE` answer that matters.
- `scripts/fdroid/compare-apks.py A B` compares entry by entry, ignoring
  the signing block, for finding which entry differs.

## Signing

`scripts/build-release-apk.sh --apk <unsigned>` signs without
re-aligning and gates on `apksigcopier compare`. Two non-default
apksigner flags are needed to survive that comparison:

- `--v1-signing-enabled false`: apksigner sets the UTF-8 name flag on
  the three v1 META-INF entries and apksigcopier does not, which breaks
  the v3 digest. minSdk is 29, so v1 was dead weight.
- `--alignment-preserved true`: build-tools 35 apksigner re-aligns
  native libs to 16 KB; apksigcopier and AGP use 4 bytes / 4 KB pages.

Both apply to the plain signing path too. The certificate is unchanged
from v2, so updates install over it.

## Recipe

fdroiddata's `metadata/me.phie.tawc.yml` carries `Binaries:` (the `v%v`/`tawc-v%v.apk`
GitHub asset pattern) and `AllowedAPKSigningKeys:` (`0b2262d2…`, the
release cert's SHA-256). The asset name must match exactly, and a
published asset must never be replaced.

`scripts/fdroid/build.sh reproduce --apk <signed.apk> --commit vN`
rebuilds the tag and runs the check fdroidserver's `Binaries:` step runs
(`apksigcopier compare`: transplant the signature onto the rebuild, then
it must still verify), printing the differing entries if it fails.
fdroidserver's own step can't be used locally: it downloads the binary
inside the builder VM, which would need the URL served and trusted there.

## Risks

- **Builder drift.** The builder is plain trixie at build time, so a
  trixie update between our build and theirs can change the output
  (GCC/binutils for libhybris; a JDK point release, which feeds javac,
  is the likeliest). Build right before publishing. Failure is benign:
  F-Droid skips that version and the fix is vN+1. So far libssl, libc6,
  libexpat and openjdk 21.0.11 → 21.0.12 bumps have all still matched.
  Each F-Droid build log lists the package versions their builder
  installed; diff it against ours when a release fails to reproduce.
- **Network.** The recipe's prebuild fetches every dep (29 git repos
  from github.com and gitlab.freedesktop.org, plus libmd from Debian)
  from upstream hosts. `scripts/lib/deps.sh` retries with backoff, but a
  host that is down for longer, or blocks F-Droid's builders, still
  fails the build (v7 died fetching libmd from `archive.hadrons.org`,
  since dropped). Mirroring the freedesktop repos on GitHub as
  submodules would remove the last extra host; not done yet.
- **JDK.** The scanner deletes `gradle/gradle-daemon-jvm.properties`, so
  the build uses the builder's default JDK (21 today); the rig's builder
  tracks it.
- **Commitment.** Every release must reproduce or it does not reach
  F-Droid. Every new native dep is a determinism suspect.
- **Tag pinning.** `checkupdates` records the tag's commit hash, and
  their build fetches the GitHub asset. Only push a tag once it is
  final, and upload `tawc-vN.apk` right after: a moved tag or a missing
  asset fails the build, and the fix is vN+1.
