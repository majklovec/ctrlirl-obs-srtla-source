#!/usr/bin/env bash
# Installs the built plugin into OBS's plugin directory. Run from anywhere;
# all paths are resolved relative to the repository root.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PLUGIN_DIR="$HOME/.config/obs-studio/plugins/ctrlirl-obs-srtla-source"

SO="$REPO_ROOT/build_x86_64/ctrlirl-obs-srtla-source.so"
if [ ! -f "$SO" ]; then
    echo "error: $SO not found; build the plugin first" >&2
    exit 1
fi

install -Dm755 "$SO" "$PLUGIN_DIR/bin/64bit/ctrlirl-obs-srtla-source.so"
for locale in "$REPO_ROOT"/data/locale/*.ini; do
    install -Dm644 "$locale" "$PLUGIN_DIR/data/locale/$(basename "$locale")"
done

echo "Installed $SO -> $PLUGIN_DIR"
