// Vicord native game notifications (GTA VI 1.0.2.1 phone notification feed).
//
// Ported from VISE's GTA VI 1.0.2.1 implementation (VISE/core/src/game_ui.cpp), which is
// MIT-licensed:
//
//   MIT License
//   Copyright (c) 2026 letilav0
//
//   Permission is hereby granted, free of charge, to any person obtaining a copy of this
//   software and associated documentation files (the "Software"), to deal in the Software
//   without restriction, including without limitation the rights to use, copy, modify,
//   merge, publish, distribute, sublicense, and/or sell copies of the Software, and to
//   permit persons to whom the Software is furnished to do so, subject to the following
//   conditions:
//
//   The above copyright notice and this permission notice shall be included in all copies
//   or substantial portions of the Software.
//
//   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED,
//   INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A
//   PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
//   HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF
//   CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE
//   OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
//
// What this module does:
//  - Joins PengVIn's runtime detour chain on the game's UI text getter CText::Get
//    (RVA 0x375D280) on the first tick. Hashes in Vicord's own reserved range ("VICD",
//    0x56494345 + slot) resolve to immutable NUL-terminated strings kept in a fixed pool;
//    every other hash is passed straight to the chained original trampoline (so VISE's
//    labels, PengVIn's phone/menu labels and the title's own texts keep working).
//    No pre-boot stage_entry/stage_patch is used on any text function.
//  - Queues notifications from any thread and, on the title script thread (tick), inserts
//    them into the game's own bottom-right phone notification feed
//    (UiNotificationsDataProvider._simpleNotificationDataList):
//      * sms  -> Message_Incoming (the game's incoming phone message pill)
//      * call -> CondensedMessage with the green NOTIFICATION_PHONE_ACCEPT badge
//    and removes them again when they expire or on shutdown.
//  - Every game call goes through host->memory.call_win64 (fault-guarded) and every game
//    memory access through host->memory.read/write (guarded). If anything cannot be used
//    the module reports unavailable and the caller falls back to host->toast.

#ifndef VICORD_GAME_NOTIFY_HPP
#define VICORD_GAME_NOTIFY_HPP

#include "pengvin_mod.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

// ---------------------------------------------------------------------------
// Public mod API
// ---------------------------------------------------------------------------

// Call once during pengvin_mod_entry. Stores the host and arms the module; the CText::Get
// detour, feed symbols and provider are all resolved lazily on the first tick. Returns
// false for a missing/incompatible host.
bool game_notify_init(const pengvin_host_api_t* host);

// True when native game notifications are usable right now (CText::Get detour installed,
// feed symbols verified, feed not faulted or shut down). When false, callers must use
// host->toast instead.
bool game_notify_available();

// Queue a notification (any thread). kind: 0 = sms (DM/mention), 1 = call (1-to-1/group
// fallback). channel_id is the conversation id (empty for call fallback ok); avatar_image_id
// refers to an image registered with game_notify_set_image (0 = none/default icon).
// Returns false when the native feed is unavailable or full so the caller falls back to
// host->toast. duration_ms is clamped to 1000..30000 (0 -> 4000).
bool game_notify_push(int kind, const std::string& header, const std::string& body,
                      uint32_t duration_ms, const std::string& channel_id,
                      uint32_t avatar_image_id);

// Store an avatar RGBA image (any thread; thread-safe bounded copy) so later notifications
// can register it as a game picture for the notification portrait. width*height*4 bytes.
void game_notify_set_image(uint32_t image_id, uint16_t width, uint16_t height,
                           const std::vector<uint8_t>& rgba);

// True while any message (sms-kind) notification with a channel id is pending or live.
bool game_notify_has_message();

// Dismiss the newest message notification with a channel id and return that channel id.
// Feed removal and prompt cleanup happen on the next tick (title script thread). Safe from
// any thread. Returns false when there is no such notification.
bool game_notify_take_message(std::string& channel_out);

// Pump the feed: publish queued notifications, register pictures, remove expired ones, and
// show/remove the native contextual Up prompt while a message notification is live and the
// phone is away (phone_up == false). Title script thread only (called from the mod tick).
// Cheap early-out when nothing is pending or live.
void game_notify_tick(bool phone_up);

// AC26 handsfree: while the Discord call keeps running after the title call UI was ended, the
// title's own ended-call banner says "Call ended" for a few seconds. While this suppression is
// active, the CText::Get detour recognizes that title text (captured in a short window after
// activation) and returns "Handsfree - call continues" instead, and the feed tick removes any
// matching title ended-call row from the HUD notification list. Clear it when the helper call
// ends/changes or the helper stops; real call endings keep the title's normal "Call ended" UI.
// Safe from any thread; the text hash is remembered for the session.
void game_notify_set_call_ended_suppression(bool active);
bool game_notify_call_ended_suppression_active();

// AC26 handsfree prompt timing: watch the HUD notification list for the title's own call banner
// (a CondensedMessage row whose header is a PengVIn mod-call label in 0x5065xxxx) so the
// native Handsfree prompt is shown only once the actual game call toast is on screen. Safe from
// any thread; watch keeps the feed tick running until cleared.
void game_notify_watch_title_call_banner(bool watch);
bool game_notify_title_call_banner_present();

// AC26 replacement text / matcher (exposed for tests and logs).
constexpr const char* kHandsfreeContinueText = "Handsfree - call continues";
bool call_ended_text_matches(const char* text) noexcept;
bool call_ended_hash_known_for_tests(uint32_t hash) noexcept;
void reset_call_ended_for_tests() noexcept;

// Best-effort removal of everything Vicord put in the feed and disable of our CText::Get
// detour link. Safe to call from the shutdown thread (guarded/chain calls only, never
// throws).
void game_notify_shutdown();

#if defined(__x86_64__)
#define VICORD_MS_ABI __attribute__((ms_abi))
#else
#define VICORD_MS_ABI
#endif

// Our CText::Get detour. Returns the immutable Vicord string for hashes in the VICD range
// and forwards everything else to the chained original trampoline.
extern "C" VICORD_MS_ABI const uint8_t* vicord_ctext_get(void* ctx, uint32_t hash,
                                                         uint32_t flag) noexcept;

namespace game_notify {

// --- Constants (also used by tests) ----------------------------------------

constexpr int kKindSms = 0;
constexpr int kKindCall = 1;

// CText::Get RVA on GTA VI 1.0.2.1 (PengVIn's own phone/menu label chain).
constexpr uint32_t kCtextGetRva = 0x375D280u;

// Reserved text-hash range "VICD" + slot, deliberately different from VISE's "LARP"
// (0x4C415251+) / "LABL" ranges and PengVIn's phone-label range (0x5065xxxx).
constexpr uint32_t kTextHashFirst = 0x56494344u + 1u;  // 0x56494345
constexpr std::size_t kTextSlots = 512;
constexpr std::size_t kTextBufferSize = 512;  // includes the trailing NUL
constexpr std::size_t kTextMax = kTextBufferSize - 1u;

// Game label limit for notification title/body strings.
constexpr std::size_t kFeedTextMaxBytes = 255;

// Bounded queue of live + pending notifications (VISE's runtime keeps 32 usable slots).
constexpr std::size_t kMaxNotifications = 32;
// Disjoint from VISE's 0x56500000 notification UID range.
constexpr uint32_t kUidFirst = 0x56494300u;

// Stock notification portrait key used when no picture is given.
constexpr uint64_t kDefaultPictureKey = 0x54632661C87478B8ull;

// --- Text pool & CText::Get detour ------------------------------------------

// Adds an immutable string to the fixed pool (locked, cold path). Returns its hash in
// [kTextHashFirst, kTextHashFirst + kTextSlots) or 0 when empty/invalid/full. Identical
// strings return the same hash.
uint32_t add_text(std::string_view text) noexcept;

// Lock-free lookup used by the detour path. Returns the NUL-terminated string or nullptr.
const char* lookup_text(uint32_t hash) noexcept;

// Test helpers (never call reset while the game detour may be running).
void reset_text_pool_for_tests() noexcept;
std::size_t text_pool_used_for_tests() noexcept;

// Test helpers for the chained CText::Get original trampoline.
void set_ctext_original_for_tests(const void* fn) noexcept;
const void* get_ctext_original_for_tests() noexcept;

// Snapshot of the title "Call ended" text hashes captured during the handsfree window.
std::size_t call_ended_hashes_snapshot(uint32_t* out, std::size_t cap) noexcept;

// --- Notification feed state machine ---------------------------------------

// Abstract feed backend: the real game implementation lives in game_notify.cpp; tests
// substitute a fake to exercise queue/expiry/dedup/capacity without the game.
struct FeedBackend {
    virtual ~FeedBackend() = default;
    // Called at the start of each tick/shutdown (title script thread).
    virtual void begin_tick() {}
    // Re-resolves the game's notification provider and list. False if not reachable now.
    virtual bool refresh() = 0;
    // Inserts one notification row. True when the row is in the feed (published).
    virtual bool append(uint32_t uid, int kind, uint32_t header_hash, uint32_t body_hash) = 0;
    // Removes the row matching uid/header. True when it is no longer in the feed.
    virtual bool remove(uint32_t uid, uint32_t header_hash) = 0;
    // Removes title-owned feed rows whose header or body text hash is one of the suppressed
    // "Call ended" hashes (used while handsfree keeps the Discord call alive).
    virtual void suppress_call_ended_rows(const uint32_t* /*hashes*/, std::size_t /*count*/) {}
    // True when a title call banner row (CondensedMessage with a PengVIn call-label header) is
    // in the refreshed HUD notification list.
    virtual bool title_call_banner_present() { return false; }
    // True when the provider binding is still bound (or cannot be checked safely).
    virtual bool provider_bound_any_thread() = 0;
    // True after a guarded game call faulted or the feed is structurally unusable.
    virtual bool faulted() const { return false; }
    // Human-readable reason for faulted().
    virtual const char* fault_reason() const { return ""; }
    // Called when a queued notification expires without ever being published.
    virtual void on_unpublished_expiry() {}
};

// Queue/expiry/dedup engine. Thread-safe: push/enqueue may run on any thread, tick and
// shutdown run on the title script thread.
class Engine {
public:
    using ClockFn = uint64_t (*)();

    Engine() = default;
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    void configure(FeedBackend* backend, ClockFn clock, uint32_t uid_first = kUidFirst);
    void set_clock(ClockFn clock) noexcept;

    void set_available(bool value) noexcept;
    bool available() const noexcept;
    bool stopped() const noexcept;
    bool has_work() const noexcept;

    // kind: kKindSms or kKindCall; hashes must be nonzero. Returns false when unavailable,
    // stopped, invalid, or all kMaxNotifications slots are in use.
    bool enqueue(int kind, uint32_t header_hash, uint32_t body_hash, uint32_t duration_ms);

    // Publish queued items and retire expired ones using the configured backend.
    void tick();

    // Best-effort removal of published items, drop pending ones, stop the engine.
    void shutdown();

    std::size_t item_count() const noexcept;

private:
    struct Item {
        uint32_t uid = 0;
        uint32_t header_hash = 0;
        uint32_t body_hash = 0;
        uint64_t expires_ms = 0;
        uint8_t kind = 0;
        bool published = false;
    };

    uint64_t now_ms() const noexcept;

    mutable std::mutex mu_;
    FeedBackend* backend_ = nullptr;
    ClockFn clock_ = nullptr;
    Item items_[kMaxNotifications]{};
    uint32_t next_uid_ = kUidFirst;
    bool available_ = false;
    bool stopped_ = false;
};

// Test hook: replace the clock used by the global engine (nullptr restores steady clock).
void set_clock_for_tests(Engine::ClockFn fn) noexcept;

// The MurmurHash3 x64-128 lower-half dictionary key the game uses for picture names
// (same algorithm as VISE's picture_key_for_name).
uint64_t picture_key_for_name(std::string_view name) noexcept;

}  // namespace game_notify

#endif  // VICORD_GAME_NOTIFY_HPP
