#!/usr/bin/env bash
# Build Cutting Floor binary RPM and SRPM from this repository.
#
# Usage: packaging/build-rpm.sh [--worktree]
#   --worktree   package the current working tree even if git HEAD is clean
#
# Default source selection:
#   * git HEAD via `git archive` when HEAD exists and the working tree is clean;
#   * the working tree (excluding build/, dist/, .git/ and package artifacts)
#     when there are no commits yet or uncommitted changes are present.
#
# Outputs: dist/cutting-floor-<version>-<release>.<dist>.<arch>.rpm,
#          dist/cutting-floor-<version>-<release>.<dist>.src.rpm,
#          dist/SHA256SUMS.txt (binary RPM checksum).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SPEC="$ROOT/packaging/cutting-floor.spec"
RPMBUILD_DIR="${RPMBUILD_DIR:-$HOME/rpmbuild}"
SOURCES_DIR="$RPMBUILD_DIR/SOURCES"
SPECS_DIR="$RPMBUILD_DIR/SPECS"
SRPMS_DIR="$RPMBUILD_DIR/SRPMS"
DIST_DIR="$ROOT/dist"

FORCE_WORKTREE=0

usage() {
    sed -n '2,15p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

for arg in "$@"; do
    case "$arg" in
        --worktree) FORCE_WORKTREE=1 ;;
        -h|--help)  usage; exit 0 ;;
        *) echo "error: unknown argument: $arg (try --help)" >&2; exit 2 ;;
    esac
done

die() { echo "error: $*" >&2; exit 1; }
note() { echo "==> $*"; }

[[ -f "$SPEC" ]] || die "spec file not found: $SPEC"
command -v rpmbuild >/dev/null 2>&1 || die "rpmbuild not found (install it with: sudo dnf install rpm-build)"

cd "$ROOT"

NAME="$(sed -n 's/^Name:[[:space:]]*//p' "$SPEC" | head -n 1 | tr -d '[:space:]')"
VERSION="$(sed -n 's/^Version:[[:space:]]*//p' "$SPEC" | head -n 1 | tr -d '[:space:]')"
[[ -n "$NAME" && -n "$VERSION" ]] || die "could not read Name/Version from $SPEC"

TOP_DIR="${NAME}-${VERSION}"
TARBALL="$SOURCES_DIR/${TOP_DIR}.tar.gz"

mkdir -p "$SOURCES_DIR" "$SPECS_DIR" "$SRPMS_DIR" "$DIST_DIR"
rm -f "$TARBALL"

# ---------------------------------------------------------------------------
# 1. Clean source tarball with top-level directory cutting-floor-<version>/
# ---------------------------------------------------------------------------
use_git=0
if [[ "$FORCE_WORKTREE" -eq 0 ]] && command -v git >/dev/null 2>&1 \
        && git -C "$ROOT" rev-parse --verify --quiet HEAD >/dev/null 2>&1; then
    if [[ -z "$(git -C "$ROOT" status --porcelain --untracked-files=normal)" ]]; then
        use_git=1
    else
        echo "note: git working tree has uncommitted changes; packaging the working tree instead of HEAD" >&2
    fi
fi

if [[ "$use_git" -eq 1 ]]; then
    note "Creating source tarball from git HEAD: $TARBALL"
    git -C "$ROOT" archive --format=tar.gz --prefix="${TOP_DIR}/" -o "$TARBALL" HEAD
else
    note "Creating source tarball from working tree: $TARBALL"
    stage="$(mktemp -d "${TMPDIR:-/tmp}/cutting-floor-src.XXXXXX")"
    trap 'rm -rf "$stage"' EXIT
    mkdir -p "$stage/$TOP_DIR"
    tar -C "$ROOT" -cf - \
        --exclude='./.git' \
        --exclude='./.git/*' \
        --exclude='./build' \
        --exclude='./build-*' \
        --exclude='./cmake-build-*' \
        --exclude='./dist' \
        --exclude='./rpmbuild' \
        --exclude='./testdata' \
        --exclude='./tests/output' \
        --exclude='./tests/tmp' \
        --exclude='./.cache' \
        --exclude='./__pycache__' \
        --exclude='*.rpm' \
        --exclude='*.src.rpm' \
        --exclude='*.tar.gz' \
        --exclude='*.tar.xz' \
        --exclude='*.AppImage' \
        --exclude='compile_commands.json' \
        --exclude='*.pyc' \
        --exclude='*.swp' \
        --exclude='*~' \
        . | tar -C "$stage/$TOP_DIR" -xf -
    tar -C "$stage" -czf "$TARBALL" "$TOP_DIR"
    rm -rf "$stage"
    trap - EXIT
fi

# ---------------------------------------------------------------------------
# 2. Sanity checks on the tarball
# ---------------------------------------------------------------------------
contents="$(tar -tzf "$TARBALL")"
if grep -Eq "^${TOP_DIR}/(\.git|build[^/]*|dist|rpmbuild)(/|$)" <<<"$contents"; then
    die "source tarball contains excluded build or VCS directories"
fi
for required in \
    "$TOP_DIR/CMakeLists.txt" \
    "$TOP_DIR/LICENSE" \
    "$TOP_DIR/README.md" \
    "$TOP_DIR/src/main.cpp" \
    "$TOP_DIR/src/mainwindow.cpp" \
    "$TOP_DIR/assets/cutting-floor.desktop" \
    "$TOP_DIR/packaging/cutting-floor.spec"; do
    if ! grep -Fxq "$required" <<<"$contents"; then
        die "source tarball is missing required file: $required"
    fi
done

# ---------------------------------------------------------------------------
# 3. rpmbuild
# ---------------------------------------------------------------------------
cp -f "$SPEC" "$SPECS_DIR/${NAME}.spec"
marker="$(mktemp "${TMPDIR:-/tmp}/cutting-floor-rpm-marker.XXXXXX")"
trap 'rm -f "$marker"' EXIT

note "Running rpmbuild -ba ${NAME}.spec"
rpmbuild -ba "$SPECS_DIR/${NAME}.spec" \
    --define "_topdir $RPMBUILD_DIR" \
    --define "_sourcedir $SOURCES_DIR" \
    --define "_specdir $SPECS_DIR" \
    --define "_builddir $RPMBUILD_DIR/BUILD" \
    --define "_rpmdir $RPMBUILD_DIR/RPMS" \
    --define "_srcrpmdir $SRPMS_DIR" \
    --define "_buildrootdir $RPMBUILD_DIR/BUILDROOT"

# ---------------------------------------------------------------------------
# 4. Collect artifacts into dist/ and write SHA256SUMS.txt
# ---------------------------------------------------------------------------
mapfile -t built_rpms < <(find "$RPMBUILD_DIR/RPMS" -type f \
    -name "${NAME}-${VERSION}-*.rpm" ! -name '*.src.rpm' -newer "$marker" | sort)
mapfile -t built_srpms < <(find "$SRPMS_DIR" -maxdepth 1 -type f \
    -name "${NAME}-${VERSION}-*.src.rpm" -newer "$marker" | sort)

[[ ${#built_rpms[@]} -gt 0 ]] || die "rpmbuild produced no binary RPM"
[[ ${#built_srpms[@]} -gt 0 ]] || die "rpmbuild produced no SRPM"

shopt -s nullglob
rm -f "$DIST_DIR/${NAME}-${VERSION}-"*.rpm "$DIST_DIR/SHA256SUMS.txt"
shopt -u nullglob

binary_names=()
for f in "${built_rpms[@]}" "${built_srpms[@]}"; do
    cp -f "$f" "$DIST_DIR/"
done
for f in "${built_rpms[@]}"; do
    binary_names+=("$(basename "$f")")
done
(
    cd "$DIST_DIR"
    sha256sum "${binary_names[@]}" > SHA256SUMS.txt
)

note "Artifacts in $DIST_DIR:"
ls -lh "$DIST_DIR"
note "SHA256SUMS.txt:"
cat "$DIST_DIR/SHA256SUMS.txt"
note "Build complete."
