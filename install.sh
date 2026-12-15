#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
DEST="/home/deck/homebrew/plugins/DeckRec-Pro"

if [ "$(id -u)" -ne 0 ]; then
  exec sudo "$0" "$@"
fi

rm -rf "$DEST"
mkdir -p "$DEST" "$DEST/dist" "$DEST/bin" "$DEST/py_modules"
cp "$ROOT/plugin.json" "$ROOT/package.json" "$ROOT/main.py" "$ROOT/LICENSE" "$ROOT/README.md" "$DEST/"
cp "$ROOT/dist/index.js" "$DEST/dist/"
cp "$ROOT/bin/deckrec-engine" "$DEST/bin/"
chmod 0755 "$DEST/bin/deckrec-engine"
if [ -f "$ROOT/bin/deckrec-core" ]; then
  cp "$ROOT/bin/deckrec-core" "$DEST/bin/"
  chmod 0755 "$DEST/bin/deckrec-core"
fi
cp "$ROOT/py_modules/"*.py "$DEST/py_modules/"

# Recent DRM kernels only return GEM handles from MODE_GETFB2 to DRM master
# or CAP_SYS_ADMIN clients; without it plane capture silently yields black
# frames. Grant the engine the minimum capability it needs at install time.
if command -v setcap >/dev/null 2>&1; then
  setcap cap_sys_admin+ep "$DEST/bin/deckrec-engine" \
    && echo "setcap cap_sys_admin+ep applied to bin/deckrec-engine." \
    || echo "WARNING: setcap failed; recording may produce black frames on newer kernels."
else
  echo "WARNING: setcap not found; run 'sudo setcap cap_sys_admin+ep $DEST/bin/deckrec-engine' manually."
fi

systemctl restart plugin_loader.service
echo "DeckRec Pro installed into $DEST and Decky PluginLoader restarted."
