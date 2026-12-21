#!/bin/bash
# Optional rootless helper: fetch Ubuntu/Debian GTK4 *development* packages with `apt-get download`
# and extract them into .deps/gtkdev. Runtime GTK4 libraries must already be installed.
# Usage: scripts/setup-gtk4-dev-local.sh
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEBS="$ROOT/.deps/debs"
SYSROOT="$ROOT/.deps/gtkdev"
mkdir -p "$DEBS" "$SYSROOT"
PACKAGES=(
  libblkid-dev libbrotli-dev libbz2-dev libcairo2-dev libdatrie-dev libegl1-mesa-dev
  libepoxy-dev libfontconfig-dev libfreetype-dev libfribidi-dev libgdk-pixbuf-2.0-dev
  libgio-2.0-dev libglib2.0-dev libglycin-2-dev libgraphene-1.0-dev libgraphite2-dev
  libgtk-4-dev libharfbuzz-dev liblcms2-dev libmount-dev libpango1.0-dev libpixman-1-dev
  libseccomp-dev libsysprof-capture-4-dev libthai-dev libvulkan-dev libwayland-dev
  libx11-dev libxcb1-dev libxcb-render0-dev libxcb-shm0-dev libxcomposite-dev
  libxcursor-dev libxdamage-dev libxext-dev libxfixes-dev libxft-dev libxi-dev
  libxinerama-dev libxkbcommon-dev libxrandr-dev pkgconf wayland-protocols
)
cd "$DEBS"
for p in "${PACKAGES[@]}"; do
    if ls "${p}"_*.deb >/dev/null 2>&1; then continue; fi
    if ! apt-get download "$p" >/dev/null 2>&1; then
        ok=0
        while read -r ver; do
            [ -n "$ver" ] || continue
            if apt-get download "${p}=${ver}" >/dev/null 2>&1; then ok=1; break; fi
        done < <(apt-cache madison "$p" | awk -F'|' '{gsub(/ /,"",$2); print $2}')
        if [ "$ok" = 0 ]; then echo "warning: could not download $p" >&2; fi
    fi
done
for f in *.deb; do dpkg-deb -x "$f" "$SYSROOT"; done
# Create symlinks to system runtime libraries for .so development symlinks, and reuse
# system libpng headers when libpng-dev is already installed.
if [ -d /usr/include/libpng16 ] && [ ! -e "$SYSROOT/usr/include/libpng16" ]; then
    ln -s /usr/include/libpng16 "$SYSROOT/usr/include/libpng16"
fi
python3 - "$SYSROOT" <<'PY'
import os, sys
root = sys.argv[1]
sysdir = '/usr/lib/x86_64-linux-gnu'
for base, dirs, files in os.walk(os.path.join(root, 'usr/lib')):
    for name in files + dirs:
        p = os.path.join(base, name)
        if not os.path.islink(p):
            continue
        tgt = os.readlink(p)
        real = os.path.normpath(os.path.join(base, tgt)) if not os.path.isabs(tgt) else os.path.join(root, tgt.lstrip('/'))
        if os.path.exists(real):
            continue
        sysp = os.path.join(sysdir, os.path.basename(real))
        if os.path.lexists(sysp):
            if os.path.lexists(real):
                os.unlink(real)
            os.symlink(sysp, real)
PY
echo "Local GTK4 dev sysroot ready at $SYSROOT"
echo "Use: source scripts/linux-env.sh && scripts/build-linux.sh"
