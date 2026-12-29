# Vendored Serein (trimmed)

Source: https://github.com/ViceVerse-cz/Serein, commit `3862a18` ("fix(ui): keep hidden media from setting the header's cursor (#1692)"),
licence MIT OR Apache-2.0 (see `LICENSE-MIT`, `LICENSE-APACHE`, `THIRD_PARTY_NOTICES.md`).

Vicord keeps only the headless crates it reuses:

- `crates/model`, `crates/discord-protocol`, `crates/session-cache`, `crates/client-core`,
  `crates/discord-api`, `crates/discord-gateway`, `crates/test-support` — unmodified.
- `crates/discord-voice` — trimmed to audio-only media: video/camera/screen-share modules, the
  desktop CPAL/DSP `audio` module and the `platform` crate dependency were removed. `transport.rs`
  is the original media loop without video/screen branches; `timer.rs` uses a local no-op
  `Resolution` guard. The PCM boundary (`run`, 48 kHz mono 20 ms f32 frames in/out, Opus, DAVE v1,
  transport encryption, jitter/mixer/limiter) is unchanged.
- `vendor/hpke-rs` and `vendor/davey` — Serein's pinned patches (see their `SEREIN-PATCH.md`).

Removed: `apps/`, `crates/{ui,platform,extensions,local-store,diagnostics,deepfilternet}`, `vendor/{egui,gpu-allocator,wry,smithay-clipboard}`,
`docs` evidence/screenshots, `.git`, tooling and CI files.
