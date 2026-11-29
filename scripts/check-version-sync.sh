#!/bin/bash
# Verify the few files that have to name the app version agree with
# `versionName` in app/build.gradle.kts, which is the single source.
#
# Run it after bumping the version (notes/release.md drives this). It only
# reports; it never edits.
#
# Errors (exit 1) mean a file names the wrong version. Warnings mean a file
# is present and correctly versioned but still holds placeholder text.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

GRADLE="$ROOT_DIR/app/build.gradle.kts"
VERSION="$(sed -n 's/^ *versionName *= *"\([^"]*\)".*/\1/p' "$GRADLE" | head -1)"
[ -n "$VERSION" ] || { echo "ERROR: no versionName in $GRADLE" >&2; exit 1; }
echo "app version: $VERSION (from app/build.gradle.kts)"

errors=0
warnings=0
err() { echo "ERROR: $*" >&2; errors=$((errors + 1)); }
warn() { echo "warning: $*" >&2; warnings=$((warnings + 1)); }

# F-Droid reads one changelog per versionCode straight out of the repo.
# Each release adds a file; older ones stay for older releases.
CHANGELOG="$ROOT_DIR/fastlane/metadata/android/en-US/changelogs/$VERSION.txt"
if [ ! -f "$CHANGELOG" ]; then
    err "missing ${CHANGELOG#"$ROOT_DIR"/} — F-Droid shows no changelog for v$VERSION"
elif grep -q "TODO(" "$CHANGELOG"; then
    warn "${CHANGELOG#"$ROOT_DIR"/} still holds placeholder text"
elif [ "$(wc -c <"$CHANGELOG")" -gt 500 ]; then
    err "${CHANGELOG#"$ROOT_DIR"/} exceeds F-Droid's 500-character limit"
fi

if [ "$errors" -gt 0 ]; then
    echo "$errors error(s), $warnings warning(s)" >&2
    exit 1
fi
echo "version references consistent${warnings:+ ($warnings warning(s))}"
