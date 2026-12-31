#!/usr/bin/env bash
# Build Vicord: the native mod library (libvicord.so) and the Rust helper (vicord-helper).
# Does not run tests (use tests/run_tests.sh for that).
set -euo pipefail
cd "$(dirname "$0")"

echo "== Building libvicord.so =="
g++ -std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter -fPIC -shared -fvisibility=hidden \
  -I native/include -I native/src \
  native/src/mod.cpp native/src/bridge.cpp native/src/audio_out.cpp native/src/ui.cpp \
  native/src/render.cpp native/src/icons.cpp native/src/json.cpp native/src/prompt_guard.cpp \
  native/src/game_notify.cpp native/src/game_prompt.cpp \
  -o libvicord.so -pthread
chmod +x libvicord.so

echo "== Building vicord-helper (Rust, release) =="
# The helper crate pins Rust 1.100.1 (edition 2024). Prefer that toolchain when rustup knows it;
# fall back to the default cargo otherwise.
CARGO_CMD=(cargo)
if command -v rustup >/dev/null 2>&1; then
  if rustup toolchain list 2>/dev/null | grep -q '^1\.100\.1'; then
    CARGO_CMD=(rustup run 1.100.1 cargo)
  fi
fi
if [ -f helper/rust-toolchain.toml ] || [ -f helper/rust-toolchain ]; then
  # A crate-local toolchain file selects the pinned toolchain itself.
  (cd helper && "${CARGO_CMD[@]}" build --release)
else
  "${CARGO_CMD[@]}" build --release --manifest-path helper/Cargo.toml
fi

HELPER_BIN=""
if [ -x helper/target/release/vicord-helper ]; then
  HELPER_BIN="helper/target/release/vicord-helper"
else
  for f in helper/target/*/release/vicord-helper; do
    if [ -f "$f" ]; then HELPER_BIN="$f"; break; fi
  done
fi
if [ -z "$HELPER_BIN" ]; then
  echo "error: vicord-helper binary not found under helper/target/*/release/" >&2
  exit 1
fi
cp -f "$HELPER_BIN" vicord-helper
chmod +x vicord-helper

echo "== Built =="
ls -lh libvicord.so vicord-helper
