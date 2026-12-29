#!/usr/bin/env bash
# Builds and runs tests/group_toast_rule.rs against the helper's real viewmodel projection
# (reuses the helper's compiled rlibs under helper/target/release; run helper cargo test first
# so the test-support rlib exists).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${TMPDIR:-/var/tmp}/vicord-group-toast-$$.bin"
trap 'rm -f "$OUT"' EXIT

RUSTC=(rustc)
if command -v rustup >/dev/null 2>&1 && rustup toolchain list 2>/dev/null | grep -q '^1\.100\.1'; then
  RUSTC=(rustup run 1.100.1 rustc)
fi

BUILD="$ROOT/helper/target/release/build"
if [ ! -d "$BUILD" ]; then
  echo "error: $BUILD missing (run helper cargo build/test first)" >&2
  exit 1
fi

find_rlib() {
  local pattern="$1"
  find "$BUILD" -path "$pattern" -name 'lib*.rlib' 2>/dev/null | head -1
}

MODEL=$(find "$BUILD" -path '*/model/*' -name 'libmodel-*.rlib' | head -1)
SERDE=$(find "$BUILD" -path '*serde_json*' -name 'libserde_json-*.rlib' | head -1)
TIME=$(find "$BUILD" -path '*/time/*' -name 'libtime-*.rlib' | head -1)
URL=$(find "$BUILD" -path '*/url/*' -name 'liburl-*.rlib' | head -1)
TEST_SUPPORT=$(find "$BUILD" -path '*test-support*' -name 'libtest_support-*.rlib' | head -1)
if [ -z "$MODEL" ] || [ -z "$SERDE" ] || [ -z "$TIME" ] || [ -z "$URL" ] || [ -z "$TEST_SUPPORT" ]; then
  echo "error: helper rlibs not found under $BUILD (run cargo test --release in helper/)" >&2
  exit 1
fi

LIBDIRS=()
for d in "$BUILD"/*/*/out; do
  [ -d "$d" ] && LIBDIRS+=("-L" "dependency=$d")
done

# There can be two client-core rlibs (release binary vs test build); pick the one that links
# against test-support.
built=0
for CC in "$BUILD"/client-core/*/out/libclient_core-*.rlib; do
  [ -f "$CC" ] || continue
  if "${RUSTC[@]}" --edition 2024 -O "$ROOT/tests/group_toast_rule.rs" -o "$OUT" \
      "${LIBDIRS[@]}" \
      --extern client_core="$CC" \
      --extern model="$MODEL" \
      --extern serde_json="$SERDE" \
      --extern test_support="$TEST_SUPPORT" \
      --extern time="$TIME" \
      --extern url="$URL" 2>/dev/null; then
    built=1
    break
  fi
done
if [ "$built" -ne 1 ]; then
  echo "error: could not compile group_toast_rule.rs against helper rlibs" >&2
  exit 1
fi
"$OUT"
