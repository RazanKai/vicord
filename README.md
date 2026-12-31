# Vicord

**Discord on the GTA VI in-game phone — a native PengVIn mod.**

Vicord adds a round **Vicord** app to your in-game phone that looks and works like the Discord
mobile app: Onyx dark theme with Discord's blurple accent, the server rail on the left, Messages/
DMs, friends, server channels, grouped chats, the pill chat bar and the You Bar. It signs in to
your own Discord account and supports **text and voice only**: DMs, group DMs, server text
channels, 1-to-1 DM calls, group DM calls and server voice channels. Chat shows **inline photos and
animated GIFs** and sends photos/GIFs from the PC, and the full Twemoji emoji set renders in colour
in the app (toasts show emoji as readable `:shortcode:` names). There is **no video, screen sharing
or camera**.

Calls run **in the background** through the game's audio (headphones or speakers); you keep
playing while a call stays live, even if you close Vicord or put the phone away. **Incoming
1-to-1 and group calls ring on the game's own incoming-call UI and ringtone** (press **Up** to
answer, or use Vicord's in-app card), and answer/decline/hang-up stay synced with Discord.
**Outgoing calls and server voice channels** are controlled from the Discord-style call bar
inside the Vicord phone app. Incoming DMs, @mentions and calls show in the game's bottom-right
phone notification feed, with circular sender avatars; while a message notification is live and
the phone is put away, pressing **Up** opens Vicord at that conversation.

## Install (ready-made package)

1. **Download** the latest `Vicord-*.zip` from the **Releases** page of this repository and extract
   it. The zip contains a folder called `package/` with everything Vicord needs.
2. **Copy that folder into your PengVIn mods folder and name it `vicord`.** You should end up with
   a folder like:
   `<your PengVIn mods folder>/vicord/mod.toml` (next to `libvicord.so`, `vicord-helper`, `fonts/`,
   `assets/`, `icon.png`, `README.md`).
   - Your mods folder is the one configured in the PengVIn Launcher → **Mods** tab (or `[title]
     mods = "..."` in PengVIn's `config.toml`; on this kind of setup it is usually
     `.../xdg-data/PengVIn/mods`). If Pingu or VISE are already installed, it is the same folder
     they live in.
3. **Enable Vicord:** open **PengVIn Launcher → Mods** and switch **Vicord** on. (Or add
   `vicord = true` under `[enabled]` in `<mods folder>/.pengvin/state.toml`.) A newly copied mod
   starts disabled by default, so this step is required.
4. **Start GTA VI through PengVIn** (fully close and restart it if it was already running — native
   mods only load at launch).
5. Open the round **Vicord** tile on the in-game phone home screen and sign in once — see
   [First sign-in](#first-sign-in-once-on-the-pc) below.

No VISE, no Luau and no separately started program is needed. PengVIn's `network = true` permission
lets Vicord launch its bundled helper `vicord-helper` on the PC with real internet access while the
game itself stays network-isolated. The helper closes when Vicord unloads.

## What you need

- GTA VI **1.0.2.1** running through **PengVIn for Linux** (native mod interface 1.9 or newer for
  the calls interface; tested with 1.10). Other game versions or Windows PengVIn are not supported
  by this build.
- The Vicord package folder in PengVIn's mods folder, enabled before the game starts (steps above).
- A personal Discord account and an internet connection on the PC. Vicord is a personal-use
  third-party client, **not** a bot; you sign in with your own account and accept that Discord
  treats third-party clients with suspicion (see the note at the bottom).

## First sign-in (once, on the PC)

1. Open the round **Vicord** tile on the phone home screen. With no saved login, Vicord shows its
   sign-in screen and offers to open the PC sign-in window.
2. Press Enter/ACCEPT on **Open sign-in page** (or choose **Sign in again** in the mod settings).
   Vicord opens a small local page in your normal web browser on the PC (`127.0.0.1` only).
3. Sign in with your Discord account:
   - **QR code** (easiest): scan it with the Discord app on your phone (User Settings → Scan QR
     Code).
   - **Email + password** (+ 2FA code if your account has it) on the page.
   - **Token fallback**: paste a Discord account token into the page or into Vicord's sign-in
     screen token field.
   - If Discord asks for a **CAPTCHA or passkey**, use the QR code or the token fallback instead.
4. The login is remembered in Vicord's own data folder (`<mods folder>/.pengvin/data/vicord/`),
   in an owner-only file, so restarting the game keeps you signed in. **Sign out** clears it;
   **Sign in again** opens the sign-in page again.

If Discord is unreachable, Vicord shows `Connecting…` or `Offline` with a short reason and
reconnects on its own; the game keeps running normally.

## Using Vicord in game

Open the **Vicord** tile on the phone home screen. The screen shows the Discord-mobile layout:

- **Home** — left server rail (Messages icon + squircle server icons in Discord's folder/server
  order, with unread dots/badges and a green voice badge on servers with an active voice channel),
  the Messages list (Friends pill, then DMs/group DMs with circular avatars, status dots, previews,
  times and unread badges) and the **You Bar** at the bottom (avatar, name, status dot, bell).
- **Friends** — your friends list with presence and activity.
- **Server (Guild)** — categories and channels in their real Discord order (categories in their
  saved order, each with its own channels in their saved order, uncategorised channels first), `#`
  text channels and speaker voice channels, with the people connected to each voice channel listed
  under it with their avatars.
- **Chat** — top bar with Back and Call buttons, grouped message rows (avatar, author, time,
  bold/italic/underline/strikethrough/code, links with long URLs wrapping across lines, highlighted
  @mentions, reply preview with author + snippet, Forwarded label/origin, file/video placeholders),
  reaction chips with counts and own-reaction highlight (Unicode and server custom emojis),
  inline rounded **photo and animated GIF** thumbnails (from image attachments and Discord GIF
  embeds), server custom emoji images in text/drafts, message action sheet (React/Reply/Forward),
  reply banner, forward destination picker, typing indicator, unread divider, pill chat bar
  (`+`, input, keyboard, emoji, send), and the **call bar** while a call/voice channel is active.
- **Profile/settings** (from the You Bar) — your account name/avatar, connection state, and
  Reconnect / Sign in again / Sign out / Back.

### Controls

The phone only passes button presses (no touch input). Everything works with the phone's keys,
a controller, or the real keyboard:

- **Phone buttons / controller**: arrows / D-pad move the selection, **Enter / A** (ACCEPT) opens
  or confirms, **Esc / Backspace / B** (BACK) goes back, **Space / X** (FIRST) and **Tab / Y**
  (SECOND) are the phone's quick-action keys (on a controller: X and Y). On the phone the same
  actions are on the on-screen key legends.
- **Real keyboard (while typing in a chat)**: letters go straight into the message, **Enter**
  sends when the draft has text (on an empty draft it opens the on-screen keyboard), and
  **Backspace/Delete** deletes. **Tab cycles focus** through the chat's Back/Call buttons, the
  message list and the chat bar (`+`, input, keyboard, emoji, send) — real-keyboard Tab is not a
  call shortcut; to call with the keyboard, Tab to the Call button and press Enter, or press
  the phone/controller **SECOND (Y)** key. **Esc** closes the on-screen keyboard/emoji picker or
  leaves the chat.
- **Home**: LEFT/RIGHT switches between the server rail and the Messages list. The rail column
  includes the **call bar** (while a call is active) as its top item and the **You Bar** as its
  bottom item: UP from the top rail icon enters the call bar, DOWN past the last server focuses
  the You Bar (with UP/LEFT returning to the last server), and DOWN past the last DM also
  reaches the You Bar. ACCEPT opens a DM, the Friends pill, a server in the rail, your profile
  (You Bar), or switches back to Messages. The connected call bar shows a running timer that
  counts up every second.
- **Chat**: typing is active immediately — use the **real keyboard** straight away, or press
  Enter/ACCEPT on the keyboard icon (or Enter on an empty draft) to open **Vicord's on-screen
  keyboard** (top row includes `@`; arrows move keys, ACCEPT types the highlighted key, FIRST
  deletes, BACK closes; Shift toggles capitals; real keyboard works in parallel).
  **FIRST (X on controller / phone FIRST key)** opens the full emoji picker (all standard emoji,
  including skin tones, flags, keycaps and combined emoji; arrows move, ACCEPT inserts,
  BACK/SECOND closes). With the chat bar focused, **ACCEPT on `+`** opens a small photo/GIF picker
  page in the PC browser (choose PNG/JPG/WebP/GIF files and an optional caption, then Send; the
  message appears in the chat with its image). **SECOND (Y on controller / phone SECOND key)**
  sends the typed
  message directly when the draft has text — including while the on-screen keyboard is open (it
  closes and sends in one press). With an empty draft, Y starts a DM/group call (same as the Call
  button in the top bar) and does nothing in a server text channel. **UP** from the composer
  enters the message list; UP scrolls older messages and, once at the top, UP again moves to the
  top bar (Call/Back); UP from there enters the call bar. Entering the message list highlights
  the newest message immediately; **UP/DOWN** (or **LEFT/RIGHT**) moves the highlight through
  messages and scrolls automatically, **ACCEPT** opens the highlighted message's action sheet,
  and **BACK** returns to the composer. Pressing UP at the oldest message loads older history and
  keeps you in the message list (selection shifts with the loaded page); once no older history
  remains, UP at the oldest moves to the top bar/call bar:
  - **Add reaction** opens the emoji picker in reaction mode; pick any Unicode emoji or switch to
    the server's **Server** custom-emoji tab with **X** and press ACCEPT to add/remove your
    reaction. Existing reactions show under each message with counts and a blurple highlight
    when you reacted; live changes from other people update automatically.
  - **Reply** shows a reply banner above the composer ("Replying to …"); type and send with
    Enter/Y, or press **BACK** to cancel. Replies send a real Discord reply mentioning the author
    and received replies show author + text snippet.
  - **Forward** opens a destination picker with your DMs/group DMs and the current server's text
    channels; UP/DOWN chooses, ACCEPT forwards through Discord ("Forwarded" flashes), BACK
    cancels. Forwarded messages show a "Forwarded" label/origin with the original content/media.
  In the emoji picker, **X** switches between the Unicode **Emoji** tab and the **Server** tab
  listing the current server's usable custom emojis (inserted as `<:name:id>`/`<a:name:id>` in
  messages or used as reactions in reaction mode). Server custom emojis in message text,
  reactions and the picker are shown as their real Discord images (animated custom emojis show
  their first frame; unknown/deleted ones fall back to `:name:`). Discord mention tags in
  messages (`<@id>`, `<@!id>`, roles, channels) are shown as readable `@Name` / `@Role` /
  `#channel` and highlighted as mentions.
- **Guild**: channels are focusable (categories are skipped); ACCEPT opens a `#` text channel or
  joins a voice channel; BACK returns to Messages.
- **Call bar** (while ringing out, connecting, connected, or in a server voice channel): focus it
  with **UP** from the top of a screen (top channel/row, or via the chat's top bar as above);
  **LEFT/RIGHT** picks Mute or the red Hang up button, **ACCEPT** toggles mute / hangs up,
  DOWN/BACK leaves the call bar.
- **Incoming calls**: a DM or group call from Discord rings on the game's own incoming-call screen
  and ringtone — press **Up** to answer, or decline/hang up with the game's call controls. The
  same call also shows Vicord's in-app card: **LEFT/RIGHT** picks Decline/Answer, **ACCEPT**
  confirms, **FIRST (X on controller / phone FIRST key)** answers immediately, **SECOND (Y on
  controller / phone SECOND key)** declines immediately. Either side stays synced with Discord.
  If the game calls interface is unavailable, Vicord falls back to an incoming-call notification.
  **Handsfree:** if you answered on the game's own call screen, the character normally holds the
  phone to their ear. Vicord adds no custom prompt or toast design: it reuses the game's own
  prompt manager to show a second native game prompt button next to the game's B/Esc **Cut call**
  button on the call toast — controller **Y** / keyboard **Tab** with the label **Handsfree**.
  It only appears once the title call toast itself is on screen (answered call, phone put away)
  and disappears with it. Press **Y** on the controller (or **Tab** on the keyboard) while that
  game call is active to lower the phone and keep the Discord call running in the background
  exactly like an outgoing call (audio, mute and hang-up keep working; the Discord call is not
  ended). The misleading game "Call ended" banner is suppressed while the Discord call continues
  (if the game's own banner text is shown it reads "Handsfree - call continues"); real hang-ups
  still show the normal game ended-call UI. Vicord's phone screen is usually closed by the game
  during that call screen, so no in-app button is needed.
- **Sign-in screen**: UP/DOWN picks Open sign-in page / token field / Sign in with token / Cancel;
  typing enters a token when the token field is focused; ACCEPT opens the on-screen keyboard;
  Enter submits a non-empty token.

### Calls and voice

- 1-to-1 DM calls and group DM calls start from the Call button in the chat's top bar, or the
  controller **Y / SECOND** key. (On the real keyboard, Tab cycles chat focus; focus the Call
  button with Tab and press Enter, or use a controller's Y.) Server voice channels join when you
  choose a voice channel in a server's channel list; the channel shows who is connected.
- Other people's voice comes through the **game's audio output** (so headphones and game volume
  work as usual, mixed with game sound). Your **PC's default microphone** sends your voice; mic
  mode is open mic with a mute toggle. Microphone audio is sent raw (no helper-side noise
  suppression — keep your mic/system noise reduction such as EasyEffects on if you want it);
  **echo cancellation is not applied**, so headphones are recommended (speakers can echo back to
  the other side).
- One voice connection at a time: starting or joining another leaves the previous one, like
  Discord.
- **Incoming 1-to-1 and group calls** start the title's own incoming call (its ringtone, caller
  picture/name and native answer/decline/hang-up). Answering or declining on the game's call
  screen sends the matching action to Discord, and ending the call in Vicord or on the other side
  ends the game call too. While the call toast is on screen and the phone is away, the game's own
  prompt manager shows a native **Y** / **Tab** + **Handsfree** prompt button alongside its B/Esc
  Cut call prompt; pressing **Y** (controller) / **Tab** (keyboard) ends only the game's call
  screen (lowering the held phone) while the Discord call keeps going in the background, and
  suppresses the misleading game "Call ended" banner while the call continues.
- **Outgoing calls and server voice channels** are started and controlled inside Vicord (Call
  button in the chat, channel list for server voice, call bar for Mute and red Hang up). Starting a
  DM/group call rings the other side's Discord as soon as the voice connection is set up; the call
  bar shows `Ringing…` until someone answers, then the connected timer. They use the game's own
  call UI in dialling mode, so the actual in-game call toast/call screen with the running timer
  appears for the call (with the contact/group/channel name and picture); the Discord call audio
  still plays through the game audio as usual. A native **Y** / **Tab** + **Handsfree** prompt
  button is added to the game's own prompt stack alongside the B/Esc Cut call prompt when the
  call toast is actually showing; pressing **Y** / **Tab** works at any point of an
  outgoing/voice-channel call — including during the calling animation — and ends only the game
  call screen while the Discord call keeps running in the background (without the misleading
  game "Call ended" banner). If the game calls interface is unavailable, Vicord falls back to a
  call-style notification toast (`Calling <name>…` / `Voice connected · #channel`).
- A call keeps running while you close Vicord, open another phone app or put the phone away;
  reopening Vicord shows the call bar with the running timer. The phone is never closed or lowered
  automatically on a call, the phone's put-away key is never injected and the game's phone-line
  state is never touched.

### Notifications and sounds

While you play, Vicord shows notifications in **the game's own bottom-right phone notification
pill** (the same native incoming-message style the title uses for phone texts) with a notification
chime:

- **DM / group DM message**: `Alex: are you on tonight?` — shows the sender's **circular**
  avatar (the notification waits briefly for the avatar image to arrive; if it still cannot be
  registered Vicord logs a `native notification picture:` line in `vicord.log` and uses the
  default icon). Emoji in notification text appear as readable shortcodes such as `:joy:` or
  `:fire:` because the game's notification font cannot draw colour emoji; the chat itself shows
  colour Twemoji;
  while the notification is live and the phone is away, pressing **Up** (keyboard, D-pad or the
  game's prompt) dismisses it and opens Vicord at that conversation
- **Server @mention**: `Alex mentioned you in #general: @you …` (ordinary server messages do not
  notify) — same sender avatar and **Up**-to-open behaviour
- **Incoming 1-to-1 call**: rings on the game's own incoming-call screen with its ringtone (native
  answer/decline/hang-up synced with Discord); if the calls interface is unavailable it falls back
  to an incoming-call notification `Alex is calling you` (green call badge) with the chime
- **Incoming group call**: likewise rings on the game's own incoming-call screen; the fallback
  notification reads `Alex started a group call · Alex, Sam, Jo` (first three names, then ` +N` if
  more) in the incoming-call notification style
- **Outgoing calls / own voice-channel joins** use the game's real call UI (the actual in-game
  call toast with the running timer, via PengVIn's calls interface in dialling mode), not a
  message-style notification. Incoming calls keep the game's native incoming-call notification
  and ringtone as before. If the calls interface is unavailable/refused, Vicord falls back to a
  call-style notification toast (`Calling <name>…` or `Voice connected · #channel` with the
  server name; no chime).

A notification is suppressed for the conversation you currently have open on the phone (closing
the phone or leaving that chat lets its notifications appear again). Only DM and @mention
notifications (and the helper's unread count) set the tile unread dot; call-style notifications
do not set the tile dot. **Other people's server voice-channel activity never raises a
notification or sound** — it only shows inside Vicord's channel list (connected members with
avatars, plus the green voice badge on the server), the same way real Discord does not notify for
server voice channels; your own voice-channel join shows the call-style toast above. Each message
or call event raises at most one notification and one chime.

The native feed is ported from VISE's verified GTA VI 1.0.2.1 implementation (MIT) using PengVIn's
guarded memory/Win64-call APIs. Vicord's notification labels are served by joining PengVIn's
chained detour on the game's UI text getter (the same chain PengVIn uses for phone app names), so
it coexists with VISE and other PengVIn mods and never stages a pre-boot patch on the text lookup
function. If the native feed cannot be reached on a different game build, Vicord logs a warning
once (see `…/PengVIn/mods/.pengvin/logs/vicord.log`, lines with "game notify") and falls back to
PengVIn's simple corner toast (`host->toast`).

### Settings buttons

In **Pause → Settings → PengVIn → Mods → Vicord**:

- **Reconnect** — drops and reconnects Vicord to Discord.
- **Sign out** — signs out and clears the saved login.
- **Sign in again** — opens the PC sign-in page.

## What Vicord does not touch

- **No game saves, Contacts or the built-in Messages app** are read or written. Vicord's own
  settings and login live only in `<mods folder>/.pengvin/data/vicord/`.
- **Incoming calls use PengVIn's calls interface** (`host->calls`, ABI 1.9) so the game shows its
  own incoming-call UI and ringtone, kept in sync with Discord (answer/decline/hang-up on either
  side); handsfree (controller Y / keyboard Tab — after an incoming call is answered, or at any
  point of an outgoing/voice-channel call including the calling animation) ends only that
  title call UI (`calls.end`) while the Discord call stays in Vicord's background audio stream.
  **Outgoing calls and server voice channels** use the same calls interface in dialling mode so
  the actual in-game call toast/timer is shown, with a call-style notification toast only as a
  fallback when that interface is unavailable.
- The phone's close/put-away key is never injected, the phone is never closed or lowered by
  Vicord, and the game's phone-line state (`host->line`) is never touched.
- No telemetry.
- While Vicord is open, the title's leftover phone-home prompts (SELECT / REMINDERS / EXIT) at the
  bottom-right are hidden and restored when Vicord closes, using the same verified approach as
  Pingu; it fails silently on other game builds.

## Limits (v1 out of scope)

- No video calls, screen sharing/Go Live, camera, voice messages, soundboard.
- No stickers, threads, forums, polls, apps/slash commands, non-image file uploads, video
  attachments, link embeds/previews, message editing/deleting, search or an in-app GIF search
  picker (photos and GIFs are sent as files through the `+` PC picker page; receiving and showing
  GIF attachments and Discord GIF embeds works). Reactions (Unicode + server custom emojis),
  replies and single-destination forwarding are supported; reaction user lists, reply mention
  ping toggles, multi-destination forwarding UI and animated playback of animated custom emojis
  (first frame shown) are not included.
- No server administration, joining/leaving servers, friend-request management, profile editing,
  Rich Presence/status editing, Nitro features, custom themes or light mode (Onyx dark only).
- No notification/mute settings UI, per-server overrides or quiet hours; no push-to-talk and no
  audio device pickers (system default mic, game audio output only). Only English UI, Linux only.
- Mic audio is passed through raw (use your mic or system noise reduction such as EasyEffects);
  echo cancellation and automatic gain control are not included in this version, so headphones
  are recommended for open-mic calls (with speakers others may hear an echo).
- Messages are trimmed to Discord's 2000-character limit; recent history is loaded on demand and
  kept only in a bounded session cache (no offline message cache across restarts).
- Avatars, server icons, chat photos/GIFs and the full bundled Twemoji set are cached with bounded
  size limits (helper images up to 64 MiB, mod images 24 MiB, animations 16 MiB).

## Package files

- `mod.toml` — PengVIn native mod manifest (`abi = "1.9"`, `network = true`).
- `libvicord.so` — native mod: phone tile, Discord-mobile UI, input, helper supervision, native
  game notification feed (with simple toast fallback) and interactive **Up** prompt, title
  incoming-call sync via `host->calls`, notification chime, background audio stream playback,
  prompt guard.
- `vicord-helper` — Rust helper (vendored Serein crates + Vicord bridge): Discord login, gateway,
  text, voice, image/GIF media and uploads, login + photo/GIF picker pages and local data folder
  (`--data-dir`). Started only through PengVIn's network-enabled program runner; exits when its
  stdin closes.
- `fonts/` — Inter (Regular, Medium, SemiBold) with `Inter-OFL.txt`.
- `assets/icons/` — bundled Phosphor icon atlas (+ licences).
- `assets/emoji/` — full bundled Twemoji set (index, PNGs and `names.tsv` shortcode names).
- `icon.png` — 256×256 round Vicord tile icon for PengVIn's Mods page.
- `LICENSES/` — third-party licence texts and notices.

## Licences

- Vicord and its helper: MIT OR Apache-2.0.
- Serein (vendored, MIT OR Apache-2.0) and its third-party notices: see `LICENSES/serein/`
  (including the vendored `davey` and `hpke-rs` licences).
- Inter font: SIL Open Font License 1.1 (`LICENSES/Inter-OFL.txt`).
- Phosphor icons: MIT (`LICENSES/Phosphor-LICENSE.txt`); Simple Icons: CC0 1.0.
- Twemoji graphics: CC-BY 4.0; Twemoji code/Unicode mapping: MIT (`LICENSES/twemoji/`).
- libopus (Opus codec): BSD-style with patent notes (`LICENSES/libopus-COPYING.txt`);
  `opus2` bindings: MIT (`LICENSES/opus2-LICENSE-MIT.txt`).
- BoringSSL composite licence as bundled by the `btls` fork (`LICENSES/BoringSSL-LICENSE.txt`);
  `btls` / `btls-sys` / `wreq` crates: Apache-2.0 and MIT (`LICENSES/btls-*.txt`,
  `LICENSES/wreq-LICENSE.txt`).

## Troubleshooting

- **No Vicord tile on the phone:** make sure the folder is named `vicord` inside the mods folder,
  contains `mod.toml` + `libvicord.so` + `vicord-helper`, is switched on in PengVIn Launcher →
  Mods, and that you fully restarted GTA VI through PengVIn. Check
  `<mods folder>/.pengvin/logs/vicord.log` and the PengVIn run log for lines mentioning `vicord`
  or `mods: failed to load`.
- **Sign-in page does not open:** on Vicord's sign-in screen choose **Reopen sign-in page**
  (the helper opens `http://127.0.0.1:<port>/l/<one-time-token>/` in your default browser); or
  paste your Discord token into the phone's token field. If Discord asks for a CAPTCHA or passkey,
  use the QR code (phone Discord app → User Settings → Scan QR Code) or the token fallback.
- **Notifications look like a small dark-blue corner box instead of the game's bottom-right phone
  pill:** the native notification feed fell back; check `vicord.log` for `game notify` lines.
- **`+` didn't open the photo/GIF page:** it opens in your default browser as
  `http://127.0.0.1:<port>/a/<one-time-token>/`; check that a browser window/tab opened (or
  wasn't blocked) and that you're in an open conversation. The page accepts up to 10 PNG/JPG/
  WebP/GIF files (max 20 MB each, 40 MB total) and an optional caption.
- **No voice audio / nobody hears you:** make sure the game's audio output and your PC's default
  microphone are what you expect (Vicord uses the game's audio output and the PC default mic).
  Headphones are recommended because echo cancellation is not included.
- **Discord shows Offline/Connecting:** the connection reconnects on its own; the game keeps
  running. Use **Reconnect** in Pause → Settings → PengVIn → Mods → Vicord if needed.

## Building from source (for maintainers)

You only need this if you want to change the code; players should use the ready-made zip from
Releases.

Requirements: Linux x86-64, g++ (C++17), CMake, Rust 1.100.1 via rustup, libclang, ALSA/Pulse
development headers, and an internet connection on the first build (BoringSSL, Opus and OpenMLS
are compiled from source). `helper/third_party/serein` is the vendored Serein fork
(MIT/Apache-2.0).

From this folder:

```sh
./build.sh              # builds libvicord.so (g++ C++17) and vicord-helper (Rust, release)
tests/run_tests.sh      # C++ unit/UI/render/prompt-guard/notification tests, bridge protocol test,
                        # fake-host entry smoke test, demo renders, Rust helper tests, package check
./package.sh            # assembles dist/vicord/package/ and dist/vicord/Vicord-<version>.zip
                        # (or <workspace-root>/dist/vicord when built inside the gta6-modding repo)
tests/check_package.sh  # checks the assembled package files, licences and zip
```

The Rust helper uses Rust 1.100.1 (installed via rustup; `build.sh` selects it when available).
`tests/entry_smoke` loads the real `libvicord.so` into a fake PengVIn host and runs the real
`vicord-helper --demo` through a fake `programs.run` (with `PENGVIN_PROGRAM_NETWORK`), covering
tile, drawing, input, notifications, call bar, in-app helper exit and shutdown. Set `VICORD_DEMO=1`
in the game's environment to launch the helper in its offline demo mode (shows sample Discord data
without a network account; used by tests).

## Architecture (short)

- `native/` — C++17 PengVIn native mod (`libvicord.so`): 512×1024 Discord-mobile UI renderer,
  input/on-screen keyboard, helper supervision over local pipes, background voice playback through
  PengVIn's audio streams, native game notification feed (ported from VISE's MIT GTA VI 1.0.2.1
  implementation), title prompt guard.
- `helper/` — Rust companion (`vicord-helper`): vendored Serein crates (Discord gateway, REST,
  state, voice with Opus + DAVE v1) plus Vicord's bridge loop, local login page, view
  model and image pipeline. Run only through PengVIn's network-enabled program runner.
- `tests/`, `native/tests/` — offline verification suite (no Discord account needed).

## Disclaimer

Vicord is an unofficial, personal-use third-party Discord client and is not affiliated with or
endorsed by Discord Inc. or Rockstar Games. Signing in with a normal Discord account outside
Discord's official apps is against Discord's Terms of Service and carries a risk of account
restriction — use it only if you accept that risk. Vicord never touches game saves, Contacts or the
built-in Messages app, and sends no telemetry.
