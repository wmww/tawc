#!/bin/bash
# Build me.phie.tawc in the rig the way F-Droid's buildserver does:
# fdroiddata master's recipe, `fdroid build --server`, a fresh builder VM
# per build. Long: an hour or more, plus `vm.sh up` the first time.
#
#   build.sh [verify|release] [--commit <ref>]
#   build.sh reproduce --apk <signed.apk> [--commit <ref>]
#
#   verify    does the recipe still build? Builds the working tree,
#             dirty or not.
#   release   build the APK we publish, from a clean tree; copies it to
#             app/build/outputs/apk/release/. Rebuilds the builder first
#             if it is over a day old, so its packages match what
#             F-Droid's will have.
#   reproduce rebuild and check against a signed APK with the
#             `apksigcopier compare` that fdroidserver's `Binaries:`
#             check runs.
#
# The recipe is edited only to build the commit under test from a local
# copy of this repo and to drop `Binaries:`, which unreleased commits
# don't have.
set -euo pipefail
# shellcheck source=lib.sh
source "$(cd "$(dirname "$0")" && pwd)/lib.sh"

MODE=verify
COMMIT=HEAD
REFERENCE_APK=
while [ $# -gt 0 ]; do
    case "$1" in
        verify|release|reproduce) MODE="$1"; shift ;;
        --commit) COMMIT="$2"; shift 2 ;;
        --apk) REFERENCE_APK="$2"; shift 2 ;;
        *) sed -n '6,7s/^# \{0,1\}//p' "$0" >&2; exit 2 ;;
    esac
done
if [ "$MODE" = reproduce ]; then
    [ -f "$REFERENCE_APK" ] || { echo "reproduce needs --apk <signed.apk>" >&2; exit 1; }
    command -v apksigcopier >/dev/null || { echo "reproduce needs apksigcopier" >&2; exit 1; }
    # apksigcopier runs apksigner, which lives in the SDK's build-tools.
    bt="$(ls -d "${ANDROID_HOME:-$HOME/Android/Sdk}"/build-tools/* 2>/dev/null | sort -V | tail -1)"
    [ -n "$bt" ] || { echo "reproduce needs Android build-tools (apksigner)" >&2; exit 1; }
    export PATH="$bt:$PATH"
fi

REPO="$FDROID_REPO_DIR"
STATE="$FDROID_STATE_DIR"

if [ "$MODE" = release ] && [ -n "$(git -C "$REPO" status --porcelain)" ]; then
    echo "release needs a clean working tree (the tag has to build the" >&2
    echo "same source F-Droid will fetch)" >&2
    exit 1
fi

"$FDROID_SCRIPT_DIR/vm.sh" up
if [ "$MODE" = release ] \
        && [ $(( $(date +%s) - $(cat "$STATE/makebs-done") )) -gt 86400 ]; then
    "$FDROID_SCRIPT_DIR/vm.sh" makebs
fi

SHA="$(git -C "$REPO" rev-parse "$COMMIT^{commit}")"
# verify tests the working tree: snapshot a dirty one as a commit object.
# This touches no ref, index or branch in the working repo.
if [ "$MODE" = verify ] && [ "$COMMIT" = HEAD ] \
        && [ -n "$(git -C "$REPO" status --porcelain)" ]; then
    export GIT_INDEX_FILE="$STATE/wip-index"
    rm -f "$GIT_INDEX_FILE"
    git -C "$REPO" read-tree HEAD
    git -C "$REPO" add -A
    tree="$(git -C "$REPO" write-tree)"
    SHA="$(git -C "$REPO" commit-tree "$tree" -p HEAD -m 'fdroid rig: uncommitted working tree')"
    unset GIT_INDEX_FILE
    echo "working tree is dirty: building snapshot $SHA"
fi
VERSION="$(git -C "$REPO" show "$SHA:app/build.gradle.kts" \
    | sed -n 's/^ *versionName *= *"\([^"]*\)".*/\1/p' | head -1)"
[ -n "$VERSION" ] || { echo "no versionName in $SHA:app/build.gradle.kts" >&2; exit 1; }
APP="me.phie.tawc:$VERSION"

# Production clones the GitHub repo, in the host VM and again in the
# builder. Here the source is a fresh bare repo in the host VM holding the
# tags and the commit under test (also its default branch, so
# fdroidserver's `set-head --auto` works). The builder fetches it from git
# daemon at 192.168.121.1, the host VM's address on vagrant-libvirt's
# network; that network only exists while a builder runs, so the host VM
# maps the URL to the local path instead.
echo "==> staging $SHA as $APP"
fdroid_vm_ssh 'rm -rf ~/tawc.git ~/fdroiddata/build/me.phie.tawc && git init --quiet --bare -b rig ~/tawc.git
git config --global url./home/fdroid/tawc.git.insteadOf git://192.168.121.1/tawc.git'
GIT_SSH_COMMAND="$(fdroid_vm_git_ssh)" git -C "$REPO" push --quiet --force \
    ssh://fdroid@127.0.0.1/home/fdroid/tawc.git "+$SHA:refs/heads/rig" '+refs/tags/*:refs/tags/*'

# Production's build.sh pulls fdroiddata master before every build.
fdroid_vm_ssh 'bash -s' <<'VMEOF'
set -euo pipefail
for delay in 10 30 90 270 0; do
    git -C ~/fdroiddata fetch --quiet --depth 1 origin master && break
    [ "$delay" = 0 ] && exit 1
    sleep "$delay"
done
git -C ~/fdroiddata reset --quiet --hard FETCH_HEAD
rm -f ~/fdroiddata/unsigned/me.phie.tawc_* ~/fdroiddata/tmp/me.phie.tawc_*
VMEOF

# fdroiddata's recipe builds GitHub tags. If it has no entry for this
# version yet, add the one `fdroid checkupdates` will: a copy of the last
# entry with the version fields replaced and `disable` dropped. Then point
# that entry at the commit under test.
RECIPE=fdroiddata/metadata/me.phie.tawc.yml
rewrite="$(cat <<'PYEOF'
import re, sys
ver, sha = sys.argv[1:3]
lines = sys.stdin.read().rstrip("\n").split("\n")
b = lines.index("Builds:")
starts = [i for i in range(b + 1, len(lines)) if lines[i].startswith("  - ")]
end = next(i for i in range(b + 1, len(lines))
           if lines[i] and not lines[i].startswith(" "))
last = lines[starts[-1]:end]
while last and not last[-1]:
    last.pop()
code = re.search(r"versionCode: (\d+)", "\n".join(last)).group(1)
if code != ver:
    new = []
    for l in last:
        if l.startswith("    disable:"):
            continue
        l = re.sub(r"^(  - versionName: ).*", rf"\1'{ver}'", l)
        l = re.sub(r"^(    versionCode: ).*", rf"\g<1>{ver}", l)
        new.append(l)
    at = starts[-1] + len(last)
    lines[at:at] = [""] + new
    print(f"added a v{ver} build entry from the v{code} one", file=sys.stderr)
    starts[-1], last = at + 1, new
elif "    disable:" in "\n".join(last):
    sys.exit(f"fdroiddata disabled the v{ver} entry; fix it upstream first")
i = next(i for i, l in enumerate(last) if l.startswith("    commit: "))
lines[starts[-1] + i] = f"    commit: {sha}"
text = "\n".join(lines)
text = re.sub(r"(?m)^CurrentVersion: .*", f"CurrentVersion: '{ver}'", text)
text = re.sub(r"(?m)^CurrentVersionCode: .*", f"CurrentVersionCode: {ver}", text)
text = re.sub(r"(?m)^Repo: .*", "Repo: git://192.168.121.1/tawc.git", text)
print(text)
PYEOF
)"
recipe="$(fdroid_vm_ssh cat "$RECIPE" | python3 -I -c "$rewrite" "$VERSION" "$SHA")"

recipe="$(sed '/^Binaries: /d' <<<"$recipe")"
fdroid_vm_ssh "cat > $RECIPE" <<<"$recipe"
fdroid_vm_ssh "grep -n '^Repo:\|^Binaries:\|commit:' $RECIPE | tail -3"

fdroid_vm_ssh 'cat > /tmp/rig-build.sh' <<'VMEOF'
set -e
app="$1"
git daemon --reuseaddr --export-all --base-path="$HOME" "$HOME/tawc.git" &
trap 'kill $(jobs -p) 2>/dev/null' EXIT
cd ~/fdroiddata
# as production's build.sh does; serverwebroot comes from its deploy
# secrets and is unused by builds
chmod 0600 config.yml config/*.yml config/*/*.yml 2>/dev/null || true
export serverwebroot=/tmp
fdroid build --server --verbose "$app"
# fdroid build exits 0 when an app fails; only the output counts.
test -f ~/fdroiddata/unsigned/"${app/:/_}".apk
VMEOF

mkdir -p "$STATE/logs"
LOG="$STATE/logs/$MODE-$(date +%Y%m%d-%H%M%S).log"
echo "==> fdroid build --server $APP; log: ${LOG#"$REPO"/}"
set +e
fdroid_vm_ssh bash -l /tmp/rig-build.sh "$APP" 2>&1 | tee "$LOG"
status="${PIPESTATUS[0]}"
set -e
"$FDROID_SCRIPT_DIR/vm.sh" trim
[ "$status" = 0 ] || { echo "build failed ($status); log: ${LOG#"$REPO"/}" >&2; exit "$status"; }

[ "$MODE" = verify ] && exit 0
OUT="$REPO/app/build/outputs/apk/release/me.phie.tawc_$VERSION-unsigned.apk"
[ "$MODE" = reproduce ] && OUT="$STATE/me.phie.tawc_$VERSION-rebuilt.apk"
mkdir -p "$(dirname "$OUT")"
fdroid_vm_ssh "cat ~/fdroiddata/unsigned/me.phie.tawc_$VERSION.apk" > "$OUT"
[ -s "$OUT" ] || { rm -f "$OUT"; echo "no unsigned APK in the VM" >&2; exit 1; }
if [ "$MODE" = release ]; then
    echo "==> unsigned APK: ${OUT#"$REPO"/}"
    echo "    sign it with: scripts/build-release-apk.sh --apk <that file>"
    exit 0
fi
# fdroidserver's verify_apks: copy the signature onto the rebuild and
# check it still verifies.
if apksigcopier compare "$REFERENCE_APK" --unsigned "$OUT"; then
    echo "==> reproduced: the rebuild matches ${REFERENCE_APK##*/}"
else
    echo "==> NOT reproduced; differing entries:" >&2
    "$FDROID_SCRIPT_DIR/compare-apks.py" "$REFERENCE_APK" "$OUT" >&2 || true
    exit 1
fi
