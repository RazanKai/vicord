#!/usr/bin/env bash
# Verifies the assembled Vicord package under dist/vicord/ (run package.sh first).
# Checks required runtime files, fonts, assets, emoji, the zip, and every required licence text.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
if [ -d "$ROOT/../../mods/vicord" ] && [ "$(cd "$ROOT/../../mods/vicord" && pwd -P)" = "$ROOT" ]; then
  WS_ROOT="$(cd "$ROOT/../.." && pwd)"
  DIST="$WS_ROOT/dist/vicord"
else
  DIST="$ROOT/dist"
fi
PKG="$DIST/package"
VERSION="$(sed -n 's/^version[[:space:]]*=[[:space:]]*"\(.*\)"/\1/p' "$ROOT/mod.toml" | head -1)"
VERSION="${VERSION:-0.1.0}"
ZIP="$DIST/Vicord-$VERSION.zip"

CHECKS=0
FAILED=0

pass() { CHECKS=$((CHECKS + 1)); }
fail() {
  CHECKS=$((CHECKS + 1))
  FAILED=$((FAILED + 1))
  printf 'FAIL  %s\n' "$*" >&2
}

check_file() {
  local path="$1" desc="${2:-$1}"
  if [ -s "$path" ]; then pass; else fail "missing or empty: $desc ($path)"; fi
}

check_exec() {
  local path="$1"
  if [ -x "$path" ] && [ -s "$path" ]; then pass; else fail "missing or not executable: $path"; fi
}

check_contains() {
  local path="$1" needle="$2" desc="$3"
  if [ -f "$path" ] && grep -qF -- "$needle" "$path"; then pass; else fail "$desc: '$needle' not found in $path"; fi
}

if [ ! -d "$PKG" ]; then
  echo "FAIL  package directory missing: $PKG (run ./package.sh first)" >&2
  exit 1
fi

# --- Required runtime files ------------------------------------------------------------------
for f in mod.toml libvicord.so vicord-helper icon.png README.md; do
  check_file "$PKG/$f"
done
check_exec "$PKG/libvicord.so"
check_exec "$PKG/vicord-helper"
check_contains "$PKG/mod.toml" 'library = "libvicord.so"' "mod.toml library"
check_contains "$PKG/mod.toml" 'network = true' "mod.toml network"
check_contains "$PKG/mod.toml" 'abi = "1.9"' "mod.toml abi 1.9 (title calls interface)"
check_contains "$PKG/mod.toml" 'name = "Vicord"' "mod.toml name"
check_contains "$PKG/README.md" 'Vicord' "README title"

# icon.png must be a 256x256 PNG (signature + IHDR width/height bytes).
if [ -f "$PKG/icon.png" ] && [ "$(head -c 8 "$PKG/icon.png" | od -An -tx1 | tr -d ' \n')" = "89504e470d0a1a0a" ]; then
  dims=$(python3 - "$PKG/icon.png" <<'PY'
import struct, sys
with open(sys.argv[1], 'rb') as f:
    f.seek(16)
    w, h = struct.unpack('>II', f.read(8))
print(f"{w}x{h}")
PY
)
  if [ "$dims" = "256x256" ]; then pass; else fail "icon.png is $dims, expected 256x256"; fi
else
  fail "icon.png is not a PNG"
fi

# --- Fonts ------------------------------------------------------------------------------------
for f in fonts/Inter-Regular.ttf fonts/Inter-Medium.ttf fonts/Inter-SemiBold.ttf fonts/Inter-OFL.txt; do
  check_file "$PKG/$f"
done
check_contains "$PKG/fonts/Inter-OFL.txt" 'SIL OPEN FONT LICENSE' "Inter font licence"

# --- Icons / emoji assets ---------------------------------------------------------------------
for f in assets/icons/atlas.png assets/icons/index.tsv assets/icons/Phosphor-LICENSE.txt assets/icons/LICENSE-SIMPLE-ICONS; do
  check_file "$PKG/$f"
done
check_file "$PKG/assets/emoji/index.tsv"
check_file "$PKG/assets/emoji/names.tsv"
check_file "$PKG/assets/emoji/README.md"
emoji_n=$(find "$PKG/assets/emoji" -maxdepth 1 -name '*.png' | wc -l)
if [ "$emoji_n" -ge 100 ]; then pass; else fail "only $emoji_n emoji PNGs in package (expected >= 100)"; fi
emoji_index_n=$(grep -c $'\t' "$PKG/assets/emoji/index.tsv" 2>/dev/null || echo 0)
if [ "$emoji_index_n" -ge "$emoji_n" ]; then pass; else fail "emoji index has $emoji_index_n entries but $emoji_n PNGs"; fi
emoji_names_n=$(grep -c $'\t' "$PKG/assets/emoji/names.tsv" 2>/dev/null || echo 0)
if [ "$emoji_names_n" -ge "$emoji_n" ]; then pass; else fail "emoji names has $emoji_names_n entries but $emoji_n PNGs"; fi

# --- Licences ---------------------------------------------------------------------------------
check_file "$PKG/LICENSES/README.txt"
for f in \
  LICENSES/Vicord-LICENSE-MIT.txt \
  LICENSES/Vicord-LICENSE-APACHE.txt \
  LICENSES/Inter-OFL.txt \
  LICENSES/Phosphor-LICENSE.txt \
  LICENSES/Phosphor-Simple-Icons-CC0.txt \
  LICENSES/serein/LICENSE-MIT \
  LICENSES/serein/LICENSE-APACHE \
  LICENSES/serein/THIRD_PARTY_NOTICES.md \
  LICENSES/serein/vendor/davey/LICENSE \
  LICENSES/serein/vendor/hpke-rs/LICENSE-MPL-2.0.txt \
  LICENSES/twemoji/Twemoji-CC-BY-4.0.txt \
  LICENSES/twemoji/Twemoji-LICENSE-MIT.txt \
  LICENSES/nnnoiseless-COPYING.txt \
  LICENSES/libopus-COPYING.txt \
  LICENSES/opus2-LICENSE-MIT.txt \
  LICENSES/BoringSSL-LICENSE.txt \
  LICENSES/btls-LICENSE.txt \
  LICENSES/btls-sys-LICENSE-MIT.txt \
  LICENSES/wreq-LICENSE.txt; do
  check_file "$PKG/$f"
done

# Spot-check that the added licence texts are the real ones.
check_contains "$PKG/LICENSES/nnnoiseless-COPYING.txt" 'Neither the name of the Xiph.Org Foundation' "nnnoiseless BSD-3 clause"
check_contains "$PKG/LICENSES/nnnoiseless-COPYING.txt" 'Joe Neeman' "nnnoiseless copyright"
check_contains "$PKG/LICENSES/BoringSSL-LICENSE.txt" 'BoringSSL' "BoringSSL composite licence text"
check_contains "$PKG/LICENSES/BoringSSL-LICENSE.txt" 'Apache License' "BoringSSL composite licence terms"
check_contains "$PKG/LICENSES/BoringSSL-LICENSE.txt" 'Go license' "BoringSSL support-code licence section"
check_contains "$PKG/LICENSES/libopus-COPYING.txt" 'Opus is subject to the royalty-free patent licenses' "libopus patent note"
check_contains "$PKG/LICENSES/libopus-COPYING.txt" 'Xiph.Org' "libopus copyright"
check_contains "$PKG/LICENSES/opus2-LICENSE-MIT.txt" 'Permission is hereby granted' "opus2 MIT licence"
check_contains "$PKG/LICENSES/btls-LICENSE.txt" 'Apache License' "btls Apache licence"
check_contains "$PKG/LICENSES/btls-sys-LICENSE-MIT.txt" 'Permission is hereby granted' "btls-sys MIT licence"
check_contains "$PKG/LICENSES/wreq-LICENSE.txt" 'Apache License' "wreq Apache licence"
check_contains "$PKG/LICENSES/twemoji/Twemoji-CC-BY-4.0.txt" 'Attribution 4.0 International' "Twemoji CC-BY 4.0"
check_contains "$PKG/LICENSES/twemoji/Twemoji-LICENSE-MIT.txt" 'MIT License' "Twemoji MIT"
check_contains "$PKG/LICENSES/README.txt" 'nnnoiseless' "LICENSES README mentions nnnoiseless"
check_contains "$PKG/LICENSES/README.txt" 'BoringSSL' "LICENSES README mentions BoringSSL"
check_contains "$PKG/LICENSES/README.txt" 'libopus' "LICENSES README mentions libopus"

# The native mod must not depend on VISE.
if command -v ldd >/dev/null 2>&1; then
  if ldd "$PKG/libvicord.so" 2>/dev/null | grep -qi vise; then
    fail "libvicord.so links against VISE"
  else
    pass
  fi
fi

# --- Install text + zip -----------------------------------------------------------------------
check_file "$DIST/INSTALL.txt"
check_file "$ZIP"
if [ -f "$ZIP" ] && command -v unzip >/dev/null 2>&1; then
  listing=$(unzip -Z1 "$ZIP" 2>/dev/null || true)
  for f in mod.toml libvicord.so vicord-helper icon.png README.md \
    LICENSES/BoringSSL-LICENSE.txt LICENSES/nnnoiseless-COPYING.txt LICENSES/libopus-COPYING.txt \
    LICENSES/twemoji/Twemoji-CC-BY-4.0.txt assets/emoji/index.tsv assets/emoji/names.tsv; do
    # Use a here-string (not a pipe) so grep -q exiting early cannot SIGPIPE the writer
    # under `set -o pipefail` now that the zip listing includes thousands of emoji files.
    if grep -qxF "package/$f" <<< "$listing"; then pass; else fail "zip missing package/$f"; fi
  done
else
  fail "could not list $ZIP with unzip"
fi

if [ "$FAILED" -eq 0 ]; then
  echo "check_package: $CHECKS checks passed ($PKG, $ZIP)"
  exit 0
fi
echo "check_package: $FAILED of $CHECKS checks failed" >&2
exit 1
