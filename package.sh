#!/usr/bin/env bash
# Assemble the distributable Vicord package under dist/vicord/ and zip it.
# Does not install into the game's mods folder.
set -euo pipefail
cd "$(dirname "$0")"
MOD_DIR="$(pwd)"
# Standalone repo (GitHub checkout): dist/ lives inside the repo root. Inside the gta6-modding
# workspace (mods/vicord): keep using <workspace>/dist/vicord for the existing tooling.
if [ -d "$MOD_DIR/../../mods/vicord" ] && [ "$(cd "$MOD_DIR/../../mods/vicord" && pwd -P)" = "$MOD_DIR" ]; then
  WS_ROOT="$(cd "$MOD_DIR/../.." && pwd)"
  DIST="$WS_ROOT/dist/vicord"
else
  WS_ROOT="$MOD_DIR"
  DIST="$MOD_DIR/dist"
fi
PKG="$DIST/package"
VERSION="$(sed -n 's/^version[[:space:]]*=[[:space:]]*"\(.*\)"/\1/p' mod.toml | head -1)"
VERSION="${VERSION:-0.1.0}"

for f in mod.toml libvicord.so vicord-helper icon.png README.md; do
  if [ ! -f "$f" ]; then
    echo "error: missing $MOD_DIR/$f (run ./build.sh first)" >&2
    exit 1
  fi
done
for d in fonts assets/icons; do
  if [ ! -d "$d" ]; then
    echo "error: missing $MOD_DIR/$d" >&2
    exit 1
  fi
done

rm -rf "$PKG"
mkdir -p "$PKG/LICENSES"

cp mod.toml libvicord.so vicord-helper icon.png README.md "$PKG/"
chmod +x "$PKG/libvicord.so" "$PKG/vicord-helper"
cp -r fonts "$PKG/fonts"
mkdir -p "$PKG/assets"
cp -r assets/icons "$PKG/assets/icons"
if [ -d assets/emoji ]; then
  mkdir -p "$PKG/assets/emoji"
  # Bundle the emoji index, shortcode names, PNGs and README (the download helper script is not needed at runtime).
  cp assets/emoji/index.tsv "$PKG/assets/emoji/" 2>/dev/null || true
  cp assets/emoji/names.tsv "$PKG/assets/emoji/" 2>/dev/null || true
  cp assets/emoji/README.md "$PKG/assets/emoji/" 2>/dev/null || true
  cp assets/emoji/*.png "$PKG/assets/emoji/" 2>/dev/null || true
fi

# --- Licences -------------------------------------------------------------------------------------
# Vicord / helper (MIT OR Apache-2.0)
cp LICENSE-MIT "$PKG/LICENSES/Vicord-LICENSE-MIT.txt"
cp LICENSE-APACHE "$PKG/LICENSES/Vicord-LICENSE-APACHE.txt"
# Serein + its vendored components (keep relative layout, licences and notices).
mkdir -p "$PKG/LICENSES/serein"
if [ -d helper/third_party/serein ]; then
  while IFS= read -r -d '' f; do
    rel="${f#helper/third_party/serein/}"
    mkdir -p "$PKG/LICENSES/serein/$(dirname "$rel")"
    cp "$f" "$PKG/LICENSES/serein/$rel"
  done < <(find helper/third_party/serein -type f \
    \( -iname 'LICENSE*' -o -iname 'NOTICE*' -o -iname 'COPYING*' -o -iname 'THIRD_PARTY_NOTICES*' -o -iname 'VENDORED.md' \) -print0)
fi
# Fonts and assets.
cp fonts/Inter-OFL.txt "$PKG/LICENSES/Inter-OFL.txt"
[ -f assets/icons/Phosphor-LICENSE.txt ] && cp assets/icons/Phosphor-LICENSE.txt "$PKG/LICENSES/Phosphor-LICENSE.txt"
[ -f assets/icons/LICENSE-SIMPLE-ICONS ] && cp assets/icons/LICENSE-SIMPLE-ICONS "$PKG/LICENSES/Phosphor-Simple-Icons-CC0.txt"
# Twemoji licences (CC-BY 4.0 graphics, MIT code): prefer copies next to the assets, else our copies.
mkdir -p "$PKG/LICENSES/twemoji"
for name in LICENSE-GRAPHICS LICENSE-UNICODE LICENSE-CODE LICENSE; do
  [ -f "assets/emoji/$name" ] && cp "assets/emoji/$name" "$PKG/LICENSES/twemoji/$name"
done
for name in Twemoji-CC-BY-4.0.txt Twemoji-LICENSE-MIT.txt; do
  if [ ! -f "licenses/$name" ]; then
    echo "error: missing $MOD_DIR/licenses/$name" >&2
    exit 1
  fi
  cp "licenses/$name" "$PKG/LICENSES/twemoji/$name"
done
# Native/helper dependency licence texts that are not vendored under helper/third_party:
# RNNoise denoiser (nnnoiseless), BoringSSL composite + btls/wreq wrappers, Opus/libopus + opus2.
for name in \
  nnnoiseless-COPYING.txt \
  libopus-COPYING.txt \
  opus2-LICENSE-MIT.txt \
  BoringSSL-LICENSE.txt \
  btls-LICENSE.txt \
  btls-sys-LICENSE-MIT.txt \
  wreq-LICENSE.txt; do
  if [ ! -f "licenses/$name" ]; then
    echo "error: missing $MOD_DIR/licenses/$name" >&2
    exit 1
  fi
  cp "licenses/$name" "$PKG/LICENSES/$name"
done

cat > "$PKG/LICENSES/README.txt" <<'EOF'
Vicord third-party licences
===========================
- Vicord-LICENSE-MIT.txt / Vicord-LICENSE-APACHE.txt: Vicord's own code and helper (MIT OR
  Apache-2.0).
- serein/: Serein (MIT OR Apache-2.0) and the licence files / THIRD_PARTY_NOTICES.md from the
  vendored Serein fork (Discord protocol, gateway, API, voice, model crates and vendored davey /
  hpke-rs components).
- Inter-OFL.txt: Inter font, SIL Open Font License 1.1.
- Phosphor-LICENSE.txt: Phosphor icon set (MIT).
- Phosphor-Simple-Icons-CC0.txt: Simple Icons (CC0 1.0) used for the Discord mark in the app icon.
- twemoji/: Twemoji graphics (CC-BY 4.0) and code/Unicode mapping licence (MIT).
- nnnoiseless-COPYING.txt: RNNoise denoiser crate (nnnoiseless 0.5.2) and RNNoise/Xiph components,
  BSD-3-Clause style licence.
- BoringSSL-LICENSE.txt: BoringSSL composite licence (as bundled by the btls 0.5.6 fork used by
  wreq for HTTPS).
- btls-LICENSE.txt / btls-sys-LICENSE-MIT.txt: btls and btls-sys Rust crates (Apache-2.0 / MIT).
- wreq-LICENSE.txt: wreq HTTP client crate (Apache-2.0).
- libopus-COPYING.txt: libopus (Opus audio codec), BSD-style licence with patent notes.
- opus2-LICENSE-MIT.txt: opus2 Rust bindings crate (MIT).
EOF

cp INSTALL.txt "$DIST/INSTALL.txt" 2>/dev/null || true
rm -f "$DIST/Vicord-$VERSION.zip"
(cd "$DIST" && rm -f "Vicord-$VERSION.zip" && zip -qr "Vicord-$VERSION.zip" package)

echo "== dist/vicord =="
find "$PKG" -maxdepth 2 -type f | sort | sed "s|$DIST/||"
ls -lh "$DIST/Vicord-$VERSION.zip"
