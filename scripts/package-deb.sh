#!/usr/bin/env bash
# Builds a .deb package with the plugin for a system-wide OBS installation
# (Debian/Ubuntu layouts, like the distro OBS plugin packages):
#   /usr/lib/<multiarch>/obs-plugins/ctrlirl-obs-srtla-source.so
#   /usr/share/obs/obs-plugins/ctrlirl-obs-srtla-source/ (locale, licenses)
# The module is a plain dlopen target of the OBS process; libobs, FFmpeg,
# OpenSSL and the C/C++ runtime come from OBS itself, so no shared-library
# dependencies beyond libc6/libstdc++6 are declared. Per-user installations
# keep using the release tarball or scripts/install.sh.
#
# Usage: scripts/package-deb.sh [-B <build-dir>] [-o <output.deb>] [-v <version>]
# Run from anywhere; defaults resolve relative to the repository root.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$REPO_ROOT/build_x86_64"
VERSION=""
OUTPUT=""

while getopts ":B:o:v:h" opt; do
    case "$opt" in
        B) BUILD_DIR="$OPTARG" ;;
        o) OUTPUT="$OPTARG" ;;
        v) VERSION="$OPTARG" ;;
        h)
            echo "Usage: $0 [-B <build-dir>] [-o <output.deb>] [-v <version>]" >&2
            exit 0
            ;;
        *)
            echo "error: unknown option -$OPTARG (see -h)" >&2
            exit 1
            ;;
    esac
done

SO="$BUILD_DIR/ctrlirl-obs-srtla-source.so"
if [ ! -f "$SO" ]; then
    echo "error: $SO not found; build the plugin first" >&2
    exit 1
fi

ARCH="$(dpkg --print-architecture 2>/dev/null || true)"
case "$ARCH" in
    amd64 | arm64) ;;
    x86_64) ARCH=amd64 ;;
    aarch64) ARCH=arm64 ;;
    *)
        echo "error: cannot determine a Debian architecture (got '${ARCH:-unknown}')" >&2
        exit 1
        ;;
esac

# The system-wide OBS plugin directory of distro packages follows the Debian
# multiarch library directory (obs-3d-effect et al. install there too).
MULTIARCH=""
if command -v dpkg-architecture >/dev/null 2>&1; then
    MULTIARCH="$(dpkg-architecture -qDEB_HOST_MULTIARCH 2>/dev/null || true)"
fi
if [ -z "$MULTIARCH" ]; then
    case "$(uname -m)" in
        x86_64) MULTIARCH=x86_64-linux-gnu ;;
        aarch64) MULTIARCH=aarch64-linux-gnu ;;
        *)
            echo "error: cannot determine the multiarch tuple (got '$(uname -m)')" >&2
            exit 1
            ;;
    esac
fi

if [ -z "$VERSION" ]; then
    # Only the top-level plugin version (two-space indent), not the
    # dependency versions nested deeper in buildspec.json.
    VERSION="$(sed -nE 's/^  "version": "([^"]*)".*/\1/p' "$REPO_ROOT/buildspec.json")"
fi
case "$VERSION" in
    [0-9]*.[0-9]*.[0-9]*) ;;
    *)
        echo "error: no valid version found in buildspec.json; pass one with -v" >&2
        exit 1
        ;;
esac

if [ -z "$OUTPUT" ]; then
    MACHINE="$(uname -m)"
    case "$MACHINE" in
        x86_64) MACHINE_TAG=x86_64 ;;
        aarch64) MACHINE_TAG=arm64 ;;
        *) MACHINE_TAG="$MACHINE" ;;
    esac
    OUTPUT="$REPO_ROOT/release/ctrlirl-obs-srtla-source-linux-$MACHINE_TAG-$VERSION.deb"
fi

# Stage the installed tree (module plus locale and license data) with CMake,
# then move the files into Debian layout locations in a package root.
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
cmake --install "$BUILD_DIR" --prefix "$WORK/staging" >/dev/null

staged_so="$(find "$WORK/staging" -type f -name 'ctrlirl-obs-srtla-source.so' -print -quit)"
[ -n "$staged_so" ] || { echo "error: the staging tree has no module" >&2; exit 1; }
staged_data="$WORK/staging/share/obs/obs-plugins/ctrlirl-obs-srtla-source"
[ -f "$staged_data/locale/en-US.ini" ] || { echo "error: staged locale data is missing" >&2; exit 1; }
[ -f "$staged_data/licenses/LICENSE-srtla.txt" ] || { echo "error: staged licenses are missing" >&2; exit 1; }

PLUGIN_SO_PATH="usr/lib/$MULTIARCH/obs-plugins/ctrlirl-obs-srtla-source.so"
DATA_PATH="usr/share/obs/obs-plugins/ctrlirl-obs-srtla-source"

PKG_ROOT="$WORK/pkg-root"
install -Dm755 "$staged_so" "$PKG_ROOT/$PLUGIN_SO_PATH"
# Carry over every locale and license notice the staging tree provides.
for file in "$staged_data"/locale/*.ini "$staged_data"/licenses/LICENSE-*.txt; do
    [ -e "$file" ] || continue
    rel="${file#"$staged_data"/}"
    install -Dm644 "$file" "$PKG_ROOT/$DATA_PATH/$rel"
done

mkdir -p "$PKG_ROOT/DEBIAN"
SIZE_KB="$(du -sk "$PKG_ROOT/usr" | cut -f1)"
cat > "$PKG_ROOT/DEBIAN/control" <<EOF
Package: ctrlirl-obs-srtla-source
Version: $VERSION
Architecture: $ARCH
Maintainer: CtrlIRL Developers <dev@ctrlirl-obs-srtla-source.local>
Installed-Size: $SIZE_KB
Depends: libc6, libstdc++6
Section: video
Priority: optional
Homepage: https://github.com/majklovec/ctrlirl-obs-srtla-source
Description: SRTLA source plugin for OBS Studio
 Bonds multiple SRT links (SRTLA) and presents the reassembled stream to OBS
 as a video and audio source. The SRTLA receiver, libsrt and OpenSSL are
 embedded in the module; at runtime only OBS's own libraries (libobs, FFmpeg,
 OpenSSL) are needed, so the package declares no dependencies beyond the C
 and C++ runtime. Installs the module into the system-wide OBS plugin
 directory and its locale and license files under the shared OBS data tree
 (see the OBS plugin documentation for the multiarch plugin path). OBS
 Flatpak and Snap need a different plugin installation method. Restart OBS
 after installing or updating.
EOF

# Record the installed files so dpkg -V can verify them later; the recorded
# paths are relative to / (the dpkg format), not to the package root itself.
(
    cd "$PKG_ROOT"
    find usr -type f -print0 | sort -z | xargs -0 md5sum
) > "$PKG_ROOT/DEBIAN/md5sums"

mkdir -p "$(dirname "$OUTPUT")"
dpkg-deb --build --root-owner-group "$PKG_ROOT" "$OUTPUT"
echo "Built $OUTPUT"