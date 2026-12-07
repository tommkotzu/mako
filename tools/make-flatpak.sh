#!/bin/bash
# Builds Mako as a single-file Flatpak bundle that runs on any distro with
# Flatpak (Debian, Arch, Fedora, ...). The GNOME 50 runtime brings GTK 4.22
# and libadwaita 1.9, so the host's versions don't matter.
# usage: tools/make-flatpak.sh VERSION [OUTDIR]   (run from the repository root)
# Needs: flatpak, the Flathub remote, and either flatpak-builder or
#   flatpak install --user flathub org.flatpak.Builder org.gnome.Sdk//50
# Builds the committed HEAD: uncommitted changes are not included.
set -euo pipefail
VERSION=${1:?usage: $0 VERSION [OUTDIR]}
OUT=$(readlink -f "${2:-.}")
SRC=$(git rev-parse --show-toplevel)
WORK=$SRC/_flatpak
APP=io.github.tommkotzu.Mako
mkdir -p "$WORK" "$OUT"

if command -v flatpak-builder >/dev/null; then
    FB=(flatpak-builder)
else
    FB=(flatpak run --filesystem="$SRC" --filesystem="$OUT" org.flatpak.Builder)
fi

# The manifest fetches Mako from GitHub; build this checkout's HEAD instead.
python3 - "$SRC" "$WORK/mako.json" <<'PY'
import json, subprocess, sys
src, dst = sys.argv[1], sys.argv[2]
m = json.load(open(f"{src}/build-aux/flatpak/mako.json"))
head = subprocess.check_output(["git", "-C", src, "rev-parse", "HEAD"], text=True).strip()
m["modules"][-1]["sources"] = [{"type": "git", "url": f"file://{src}", "commit": head}]
json.dump(m, open(dst, "w"), indent=2)
PY

rm -rf "$WORK/patches"; cp -r "$SRC/build-aux/flatpak/patches" "$WORK/"
cd "$WORK"
"${FB[@]}" --user --force-clean --ccache --disable-rofiles-fuse --install-deps-from=flathub \
    --state-dir="$WORK/state" --repo="$WORK/repo" \
    --default-branch=stable build mako.json
flatpak build-bundle --runtime-repo=https://dl.flathub.org/repo/flathub.flatpakrepo \
    "$WORK/repo" "$OUT/mako-$VERSION.flatpak" $APP stable
echo "$OUT/mako-$VERSION.flatpak"
