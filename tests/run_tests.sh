#!/usr/bin/env bash
# Run Vicord's full offline verification suite. Requires built artifacts: run ./build.sh first.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
WORK="${TMPDIR:-/var/tmp}/vicord-tests-$$"
mkdir -p "$WORK"
trap 'rm -rf "$WORK"' EXIT

PASSED=0
FAILED=0
declare -a RESULTS=()

run_step() {
  local name="$1"; shift
  echo
  echo "== $name =="
  if "$@"; then
    PASSED=$((PASSED + 1))
    RESULTS+=("PASS  $name")
  else
    FAILED=$((FAILED + 1))
    RESULTS+=("FAIL  $name")
  fi
}

CXXFLAGS=(-std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter)

# --- C++ prompt guard tests -------------------------------------------------------------
test_prompt_guard() {
  g++ "${CXXFLAGS[@]}" -I native/src \
    native/tests/prompt_guard_tests.cpp native/src/prompt_guard.cpp -o "$WORK/prompt_guard_tests" || return 1
  "$WORK/prompt_guard_tests"
}

# --- C++ audio output tests (call gating / stream lifecycle) -----------------------------
test_audio_out() {
  g++ "${CXXFLAGS[@]}" -I native/include -I native/src \
    native/tests/audio_out_tests.cpp native/src/audio_out.cpp -o "$WORK/audio_out_tests" || return 1
  "$WORK/audio_out_tests"
}

# --- C++ native game notification feed tests (port of VISE feed) -------------------------
test_game_notify() {
  if [ ! -f native/tests/game_notify_tests.cpp ]; then
    echo "SKIP: native/tests/game_notify_tests.cpp not present"
    return 0
  fi
  g++ "${CXXFLAGS[@]}" -I native/include -I native/src \
    native/tests/game_notify_tests.cpp native/src/game_notify.cpp native/src/game_prompt.cpp \
    -o "$WORK/game_notify_tests" || return 1
  "$WORK/game_notify_tests"
}

# --- C++ call-event clock bridge tests (AC24 call timer) ---------------------------------
test_clock_sync() {
  g++ "${CXXFLAGS[@]}" -I native/src \
    native/tests/clock_sync_tests.cpp native/src/json.cpp -o "$WORK/clock_sync_tests" || return 1
  "$WORK/clock_sync_tests"
}

# --- C++ UI logic tests (SA-3) ----------------------------------------------------------
test_ui() {
  if [ ! -f native/tests/ui_tests.cpp ]; then
    echo "SKIP: native/tests/ui_tests.cpp not present"
    return 0
  fi
  local extra=()
  [ -f native/src/jsonlite.cpp ] && extra+=(native/src/jsonlite.cpp)
  g++ "${CXXFLAGS[@]}" -I native/src -I native/include \
    native/tests/ui_tests.cpp native/src/ui.cpp native/src/render.cpp native/src/icons.cpp \
    native/src/json.cpp "${extra[@]}" -o "$WORK/ui_tests" || return 1
  "$WORK/ui_tests"
}

# --- C++ renderer tests (SA-3) ----------------------------------------------------------
test_render() {
  if [ ! -f native/tests/render_tests.cpp ]; then
    echo "SKIP: native/tests/render_tests.cpp not present"
    return 0
  fi
  local extra=()
  [ -f native/src/jsonlite.cpp ] && extra+=(native/src/jsonlite.cpp)
  g++ "${CXXFLAGS[@]}" -I native/src -I native/include \
    native/tests/render_tests.cpp native/src/ui.cpp native/src/render.cpp native/src/icons.cpp \
    native/src/json.cpp "${extra[@]}" -o "$WORK/render_tests" || return 1
  "$WORK/render_tests" "$ROOT"
}

# --- C++ renderer demo PNG/RGBA output (SA-3) -------------------------------------------
test_demo_render() {
  if [ ! -f native/tests/demo_render.cpp ]; then
    echo "SKIP: native/tests/demo_render.cpp not present"
    return 0
  fi
  local extra=()
  [ -f native/src/jsonlite.cpp ] && extra+=(native/src/jsonlite.cpp)
  g++ "${CXXFLAGS[@]}" -I native/src -I native/include \
    native/tests/demo_render.cpp native/src/ui.cpp native/src/render.cpp native/src/icons.cpp \
    native/src/json.cpp "${extra[@]}" -o "$WORK/demo_render" || return 1
  mkdir -p "$WORK/demo"
  "$WORK/demo_render" "$ROOT" "$WORK/demo"
  local count
  count=$(find "$WORK/demo" -type f \( -name '*.rgba' -o -name '*.png' \) | wc -l)
  test "$count" -ge 1
}

# --- Bridge protocol test (real vicord-helper in demo mode) ------------------------------
test_bridge_protocol() {
  python3 tests/bridge_protocol_test.py
}

# --- Fake PengVIn host smoke test (real libvicord.so + real vicord-helper --demo) --------
test_entry_smoke() {
  if [ ! -f libvicord.so ] || [ ! -x vicord-helper ]; then
    echo "missing libvicord.so or vicord-helper (run ./build.sh)"
    return 1
  fi
  g++ -std=c++17 -O2 -Wno-free-nonheap-object -I native/include -I native/src \
    native/tests/entry_smoke.cpp native/src/json.cpp -o "$WORK/entry_smoke" -ldl -pthread || return 1
  mkdir -p "$WORK/data"
  "$WORK/entry_smoke" "$ROOT/libvicord.so" "$ROOT" "$WORK/data"
}

# --- Rust helper tests ---------------------------------------------------------------------
test_rust_helper() {
  if [ ! -f helper/Cargo.toml ]; then
    echo "missing helper/Cargo.toml"
    return 1
  fi
  local cargo_cmd=(cargo)
  if command -v rustup >/dev/null 2>&1 && rustup toolchain list 2>/dev/null | grep -q '^1\.100\.1'; then
    cargo_cmd=(rustup run 1.100.1 cargo)
  fi
  if [ -f helper/rust-toolchain.toml ] || [ -f helper/rust-toolchain ]; then
    (cd helper && "${cargo_cmd[@]}" test --release)
  else
    "${cargo_cmd[@]}" test --release --manifest-path helper/Cargo.toml
  fi
}

# --- Package assembly + content/licence check ----------------------------------------------
test_package() {
  ./package.sh || return 1
  tests/check_package.sh
}

run_step "C++ prompt guard tests" test_prompt_guard
run_step "C++ audio output tests" test_audio_out
run_step "C++ call clock bridge tests" test_clock_sync
run_step "C++ native notification feed tests" test_game_notify
run_step "C++ UI logic tests" test_ui
run_step "C++ renderer tests" test_render
run_step "C++ renderer demo" test_demo_render
run_step "Bridge protocol test (helper --demo)" test_bridge_protocol
run_step "Entry smoke test (fake PengVIn host)" test_entry_smoke
run_step "Rust helper tests" test_rust_helper
run_step "Group call wording (real viewmodel)" tests/run_group_toast_test.sh
run_step "Package + content check" test_package

echo
echo "================ SUMMARY ================"
for line in "${RESULTS[@]}"; do
  echo "$line"
done
echo "Suites passed: $PASSED, failed: $FAILED"
if [ "$FAILED" -ne 0 ]; then
  exit 1
fi
echo "ALL VICORD OFFLINE TESTS PASSED"
