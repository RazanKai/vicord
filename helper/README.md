# vicord-helper

Rust companion helper for the native **Vicord** PengVIn mod (Discord in the GTA VI phone).
It owns all Discord networking, login, text and voice work and talks to `libvicord.so` over a
framed stdin/stdout pipe. The wire contract is frozen in
[`specs/vicord/protocol.md`](../../../specs/vicord/protocol.md).

The Discord protocol, gateway, REST, state engine and voice media pipeline are **reused from
[Serein](https://github.com/ViceVerse-cz/Serein)** (commit `3862a18`, MIT OR Apache-2.0), vendored
and trimmed under `third_party/serein/` (see `third_party/serein/VENDORED.md`). This crate only
adds the bridge loop, a small local login page, the view-model projection, image fetching and
voice device glue. No telemetry, no bot API, no credentials in this repository.

## Build

Requires Rust `1.100.1` (`rustup run 1.100.1 cargo ...`), CMake, a C/C++ compiler, `libclang` and
ALSA/PulseAudio development headers (CPAL mic capture). BoringSSL, Opus, OpenMLS and DAVE are
built from source on first build, which takes a few minutes.

```sh
cd mods/vicord/helper
rustup run 1.100.1 cargo build --release
cp target/release/vicord-helper ../vicord-helper      # shipped binary, x86-64 Linux
strip ../vicord-helper                                # optional (release profile already strips symbols)
```

Tests and the real-binary self test:

```sh
rustup run 1.100.1 cargo test          # unit tests + tests/helper_e2e.rs (spawns the real binary)
./target/release/vicord-helper --selftest
```

## Running

```
vicord-helper [--data-dir <dir>] [--demo] [--selftest] [--no-browser]
```

- `--data-dir <dir>` — where `account.json` (Discord session token, mode 0600, atomic write) is
  stored. Also `VICORD_DATA_DIR`, else `$XDG_DATA_HOME/vicord`, else `$HOME/.local/share/vicord`.
- `--demo` (or `VICORD_DEMO=1`) — deterministic offline demo mode (see below); no network or login.
- `--selftest` — spawns this binary in demo mode, drives the handshake/views/send over the real
  pipe and checks clean exit on stdin EOF.
- `--no-browser` (or `VICORD_NO_BROWSER=1`) — never runs `xdg-open` for the login page.

In normal mode the helper immediately emits `hello_ok`, `status` (and `login` when signed out),
and `call`. It exits cleanly when stdin reaches EOF (the mod closes the pipe on unload/shutdown);
if a call is active it sends the voice leave and waits up to 350 ms for it to be flushed before
tearing down the runtime, keeping total exit well under 2 s.

### Bridge protocol (summary)

`[u32 payload_len LE][u8 kind][payload]` frames; kind 1 JSON, kind 2 voice PCM (helper→mod,
f32 LE 48 kHz mono 20 ms), kind 3 mic PCM (mod→helper fallback), kind 4 image
(`[u32 id][u16 w][u16 h][RGBA]`, 48×48 avatars/icons). Max frame 512 KiB, unknown kinds ignored.
All JSON commands/events are documented in `specs/vicord/protocol.md`.

## Architecture

| File | Role |
| --- | --- |
| `src/main.rs` | Arg parsing, tokio runtime, stdin reader thread, image worker glue, `--selftest`. |
| `src/protocol.rs` | Framing, serialised stdout writer (`Output`), JSON/PCM/image encoders. |
| `src/controller.rs` | Owns `client_core::State` on a dedicated thread; handles mod commands; emits `status`, `login`, `dms_home`, `friends`, `guild`, `channel`, `message`, `messages_more`, `call`, `typing`, `notify`, `unread`, `error`, `toast`, `pong` (also loads `guild_folders` after READY and refreshes Home on folder/voice changes). Reconnect/backoff and sign-out/auth-required policy live here. |
| `src/net.rs` | One authenticated session on the tokio runtime: `discord_api::DiscordApi` (serialised write worker + concurrent reads) and `discord_gateway::run_with_voice` (gateway + voice signaling). |
| `src/viewmodel.rs` | Pure projection from `client_core::State` to protocol JSON: DM/group rows, friends, server channels with voice members, channel snapshots/messages (markdown raw text, custom emoji as `:name:`, reply author, mentions, `[image]`/`[video]`/`[file]` placeholders), unread/mention counts, notification/toast decisions. |
| `src/session.rs` | PC sign-in flow: Serein `LoginApi` (email/password + TOTP/SMS/backup MFA), `RemoteAuth` QR loop (auto-refreshes expired codes), token entry; REST `/users/@me` validation (bots rejected); token saved only after gateway READY. |
| `src/login_page.rs` | Tiny loopback HTTP page (`127.0.0.1:<random>/l/<random-token>/`): inline SVG QR, password/MFA forms, token field; per-session URL token, loopback `Host`/`Origin` checks, JSON-only POSTs, no external assets. |
| `src/store.rs` | `account.json` load/save/delete (0600, atomic temp+rename). |
| `src/images.rs` | Stable u32 image ids per CDN URL, tokio fetch worker (`wreq` + `image`), 48×48 RGBA downscale, 64 MiB LRU cache, `image_need` resend. |
| `src/voice.rs` | Protocol `call` object (idle / ringing_in / ringing_out / connecting / connected) and local call bookkeeping. |
| `src/voice_rt.rs` | Voice media runtime: at most one `discord_voice::run` task, `Controls` watch (mute/bitrate), playback thread forwarding `PlaybackFrame`s as kind-2 PCM, microphone thread. |
| `src/mic.rs` | CPAL default-input capture → mono, linear resample to 48 kHz, 960-sample frames; raw frames go straight to the voice engine (no helper-side noise suppression; system/mic noise reduction such as EasyEffects applies upstream); if no device opens, kind-3 PCM from the mod is used instead. |
| `src/demo.rs` | Offline demo fixtures over the same protocol (`--demo`). |
| `src/app.rs` | Internal messages between the controller thread and the runtime. |

Threads: stdin reader → controller thread (owns `State`, never blocks on network) → tokio runtime
(2 workers: gateway, REST, login, images, voice media) → stdout writer thread (frames serialised).

### Login

`login_open` starts the loopback page, opens it with `xdg-open` (failure ignored; calling
`login_open` while a page is already open opens/focuses the browser tab again) and starts the QR
remote-auth loop; `token_set` accepts a pasted token; the page also offers email/password + 2FA.
The page listens on `127.0.0.1:<random port>` under a per-session random 128-bit path token
(`http://127.0.0.1:<port>/l/<token>/`); every route (page, `/state`, `/api/*`) requires that
token, requests must carry a loopback `Host` header (`127.0.0.1:<port>` or `localhost:<port>`),
any `Origin` header must be the page's own loopback origin, and POSTs must be
`application/json`. The page server is stopped when sign-in succeeds as well as on cancel,
sign-out or helper shutdown. Every candidate token is checked with REST `/users/@me` (bot
accounts rejected) and then proven by a Gateway READY before `account.json` is written. Discord
CAPTCHA/passkey on password login is not solved by the helper: the page reports `needs_captcha`
and asks for QR or token. Discord tokens are never logged or put in URLs (only the random page
token is).

### View model and notifications

- Snapshots are built on demand for the open view; the controller sends `open` replies and live
  updates (`message`, `messages_more`, `typing`, `call`, `notify`, `unread`, `dms_home`/`guild`
  refresh on unread changes).
- Messages: raw Discord markdown text, Discord mention tags resolved to readable names in one
  pass (`<@id>`/`<@!id>` → `@DisplayName` via message mentions, own user, DM recipients, friends,
  member list or voice roster; `<@&role>` → `@Role` via guild roles; `<#channel>` → `#channel`;
  unknown ids fall back to `@user`/`@role`/`#channel`; `@everyone`/`@here` untouched), custom emoji
  `<:name:id>`/`<a:name:id>` → `:name:` (same rendering for message text, notification previews,
  DM-row previews and REST-prefetched previews), mentions array as display names, reply author
  name resolved from the loaded timeline, attachment placeholders,
  `own`/`system`/`edited` flags, local `HH:MM` time from the snowflake, and the author's top role
  colour (`State::message_author_color`, `0` when default/unknown). `send` trims text to 2000
  characters (code-point safe) before sending.
- Phone open/closed (`app_closed` / `open`): the mod sends `{"t":"app_closed"}` when the phone app
  closes and re-sends `open ...` when it reopens/leaves a chat. A conversation counts as open only
  while the app is open on that exact `channel` view. Only then are live `message` events emitted,
  automatic read acknowledgements (`MarkRead`) sent and notifications for that conversation
  suppressed. With the app closed, or on DMs/friends/guild/another channel, incoming DMs and
  @mentions still emit `notify` + `unread` (and refresh `dms_home`/`guild` when visible), and the
  conversation is not marked read; reopening the channel shows the new messages and marks it read.
- DM/group list previews: live messages and loaded history update the preview cache; after gateway
  READY (and when opening/refreshing Messages) the helper also prefetches the latest message of up
  to 25 recent DM/group conversations with no cached preview through the authenticated REST route
  (`GET /channels/{id}/messages?limit=1`), one sequential attempt per channel per account session,
  bounded response size, failures silently ignored. Prefetched previews merge into `dms_home`/`dms`
  rows (group rows show `Author: text`, 1:1 rows show the text) and re-emit the list when it is on
  screen; newer live messages always win.
- Unread: `client_core::State` / `read_state` service counts plus locally observed activity;
  opening a conversation sends the normal Discord ack (`MarkRead`). `unread.total` sums unread
  counts for the phone tile dot.
- Server rail: `dms_home.servers` follows Discord's saved server/folder layout from Serein's
  `guild_folders` (loaded with `Command::GuildFolders` after READY; each folder's `guild_ids`
  flattened in order, unknown ids skipped, remaining guilds appended in READY order; fallback is
  READY order when no layout is known). Each server carries `voice_active` (true when the guild
  voice roster has entries or the active call belongs to that guild), refreshed live while Home
  is visible. Guild voice channel rows carry `member_details: [{name, avatar}]` alongside
  `members` names (`avatar` is a 48×48 image id, 0 when unknown; own entry uses the account
  avatar). The DM/group `call` object carries `avatar` (group icon or caller avatar; 0 for guild
  calls/idle).
- Notifications (one `notify` per event, texts trimmed to ≤ 200 chars; the full formatted toast
  text is in `title`, which is what the mod shows, with the preview/detail in `text`; every
  notify also carries `channel` — the conversation id — and `avatar` — sender/caller image id or
  0):
  - new DM / group DM message → `kind:"dm"`, title = `"Author: preview"`, text = preview
    (preview ≤ 120 chars);
  - server message that mentions the account (`@user` or `@everyone`) → `kind:"mention"`,
    title = `"Author mentioned you in #channel: preview"`, text = `"Author mentioned you: preview"`;
  - ordinary server messages and own/system messages never notify;
  - any DM/mention for the conversation currently open in the phone `channel` view is suppressed;
  - incoming DM call → `call_dm`, title `"<name> is calling you"`; incoming group call →
    `call_group`, title `"<caller> started a group call · <up to 3 names>[ +N]"`;
  - server voice channel joins/starts never notify.
- Images: when a snapshot references an avatar/icon URL the helper assigns a stable id and fetches
  it once (48×48 RGBA); `image_need` re-sends from the 64 MiB LRU or retries the fetch.

### Voice

Supports 1:1 DM calls, group DM calls and guild voice channel joins through Serein's voice
signaling (`client_core::voice` commands via the gateway) and media engine (`discord_voice::run`:
Opus, DAVE v1, transport encryption, jitter/mixer/limiter, PCM only, no audio devices). One call
at a time: starting/joining another leaves the previous call first (waiting for Discord's
departure acknowledgement). Incoming calls ring, answer/decline/hangup and mute are controller
commands. Outgoing DM/group calls ring once after transport confirmation (`/call/ring`), hangup
stops ringing (`/call/stop-ringing`). Media is started when both voice session and server
credentials arrive; transport readiness sends `ConfirmSession`, READY/`connected` sets
`call.state="connected"` with a stable `started_at`.

Voice runs on the tokio runtime/independent threads, so calls continue while the phone app is
closed; the mod only streams PCM. `PlaybackFrame`s (already mixed mono 48 kHz f32) are sent as
kind-2 frames; the PC default input device is captured through CPAL at 48 kHz mono (resampled if
needed). If the microphone cannot be opened, kind-3 PCM frames from the mod are injected instead.

**Audio processing:** raw microphone capture (48 kHz mono) with no helper-side noise suppression —
most microphones or desktop tools (e.g. EasyEffects) already provide noise reduction. Acoustic
echo cancellation and automatic gain control are not applied (the echo reference timing between
the mod's game audio output and the helper is unverified). Live Discord voice interoperability is unproven upstream
(Serein notes synthetic tests only) — verify with a real call before relying on it.

## Demo mode (`--demo` / `VICORD_DEMO=1`)

Deterministic offline fixtures over the exact same bridge protocol, for mod smoke tests, layout
previews and audio-path checks without Discord credentials:

- `hello_ok`, `status online` with account “Nazar” (`nazar`) and 9 generated 48×48 RGBA
  avatar/icon image frames (also re-sent on `image_need`).
- `open dms` → `dms_home` with 2 servers (“Neon Riders”, “Night Owls”) and 5 DM/group rows
  (Alex, Game Night, Sam, Mia, Work Crew) with presences, previews, unread badges.
- `open friends` → 5 friends with status/activity.
- `open guild <id>` → categories, `#` text channels and voice channels; `Lounge` lists
  `Alex`, `Sam` (plus `Nazar` while joined).
- `open channel <id>` → ~8 fixture messages with **bold**, *italic*, inline code, code block,
  mention, reply, `[image]` placeholder and Unicode emoji; `history` returns 5 older messages for
  Alex/Sam DMs; `has_more` reflects availability.
- `send` trims to 2000 chars, echoes `message`, and schedules an auto-reply after 1.2 s (appended
  as `message` when the conversation is open, otherwise `notify` + unread).
- `mark_read` clears that conversation's unread and emits `unread`/view refresh.
- `call_start <dm/group>` → `call ringing_out` → `connecting` (~0.9 s) → `connected` (~1.9 s);
  `call_answer` on a ringing-in call → `connecting` → `connected`; `call_decline`,
  `call_hangup`/`voice_leave`, `voice_join {guild, channel}` (guild call with members), `mute`.
  While connected the helper emits 20 ms kind-2 PCM frames with a quiet 440 Hz tone (amplitude
  0.03) so the mod's audio stream path is exercised; they stop on hangup.
- `demo_incoming` (or `{"t":"demo_incoming","kind":"group"}`) triggers an incoming DM/group call:
  `call ringing_in` + `notify` `call_dm` (“Alex is calling you”) or `call_group`
  (“Alex started a group call · Alex, Sam, Jo +1”). Timed triggers if unused: DM message from Sam
  at ~3 s (`notify` dm), incoming DM call from Alex at ~6 s, server `@mention` in `#general` at
  ~9 s (`notify` mention) — each only if that conversation is not open.
- `sign_out` → status `signed_out`, idle call, unread 0; `login_open` simulates the PC sign-in
  (`login opened`/`waiting`, completes to online after ~1.2 s); `token_set` returns online;
  `reconnect` → `status connecting` then online. `refresh` re-sends status/view/call/unread.
  `ping` → `pong`. `app_closed` marks the demo phone as closed so scheduled replies arrive as
  `notify` instead of being appended to a hidden chat; `open` reopens it. Server voice activity
  never emits `notify`.

## Known limitations / not covered by offline tests

- Real Discord login (QR, password+MFA, token), live gateway/REST text, real DM/group/server
  voice, live presence and avatar CDN fetches need a real account and were **not** exercised here
  (no credentials in this environment). Covered offline: framing, state/view-model projection
  (Serein fixtures + synthetic events), notification rules, toast strings, message trimming,
  placeholders, login page HTTP handlers, image resize/cache, PCM conversion/resampling, login
  token store, demo flows and the real binary's handshake/EOF behaviour.
- DM list previews/timestamps are prefetched for the 25 most recent conversations without a
  cached preview (one attempt per channel per session); older or failed ones stay empty until a
  message arrives or the conversation is opened.
- Voice uses raw CPAL capture with no helper-side noise suppression (system/mic tools like
  EasyEffects apply upstream); no acoustic echo cancellation or automatic gain control.
- Graceful voice leave on helper shutdown waits up to 350 ms for the gateway write; if the network
  is stalled, runtime teardown still closes the gateway and voice sockets (the other side sees the
  disconnect). The real-mode leave-on-EOF path is not testable offline (demo EOF during a call is
  covered by the e2e suite).
- CAPTCHA/passkey password logins are not solved in-helper (the page directs to QR/token).
- `emoji` images (24×24) are not fetched; custom emoji render as `:name:` per protocol.

## Licences

- Vicord helper code: MIT OR Apache-2.0.
- Vendored Serein crates and patches: MIT OR Apache-2.0 (`LICENSE-MIT`, `LICENSE-APACHE`).
- Third-party notices for davey, OpenMLS, Opus, HPKE, BoringSSL, wreq, etc.:
  `THIRD_PARTY_NOTICES.md` and `third_party/serein/THIRD_PARTY_NOTICES.md`.
