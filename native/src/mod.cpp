// Vicord: a native PengVIn phone app that puts Discord (text + background voice) on the in-game
// phone. The phone UI, input and rendering live in this native mod; all Discord networking and
// voice work runs in a bundled `vicord-helper` child process started through PengVIn's
// network-enabled program runner. The two talk over framed pipes (specs/vicord/protocol.md).
//
// Incoming 1-to-1 / group calls use PengVIn's native calls interface (host->calls, ABI v1.9) so the
// title shows its own incoming-call UI, ringtone, caller picture and native answer/decline/hang-up
// controls, kept in sync with the helper's call state. Outgoing calls / server voice run in the
// helper and play through the game's audio stream; the title call UI is never started for them.
// Deliberately NOT used: host->line, input_ext.inject_key, phone.close, host->saves,
// Contacts/Messages.

#include "pengvin_mod.h"

#ifndef PENGVIN_MOD_EXPORT
#define PENGVIN_MOD_EXPORT __attribute__((visibility("default")))
#endif

#include "audio_out.hpp"
#include "bridge.hpp"
#include "clock_sync.hpp"
#include "game_notify.hpp"
#include "json.hpp"
#include "prompt_guard.hpp"
#include "render.hpp"
#include "ui.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <deque>
#include <map>
#include <unordered_set>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <thread>
#include <time.h>
#include <vector>

namespace {

constexpr size_t kScreenBytes =
    static_cast<size_t>(vicord::SCREEN_W) * vicord::SCREEN_H * 4u;
constexpr int kLoopIntervalMs = 16;    // ~60 Hz worker loop
constexpr int kBridgePollMs = 8;       // poll timeout for helper pipes
constexpr int64_t kPeriodicRenderMs = 250;
constexpr int64_t kCallNotifyWaitMs = 300;  // notify-before-call-event grace period
constexpr size_t kMaxCachedImages = 256;
constexpr size_t kMaxCachedImageBytes = 24u * 1024u * 1024u;
// Only small avatars are forwarded to the native notification feed; chat photos and animation
// frames stay in the mod/UI caches so they never evict notification avatars from game_notify.
constexpr size_t kMaxNotifyImageDim = 128;
constexpr size_t kMaxNotifyImageBytes = kMaxNotifyImageDim * kMaxNotifyImageDim * 4u;

int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// Wall-clock Unix epoch ms. Used only to convert the helper's call.started_at (Unix ms) into the
// monotonic now_ms() domain the UI renders with.
int64_t unix_now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

void sleep_ms(int ms) {
    if (ms <= 0) return;
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = static_cast<long>(ms % 1000) * 1000L * 1000L;
    ::nanosleep(&ts, nullptr);
}

pengvin_utf8_t utf8_view(const std::string& s) {
    return pengvin_utf8_t{reinterpret_cast<const uint8_t*>(s.data()), s.size()};
}

std::string from_utf8(pengvin_utf8_t v) {
    if (!v.data || v.len == 0) return "";
    return std::string(reinterpret_cast<const char*>(v.data), v.len);
}

struct CachedImage {
    uint16_t w = 0;
    uint16_t h = 0;
    std::vector<uint8_t> rgba;
};

// The helper's current call object (protocol.md "Call object"), tracked on the worker thread.
struct HelperCall {
    std::string state;  // idle/ringing_in/ringing_out/connecting/connected
    std::string kind;   // none/dm/group/guild
    std::string id;
    std::string title;
    std::string subtitle;
    uint32_t avatar = 0;
    std::vector<std::string> participants;
};

// A call-style notify waiting to see whether the title's incoming call UI takes it instead of the
// native feed fallback (the helper sends `notify` before the `call` event).
struct CallNotifyPayload {
    bool active = false;
    int kind = 1;  // game_notify::kKindCall
    std::string header;
    std::string body;
    uint32_t duration_ms = 4000;
    std::string channel;
    uint32_t avatar = 0;
    std::string fallback_text;
    int64_t deadline_ms = 0;
};

struct Mod {
    const pengvin_host_api_t* host = nullptr;
    pengvin_mod_callbacks_t* callbacks = nullptr;
    uint32_t app_id = 0;
    std::string mod_dir;
    std::string data_dir;
    std::string helper_data_dir;

    std::mutex mu;
    vicord::Ui ui;
    bool ui_ready = false;
    bool dirty = true;
    bool app_open = false;
    bool prompt_guard_diag_logged = false;  // script thread only
    vicord::PromptGuard prompt_guard;       // script thread only

    vicord::Bridge bridge;
    vicord::AudioOut audio;

    std::atomic<bool> stopping{false};
    std::atomic<bool> typing_wanted{false};
    bool want_text_sent = false;  // worker only
    bool typing_held = false;     // worker only
    std::set<uint8_t> keys_ours;  // script thread only (on_key)

    uint32_t cfg_reconnect = 0;
    uint32_t cfg_sign_out = 0;
    uint32_t cfg_login = 0;

    // UI send callback bookkeeping (separate lock: UI calls send() while mu is held).
    std::mutex send_mu;
    std::string last_open_json;

    // Guarded by mu (BACK navigation probe).
    std::vector<uint8_t> back_before;

    // Incoming-call sync with the title's calls API (guarded by call_mu; cb_call_news runs on the
    // title script thread, the worker starts/ends calls).
    std::mutex call_mu;
    uint32_t game_call_id = 0;
    bool game_call_answered = false;
    bool game_call_incoming = false;  // title call started for an incoming Discord call
    std::string game_call_helper_key;
    std::string game_call_handsfree_key;  // helper call key dismissed via handsfree (no restart)
    // Worker-only helper call tracking.
    HelperCall current_call;
    std::string incoming_ring_key;
    bool incoming_start_failed = false;
    std::string call_native_refused_key;  // outgoing/VC call whose calls.start failed (fallback toast)
    CallNotifyPayload pending_call_notify;
    // Worker-only call toast tracking (AC27).
    std::string call_toast_key;
    bool call_toast_incoming = false;
    bool call_toast_start_sent = false;
    bool call_toast_connected_sent = false;

    // Bounded image cache (bounded id -> RGBA) for calls.start pictures and chat photos. Small
    // avatar images are also forwarded to game_notify_set_image; large photos are not.
    std::mutex image_mu;
    std::map<uint32_t, CachedImage> image_cache;
    std::deque<uint32_t> image_order;
    std::unordered_set<uint32_t> image_requested;
    size_t image_cache_bytes = 0;

    // Notification "Up" interception: pending conversation to open, cached phone-up state and
    // previous D-pad Up edge per pad slot.
    std::mutex pending_mu;
    std::string pending_open_channel;
    std::atomic<bool> phone_up{true};
    std::atomic<bool> handsfree_prompt_visible{false};  // script tick updates; overlay reads
    std::atomic<uint32_t> pad_prev{0};
    std::atomic<uint32_t> pad_y_prev{0};

    // Worker-only fields.
    std::thread worker;
    std::vector<uint8_t> paint_buf;
    int64_t last_render_ms = 0;
    bool unread = false;
    bool mark_valid = false;
    bool last_mark = false;
    bool force_mark = false;
    bool down_reported = false;
    std::string down_reason;
    bool phone_open_refused_logged = false;

    void worker_main();
    void handle_event(const vicord::JsonValue& ev);
    void handle_helper_down(const std::string& reason);
    void on_ui_send(const std::string& json);
    void process_call_event(const HelperCall& c, int64_t now);
    bool ensure_game_call_started(const HelperCall& c, const std::string& key, bool dials,
                                  bool incoming);
    void queue_pending_open(const std::string& channel);
    void store_image(uint32_t id, uint16_t w, uint16_t h, const std::vector<uint8_t>& rgba);
    bool get_image_copy(uint32_t id, CachedImage& out);
};

void host_log(Mod* m, pengvin_log_level_t level, const std::string& text) {
    if (!m || !m->host || !m->host->log) return;
    const std::string line = "Vicord: " + text;
    m->host->log(m->host->ctx, level, utf8_view(line));
}

void log_error(Mod* m, const std::string& text) { host_log(m, PENGVIN_LOG_ERROR, text); }
void log_warn(Mod* m, const std::string& text) { host_log(m, PENGVIN_LOG_WARN, text); }
void log_info(Mod* m, const std::string& text) { host_log(m, PENGVIN_LOG_INFO, text); }

// Exception-safe logging for catch blocks: building the log line may itself throw (e.g. OOM), and
// no exception may escape a callback boundary.
void safe_log(Mod* m, pengvin_log_level_t level, const char* text) noexcept {
    try {
        if (!m || !m->host || !m->host->log) return;
        const std::string line = std::string("Vicord: ") + text;
        m->host->log(m->host->ctx, level, utf8_view(line));
    } catch (...) {
    }
}

void refresh_typing_desired_locked(Mod& m) {
    const bool want = m.app_open && m.ui_ready && m.ui.wants_text();
    m.typing_wanted.store(want, std::memory_order_release);
}

void sync_typing_host(Mod& m) {
    if (!m.host) return;
    const bool want = m.typing_wanted.load(std::memory_order_acquire);
    if (want != m.want_text_sent) {
        if (m.host->input_ext.set_want_text) {
            m.host->input_ext.set_want_text(m.host->input_ext.ctx, want);
        }
        m.want_text_sent = want;
    }
    if (want && !m.typing_held) {
        if (m.host->input.focus && m.host->input.focus(m.host->input.ctx, true)) {
            m.typing_held = true;
        }
    } else if (!want && m.typing_held) {
        if (m.host->input.focus) m.host->input.focus(m.host->input.ctx, false);
        m.typing_held = false;
    }
}

void drain_typed_into_ui(Mod& m) {
    if (!m.host || !m.host->input_ext.drain_typed) return;
    uint32_t cps[256];
    std::string text;
    for (;;) {
        const size_t n = m.host->input_ext.drain_typed(m.host->input_ext.ctx, cps, 256);
        if (n == 0) break;
        for (size_t i = 0; i < n; ++i) {
            const uint32_t cp = cps[i];
            if (cp < 0x20 || cp == 0x7F) continue;
            text += vicord::encode_utf8(cp);
        }
        if (n < 256) break;
    }
    if (text.empty()) return;
    std::lock_guard<std::mutex> lk(m.mu);
    if (!m.app_open || !m.ui_ready) return;
    m.ui.on_text(text);
    m.ui.mark_dirty();
    refresh_typing_desired_locked(m);
    m.dirty = true;
}

// Toast text for a helper `notify` event: the helper sends the full formatted toast in `title`
// (e.g. "Alex: are you on tonight?", "Alex is calling you",
// "Alex started a group call · Alex, Sam, Jo"), with `text` as fallback.
std::string compose_notify_text(const vicord::JsonValue& ev) {
    const std::string title = ev.str("title");
    if (!title.empty()) return title;
    return ev.str("text");
}

// Splits a helper `notify` event into the game's native phone notification feed payload:
// DMs/mentions become an incoming-message pill (header: "Author" or "Author mentioned you in
// #channel", body: preview), calls become the condensed incoming-call entry (header: title,
// body: short line). Returns false for unknown kinds so the caller keeps the toast fallback.
bool compose_native_notify(const std::string& notify_kind, const vicord::JsonValue& ev,
                           int& kind, std::string& header, std::string& body) {
    const std::string title = compose_notify_text(ev);
    if (title.empty()) return false;
    if (notify_kind == "call_dm") {
        kind = game_notify::kKindCall;
        header = title;
        body = "Incoming voice call";
        return true;
    }
    if (notify_kind == "call_group") {
        kind = game_notify::kKindCall;
        header = title;
        body = "Group call · open Vicord to answer";
        return true;
    }
    if (notify_kind == "dm" || notify_kind == "mention") {
        kind = game_notify::kKindSms;
        const std::size_t split = title.find(": ");
        if (split != std::string::npos && split > 0) {
            header = title.substr(0, split);
            body = title.substr(split + 2);
        } else {
            header = title;
        }
        if (body.empty()) body = ev.str("text");
        if (body.empty()) body = title;
        return !header.empty() && !body.empty();
    }
    return false;
}

// ---------------------------------------------------------------------------
// Incoming-call helpers (title calls API sync + avatars)
// ---------------------------------------------------------------------------

void cb_call_news(uintptr_t user, uint32_t id, uint32_t news);

bool call_is_incoming(const HelperCall& c) {
    return c.state == "ringing_in" && (c.kind == "dm" || c.kind == "group");
}

bool call_is_idle(const HelperCall& c) {
    return c.state.empty() || c.state == "idle" || c.kind == "none";
}

// Identity of the helper's current call; state is deliberately excluded so ringing_in ->
// connecting -> connected stay the same call.
std::string call_key(const HelperCall& c) {
    if (call_is_idle(c)) return "";
    if (!c.id.empty()) return c.kind + "|" + c.id;
    return c.kind + "|" + c.title;
}

bool parse_call_event(const vicord::JsonValue& ev, HelperCall& out) {
    if (!ev.is_object()) return false;
    out = HelperCall{};
    out.state = ev.str("state");
    out.kind = ev.str("kind");
    out.id = ev.str("id");
    out.title = ev.str("title");
    out.subtitle = ev.str("subtitle");
    const long long avatar = ev.integer("avatar", 0);
    out.avatar = avatar > 0
                     ? static_cast<uint32_t>(std::min<long long>(avatar, 0xFFFFFFFFLL))
                     : 0u;
    if (const vicord::JsonValue* parts = ev.get("participants");
        parts != nullptr && parts->is_array()) {
        for (const auto& p : parts->array) {
            if (p.is_string() && !p.string.empty()) out.participants.push_back(p.string);
        }
    }
    return true;
}

// Validates UTF-8, drops control characters and truncates on a codepoint boundary to max_bytes.
std::string sanitize_utf8_truncate(const std::string& in, size_t max_bytes) {
    std::string out;
    out.reserve(std::min(in.size(), max_bytes));
    size_t i = 0;
    while (i < in.size() && out.size() < max_bytes) {
        const unsigned char c = static_cast<unsigned char>(in[i]);
        size_t len = 0;
        uint32_t cp = 0;
        if (c < 0x80) {
            len = 1;
            cp = c;
        } else if ((c & 0xE0) == 0xC0) {
            len = 2;
            cp = c & 0x1Fu;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
            cp = c & 0x0Fu;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
            cp = c & 0x07u;
        } else {
            out.push_back('?');
            ++i;
            continue;
        }
        if (i + len > in.size()) {
            out.push_back('?');
            ++i;
            continue;
        }
        bool valid = true;
        for (size_t k = 1; k < len; ++k) {
            const unsigned char cc = static_cast<unsigned char>(in[i + k]);
            if ((cc & 0xC0) != 0x80) {
                valid = false;
                break;
            }
            cp = (cp << 6) | (cc & 0x3Fu);
        }
        const bool overlong = (len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) ||
                              (len == 4 && cp < 0x10000);
        const bool bad_range = cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF);
        if (!valid || overlong || bad_range) {
            out.push_back('?');
            ++i;
            continue;
        }
        if (cp < 0x20 || cp == 0x7F) {
            i += len;
            continue;
        }
        if (out.size() + len > max_bytes) break;
        out.append(in, i, len);
        i += len;
    }
    return out;
}

// Clears the active game call state; caller must hold call_mu. Returns the old call id.
uint32_t take_game_call_locked(Mod& m) {
    const uint32_t id = m.game_call_id;
    m.game_call_id = 0;
    m.game_call_answered = false;
    m.game_call_incoming = false;
    m.game_call_helper_key.clear();
    return id;
}

void end_game_call(Mod& m, uint32_t id, const char* why) {
    if (id == 0) return;
    if (m.host && m.host->calls.end) {
        m.host->calls.end(m.host->calls.ctx, id);
        log_info(&m, std::string("game call ended (") + why + ")");
    }
}

// Shows a call-style notification through the native feed + chime, falling back to host->toast
// when the native feed is unavailable.
// Make sure the native notification store has an avatar image before pushing a notification:
// re-register it from the mod's image cache (refreshing its LRU slot) or ask the helper to resend
// the cached frame / fetch it again. Also used before starting an incoming game call picture.
void prime_notify_avatar(Mod& m, uint32_t avatar_id) {
    if (avatar_id == 0) return;
    CachedImage img;
    if (m.get_image_copy(avatar_id, img)) {
        try {
            game_notify_set_image(avatar_id, img.w, img.h, img.rgba);
        } catch (...) {
        }
        return;
    }
    bool request = false;
    {
        std::lock_guard<std::mutex> lk(m.image_mu);
        request = m.image_requested.insert(avatar_id).second;
    }
    if (request) {
        try {
            m.bridge.send_json("{\"t\":\"image_need\",\"id\":" +
                               std::to_string(avatar_id) + "}");
        } catch (...) {
        }
    }
}

void deliver_call_notify(Mod& m, const CallNotifyPayload& p) {
    prime_notify_avatar(m, p.avatar);
    bool queued = false;
    try {
        queued = game_notify_push(p.kind, p.header, p.body, p.duration_ms, p.channel, p.avatar);
    } catch (...) {
        queued = false;
    }
    if (!queued && m.host && m.host->toast && !p.fallback_text.empty()) {
        m.host->toast(m.host->ctx, utf8_view(p.fallback_text), p.duration_ms);
    }
    m.audio.play_notify_chime();
}

// Shows a call-style native feed toast (green call badge) with host->toast fallback. No chime:
// synthesized call toasts are informational (outgoing start, voice connected, handsfree hint).
void push_call_toast(Mod& m, const HelperCall& c, const std::string& header,
                     const std::string& body, uint32_t duration_ms) {
    if (header.empty()) return;
    prime_notify_avatar(m, c.avatar);
    bool queued = false;
    try {
        queued = game_notify_push(game_notify::kKindCall, header, body, duration_ms, c.id, c.avatar);
    } catch (...) {
        queued = false;
    }
    if (!queued && m.host && m.host->toast) {
        m.host->toast(m.host->ctx, utf8_view(header), duration_ms);
    }
}

// Handsfree is allowed once an incoming call is answered, and at any active state for
// outgoing/voice-channel title calls (their dialling/calling animation starts before ANSWERED).
bool can_activate_handsfree(Mod& m) {
    std::lock_guard<std::mutex> lk(m.call_mu);
    if (m.game_call_id == 0) return false;
    return m.game_call_answered || !m.game_call_incoming;
}

// AC26: ends only the title's native call screen (stops the held-phone animation) while the
// helper's Discord call, audio stream, mute and hang-up stay active like an outgoing call.
// The title's subsequent OVER news is ignored because the game call id was already cleared.
bool activate_handsfree(Mod& m) {
    uint32_t id = 0;
    {
        std::lock_guard<std::mutex> lk(m.call_mu);
        if (m.game_call_id == 0) return false;
        if (!m.game_call_answered && m.game_call_incoming) return false;
        const std::string key = m.game_call_helper_key;
        id = take_game_call_locked(m);
        // Remember this helper call was switched to handsfree so later helper call events do not
        // restart the title call UI for the same call.
        if (!key.empty()) m.game_call_handsfree_key = key;
    }
    m.handsfree_prompt_visible.store(false, std::memory_order_release);
    // The title call UI ends (freeing the phone) while the Discord call keeps running; suppress
    // the title's misleading ended-call "Call ended" banner until the helper call ends/changes.
    game_notify_set_call_ended_suppression(true);
    end_game_call(m, id, "handsfree");
    return true;
}

// ---------------------------------------------------------------------------
// Prompt guard (title prompt-bar hide/restore while Vicord is open), Pingu's verified approach.
// ---------------------------------------------------------------------------

bool prompt_memory_read(void* ctx, uintptr_t addr, uint8_t* out, size_t len) {
    const pengvin_host_api_t* host = static_cast<const pengvin_host_api_t*>(ctx);
    return host && host->memory.read && host->memory.read(addr, out, len);
}

bool prompt_memory_write(void* ctx, uintptr_t addr, const uint8_t* data, size_t len) {
    const pengvin_host_api_t* host = static_cast<const pengvin_host_api_t*>(ctx);
    return host && host->memory.write && host->memory.write(addr, data, len);
}

vicord::PromptMemoryApi prompt_memory_api(const pengvin_host_api_t* host) {
    vicord::PromptMemoryApi api;
    if (host && host->memory.read && host->memory.write) {
        api.ctx = const_cast<pengvin_host_api_t*>(host);
        api.read = &prompt_memory_read;
        api.write = &prompt_memory_write;
    }
    return api;
}

void update_prompt_guard(Mod& m) {
    if (!m.host) return;
    bool open = false;
    {
        std::lock_guard<std::mutex> lk(m.mu);
        open = m.app_open;
    }
    const vicord::PromptMemoryApi memory = prompt_memory_api(m.host);
    if (open && !m.prompt_guard_diag_logged) {
        m.prompt_guard_diag_logged = true;
        log_info(&m, "prompt guard: " +
                         m.prompt_guard.diagnose(m.host->title_base, m.host->title_image_size,
                                                 memory));
    } else if (!open) {
        m.prompt_guard_diag_logged = false;
    }
    auto notes = m.prompt_guard.tick(open, m.host->title_base, m.host->title_image_size, memory);
    for (const std::string& note : notes) log_info(&m, note);
}

void restore_title_prompts(Mod& m) {
    if (!m.host) return;
    const vicord::PromptMemoryApi memory = prompt_memory_api(m.host);
    auto notes = m.prompt_guard.tick(false, m.host->title_base, m.host->title_image_size, memory);
    for (const std::string& note : notes) log_info(&m, note);
}

// ---------------------------------------------------------------------------
// Mod methods
// ---------------------------------------------------------------------------

void Mod::on_ui_send(const std::string& json) {
    // Called by Ui (possibly under mu, e.g. from on_closed). Only takes send_mu and the bridge's
    // outbox mutex and appends to an in-memory buffer: no syscalls, no blocking I/O, no mu.
    try {
        bool ok = false;
        const vicord::JsonValue v = vicord::JsonValue::parse(json, &ok);
        if (ok && v.is_object() && v.str("t") == "open") {
            std::lock_guard<std::mutex> lk(send_mu);
            last_open_json = json;
        }
        bridge.send_json(json);
    } catch (...) {
        safe_log(this, PENGVIN_LOG_ERROR, "error queueing UI command");
    }
}

void Mod::store_image(uint32_t id, uint16_t w, uint16_t h, const std::vector<uint8_t>& rgba) {
    if (id == 0 || w == 0 || h == 0) return;
    if (rgba.size() != static_cast<size_t>(w) * h * 4u) return;
    if (rgba.size() > kMaxCachedImageBytes) return;
    std::lock_guard<std::mutex> lk(image_mu);
    image_requested.erase(id);
    auto it = image_cache.find(id);
    if (it != image_cache.end()) {
        image_cache_bytes -= it->second.rgba.size();
        image_cache.erase(it);
        image_order.erase(std::remove(image_order.begin(), image_order.end(), id),
                          image_order.end());
    }
    while (!image_cache.empty() &&
           (image_cache.size() >= kMaxCachedImages ||
            image_cache_bytes + rgba.size() > kMaxCachedImageBytes)) {
        const uint32_t old = image_order.front();
        image_order.pop_front();
        auto oit = image_cache.find(old);
        if (oit != image_cache.end()) {
            image_cache_bytes -= oit->second.rgba.size();
            image_cache.erase(oit);
        }
    }
    CachedImage ci;
    ci.w = w;
    ci.h = h;
    ci.rgba = rgba;
    image_cache_bytes += ci.rgba.size();
    image_cache.emplace(id, std::move(ci));
    image_order.push_back(id);
}

bool Mod::get_image_copy(uint32_t id, CachedImage& out) {
    if (id == 0) return false;
    std::lock_guard<std::mutex> lk(image_mu);
    auto it = image_cache.find(id);
    if (it == image_cache.end()) return false;
    out = it->second;
    return true;
}

void Mod::queue_pending_open(const std::string& channel) {
    if (channel.empty()) return;
    std::lock_guard<std::mutex> lk(pending_mu);
    pending_open_channel = channel;
}

bool Mod::ensure_game_call_started(const HelperCall& c, const std::string& key, bool dials,
                                   bool incoming) {
    // Already showing a title call for this helper call?
    uint32_t stale = 0;
    {
        std::lock_guard<std::mutex> lk(call_mu);
        if (game_call_id != 0) {
            if (game_call_helper_key == key) return true;
            stale = take_game_call_locked(*this);
        }
    }
    if (stale != 0) end_game_call(*this, stale, "replaced by a new call");
    if (incoming && incoming_start_failed) return false;
    if (!incoming && call_native_refused_key == key) return false;
    if (!host || !host->calls.start || !host->calls.end) {
        if (incoming) incoming_start_failed = true;
        else call_native_refused_key = key;
        log_warn(this, incoming ? "incoming call: host calls API unavailable; using notification fallback"
                                : "outgoing/voice call: host calls API unavailable; using toast fallback");
        return false;
    }

    std::string name = sanitize_utf8_truncate(c.title, 128);
    if (name.empty()) name = incoming ? "Incoming call" : "Voice call";
    CachedImage pic;
    if (c.avatar != 0 && !get_image_copy(c.avatar, pic)) prime_notify_avatar(*this, c.avatar);
    const bool have_pic = c.avatar != 0 && get_image_copy(c.avatar, pic) && pic.w > 0 &&
                          pic.h > 0 && pic.w <= PENGVIN_PHONE_ICON_MOST &&
                          pic.h <= PENGVIN_PHONE_ICON_MOST &&
                          pic.rgba.size() == static_cast<size_t>(pic.w) * pic.h * 4u;
    pengvin_call_t call{};
    call.size = sizeof(call);
    call.flags = dials ? PENGVIN_CALL_DIALS : 0;  // dial (outgoing/VC) or ring (incoming)
    call.name = utf8_view(name);
    call.picture = have_pic ? pic.rgba.data() : nullptr;
    call.picture_width = have_pic ? pic.w : 0;
    call.picture_height = have_pic ? pic.h : 0;
    call.title_picture = 0;
    call.on_news = &cb_call_news;
    call.user = reinterpret_cast<uintptr_t>(this);
    const uint32_t id = host->calls.start(host->calls.ctx, &call);
    if (id == 0) {
        if (incoming) incoming_start_failed = true;
        else call_native_refused_key = key;
        log_warn(this, incoming
                           ? "incoming call: game calls API refused; using notification fallback"
                           : "outgoing/voice call: game calls API refused; using toast fallback");
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(call_mu);
        game_call_id = id;
        game_call_answered = false;
        game_call_incoming = incoming;
        game_call_helper_key = key;
    }
    if (incoming) incoming_start_failed = false;
    log_info(this, std::string(incoming ? "incoming call" : "outgoing/voice call") +
                       ": started native game call (id " + std::to_string(id) +
                       (dials ? ", dials" : "") + ")");
    return true;
}

void Mod::process_call_event(const HelperCall& c, int64_t /*now*/) {
    const std::string key = call_key(c);
    const bool idle = key.empty();

    // Track call orientation/toast state per call (AC27/AC31).
    if (idle) {
        call_toast_key.clear();
        call_toast_incoming = false;
        call_toast_start_sent = false;
        call_toast_connected_sent = false;
        call_native_refused_key.clear();
        game_notify_set_call_ended_suppression(false);
        std::lock_guard<std::mutex> lk(call_mu);
        game_call_handsfree_key.clear();
    } else if (key != call_toast_key) {
        game_notify_set_call_ended_suppression(false);
        call_toast_key = key;
        call_toast_incoming = call_is_incoming(c);
        call_toast_start_sent = false;
        call_toast_connected_sent = false;
        call_native_refused_key.clear();
        std::lock_guard<std::mutex> lk(call_mu);
        if (game_call_handsfree_key != key) game_call_handsfree_key.clear();
    } else if (call_is_incoming(c)) {
        call_toast_incoming = true;
    }

    // Helper call ended or changed to a different call while a game call is still active: take it
    // back (remote declined/cancelled, or the player ended it in Vicord). The resulting OVER/REFUSED
    // news is ignored because our id is already cleared.
    uint32_t end_id = 0;
    {
        std::lock_guard<std::mutex> lk(call_mu);
        if (game_call_id != 0 && (idle || game_call_helper_key != key)) {
            end_id = take_game_call_locked(*this);
        }
    }
    if (end_id != 0) {
        end_game_call(*this, end_id, idle ? "helper call ended" : "helper call changed");
    }

    if (idle) {
        incoming_ring_key.clear();
        incoming_start_failed = false;
        call_native_refused_key.clear();
        pending_call_notify = CallNotifyPayload{};
        return;
    }

    if (call_is_incoming(c)) {
        if (incoming_ring_key != key) {
            incoming_ring_key = key;
            incoming_start_failed = false;
        }
        const bool active = ensure_game_call_started(c, key, /*dials=*/false, /*incoming=*/true);
        if (pending_call_notify.active) {
            if (active) {
                // Native incoming-call UI + ringtone owns the ring: suppress feed notification.
                pending_call_notify = CallNotifyPayload{};
            } else if (incoming_start_failed) {
                const CallNotifyPayload p = pending_call_notify;
                pending_call_notify = CallNotifyPayload{};
                deliver_call_notify(*this, p);
            } else {
                pending_call_notify = CallNotifyPayload{};
            }
        }
        return;
    }

    // Not ringing_in anymore: a deferred call notification is stale.
    if (pending_call_notify.active) pending_call_notify = CallNotifyPayload{};

    if (call_toast_incoming && (c.state == "connecting" || c.state == "connected")) {
        // Incoming call we started: if the player answered in Vicord (in-app card) rather than on
        // the title call UI, take back the ringing game call; if answered on the title UI, keep it.
        uint32_t take_back = 0;
        {
            std::lock_guard<std::mutex> lk(call_mu);
            if (game_call_id != 0 && game_call_helper_key == key && !game_call_answered) {
                take_back = take_game_call_locked(*this);
            }
        }
        if (take_back != 0) end_game_call(*this, take_back, "answered in Vicord");
    }

    // AC27: outgoing DM/group calls and own server voice-channel joins use the title's real call
    // UI (DIALS: dials then auto-answers, showing the actual in-game call toast/pill with timer).
    // If the calls interface refuses/unavailable, fall back to a call-style notification toast.
    bool fallback_toast = false;
    if (!call_toast_incoming && (c.kind == "dm" || c.kind == "group" || c.kind == "guild")) {
        const bool active_state = (c.kind == "guild")
                                      ? (c.state == "connecting" || c.state == "connected")
                                      : (c.state == "ringing_out" || c.state == "connecting" ||
                                         c.state == "connected");
        bool handsfree_done = false;
        {
            std::lock_guard<std::mutex> lk(call_mu);
            handsfree_done = !game_call_handsfree_key.empty() && game_call_handsfree_key == key;
        }
        if (active_state && !handsfree_done) {
            bool already_active = false;
            {
                std::lock_guard<std::mutex> lk(call_mu);
                already_active = game_call_id != 0 && game_call_helper_key == key;
            }
            if (!already_active) {
                const bool started = ensure_game_call_started(c, key, /*dials=*/true, /*incoming=*/false);
                fallback_toast = !started && call_native_refused_key == key;
            }
        }
    }
    if (fallback_toast) {
        if (c.kind == "dm" || c.kind == "group") {
            if (!call_toast_start_sent) {
                const std::string title = c.title.empty() ? "Voice call" : c.title;
                const std::string body = c.kind == "group" ? "Group call" : "Voice call";
                std::string header;
                if (c.state == "connected") {
                    header = "In call with " + title;
                } else {
                    header = "Calling " + title + "…";
                }
                push_call_toast(*this, c, header, body, 5000);
                call_toast_start_sent = true;
                call_toast_connected_sent = (c.state == "connected");
            }
        } else if (c.kind == "guild") {
            if (c.state == "connected" && !call_toast_connected_sent) {
                const std::string title = c.title.empty() ? "Voice channel" : c.title;
                const std::string body = c.subtitle.empty() ? "Voice channel" : c.subtitle;
                push_call_toast(*this, c, "Voice connected · " + title, body, 5000);
                call_toast_connected_sent = true;
            }
        }
    }
}

void Mod::handle_event(const vicord::JsonValue& ev) {
    try {
        const std::string t = ev.str("t");

        if (t == "hello_ok") {
            down_reported = false;
            down_reason.clear();
            // If the helper restarted while a view was open in the phone UI, re-subscribe it.
            std::string replay;
            {
                std::lock_guard<std::mutex> lk(send_mu);
                replay = last_open_json;
            }
            if (!replay.empty()) bridge.send_json(replay);
        }

        const bool is_notify = (t == "notify");
        std::string notify_kind;
        bool toast = false;
        std::string toast_text;
        uint32_t toast_ms = 4000;
        bool chime = false;
        bool is_call_notify = false;
        CallNotifyPayload call_payload;
        bool have_call = false;
        HelperCall parsed_call;
        const int64_t now = now_ms();

        if (is_notify) {
            notify_kind = ev.str("kind");
            toast_text = compose_notify_text(ev);
            const long long dur = ev.integer("duration_ms", 4000);
            toast_ms = dur > 0 ? static_cast<uint32_t>(std::min<long long>(dur, 30000)) : 4000;
            toast = !toast_text.empty();
            if (notify_kind == "dm" || notify_kind == "mention") {
                chime = true;
                // Only DMs and @mentions make the tile unread dot. Calls must not latch it: the
                // helper's unread.total never changes for calls.
                unread = true;
                force_mark = true;
            } else if (notify_kind == "call_dm" || notify_kind == "call_group") {
                is_call_notify = true;
                call_payload.kind = game_notify::kKindCall;
                call_payload.duration_ms = toast_ms;
                call_payload.channel = ev.str("channel");
                const long long avatar = ev.integer("avatar", 0);
                call_payload.avatar =
                    avatar > 0 ? static_cast<uint32_t>(std::min<long long>(avatar, 0xFFFFFFFFLL))
                               : 0u;
                if (!compose_native_notify(notify_kind, ev, call_payload.kind, call_payload.header,
                                           call_payload.body)) {
                    call_payload.header = toast_text;
                    call_payload.body = "Incoming voice call";
                }
                call_payload.fallback_text = toast_text;
            } else {
                chime = true;
            }
        } else if (t == "toast") {
            // Optional helper-initiated toast (login/session errors); shown without the
            // notification chime and also passed to the UI.
            toast_text = ev.str("text");
            const long long dur = ev.integer("duration_ms", 4000);
            toast_ms = dur > 0 ? static_cast<uint32_t>(std::min<long long>(dur, 30000)) : 4000;
            toast = !toast_text.empty();
        } else if (t == "unread") {
            unread = ev.integer("total", 0) > 0;
        } else if (t == "call") {
            have_call = parse_call_event(ev, parsed_call);
            if (have_call) {
                // Gate voice PCM/streams to an active call: idle closes the stream now and late
                // helper frames after hangup are dropped instead of reopening it while idle.
                audio.set_call_active(!call_is_idle(parsed_call));
            }
        }

        {
            std::lock_guard<std::mutex> lk(mu);
            if (ui_ready) {
                if (t == "call") {
                    // Helper call.started_at is Unix epoch ms; the UI timer compares it with the
                    // monotonic now_ms() clock, so translate it at this boundary (AC24).
                    vicord::JsonValue ui_ev = ev;
                    vicord::normalize_call_event_clock(ui_ev, now, unix_now_ms());
                    ui.apply_event(ui_ev);
                } else {
                    ui.apply_event(ev);
                }
                ui.mark_dirty();
            }
            dirty = true;
        }

        if (have_call) {
            current_call = parsed_call;
            process_call_event(parsed_call, now);
        }

        if (is_call_notify) {
            // Resolve any earlier deferred call notify first (deliver fallback unless a game call
            // took over).
            if (pending_call_notify.active) {
                bool has_gc = false;
                {
                    std::lock_guard<std::mutex> lk(call_mu);
                    has_gc = game_call_id != 0;
                }
                if (has_gc) {
                    pending_call_notify = CallNotifyPayload{};
                } else {
                    const CallNotifyPayload old = pending_call_notify;
                    pending_call_notify = CallNotifyPayload{};
                    deliver_call_notify(*this, old);
                }
            }
            bool has_game_call = false;
            {
                std::lock_guard<std::mutex> lk(call_mu);
                has_game_call = game_call_id != 0;
            }
            if (has_game_call) {
                // Title incoming-call UI is ringing: suppress feed notification + chime.
            } else if (call_is_incoming(current_call)) {
                // Call event arrived first. Start the title call now if not attempted yet.
                const std::string key = call_key(current_call);
                if (incoming_ring_key != key) {
                    incoming_ring_key = key;
                    incoming_start_failed = false;
                }
                if (!incoming_start_failed)
                    ensure_game_call_started(current_call, key, /*dials=*/false, /*incoming=*/true);
                bool gc_now = false;
                {
                    std::lock_guard<std::mutex> lk(call_mu);
                    gc_now = game_call_id != 0;
                }
                if (!gc_now) {
                    // Calls API unavailable/refused: native feed fallback + chime.
                    deliver_call_notify(*this, call_payload);
                }
            } else {
                // Notify arrived before the call event: wait briefly for it so a native call start
                // can suppress the fallback notification (covers both event orders).
                call_payload.active = true;
                call_payload.deadline_ms = now + kCallNotifyWaitMs;
                pending_call_notify = call_payload;
            }
        }

        bool native_queued = false;
        if (is_notify && toast && !is_call_notify) {
            try {
                int native_kind = 0;
                std::string native_header;
                std::string native_body;
                if (compose_native_notify(notify_kind, ev, native_kind, native_header,
                                          native_body)) {
                    const std::string channel = ev.str("channel");
                    const long long avatar = ev.integer("avatar", 0);
                    const uint32_t avatar_id =
                        avatar > 0
                            ? static_cast<uint32_t>(std::min<long long>(avatar, 0xFFFFFFFFLL))
                            : 0u;
                    prime_notify_avatar(*this, avatar_id);
                    native_queued = game_notify_push(native_kind, native_header, native_body,
                                                     toast_ms, channel, avatar_id);
                }
            } catch (...) {
                native_queued = false;
            }
        }
        if (toast && !native_queued && host && host->toast && !is_call_notify) {
            host->toast(host->ctx, utf8_view(toast_text), toast_ms);
        }
        if (chime) audio.play_notify_chime();
        if (is_notify) log_info(this, "notify " + notify_kind);
    } catch (...) {
        safe_log(this, PENGVIN_LOG_ERROR, "error handling helper event");
    }
}

void Mod::handle_helper_down(const std::string& reason) {
    try {
        if (down_reported && down_reason == reason) return;
        down_reported = true;
        down_reason = reason;
        game_notify_set_call_ended_suppression(false);

        // Helper death ends any call it owned: take back the title's game call and reset tracking.
        uint32_t end_id = 0;
        {
            std::lock_guard<std::mutex> lk(call_mu);
            end_id = take_game_call_locked(*this);
        }
        if (end_id != 0) end_game_call(*this, end_id, "helper stopped");
        {
            std::lock_guard<std::mutex> lk(image_mu);
            image_requested.clear();
        }
        current_call = HelperCall{};
        incoming_ring_key.clear();
        incoming_start_failed = false;
        pending_call_notify = CallNotifyPayload{};

        const std::string offline_text =
            "{\"t\":\"status\",\"state\":\"offline\",\"reason\":\"" + vicord::json_escape(reason) +
            "\"}";
        const std::string idle_call_text =
            "{\"t\":\"call\",\"state\":\"idle\",\"kind\":\"none\",\"id\":\"\",\"title\":\"\","
            "\"subtitle\":\"\",\"guild\":\"\",\"channel\":\"\",\"participants\":[],"
            "\"started_at\":0,\"muted\":false,\"privacy_code\":\"\"}";
        bool ok_off = false;
        bool ok_call = false;
        const vicord::JsonValue offline = vicord::JsonValue::parse(offline_text, &ok_off);
        const vicord::JsonValue idle_call = vicord::JsonValue::parse(idle_call_text, &ok_call);
        {
            std::lock_guard<std::mutex> lk(mu);
            if (ui_ready) {
                if (ok_off) ui.apply_event(offline);
                if (ok_call) ui.apply_event(idle_call);
                ui.mark_dirty();
            }
            dirty = true;
        }
        audio.set_call_active(false);
        if (reason == "helper_stopped") {
            log_warn(this, "helper stopped; restarting");
        } else {
            log_error(this, "helper could not be started (" + reason + "); will retry");
        }
    } catch (...) {
        safe_log(this, PENGVIN_LOG_ERROR, "error handling helper shutdown");
    }
}

void Mod::worker_main() {
    try {
        paint_buf.resize(kScreenBytes);
    } catch (...) {
        safe_log(this, PENGVIN_LOG_ERROR, "worker: cannot allocate paint buffer");
    }
    while (!stopping.load(std::memory_order_acquire)) {
        try {
            const int64_t loop_start = now_ms();

            // Deferred call notification (notify arrived before the call event): if the call never
            // became a native title call, fall back to the feed notification + chime.
            if (pending_call_notify.active && loop_start >= pending_call_notify.deadline_ms) {
                const CallNotifyPayload p = pending_call_notify;
                pending_call_notify = CallNotifyPayload{};
                bool has_gc = false;
                {
                    std::lock_guard<std::mutex> lk(call_mu);
                    has_gc = game_call_id != 0;
                }
                if (!has_gc) deliver_call_notify(*this, p);
            }

            // Notification "Up" opened a conversation: switch the UI to Chat and bring the phone up.
            std::string open_channel;
            {
                std::lock_guard<std::mutex> lk(pending_mu);
                open_channel.swap(pending_open_channel);
            }
            if (!open_channel.empty()) {
                {
                    std::lock_guard<std::mutex> lk(mu);
                    if (ui_ready) {
                        ui.open_conversation(open_channel);
                        ui.mark_dirty();
                    }
                    dirty = true;
                }
                if (host && host->phone.open && app_id != 0) {
                    const bool opened = host->phone.open(host->phone.ctx, app_id);
                    if (!opened) {
                        if (!phone_open_refused_logged) {
                            phone_open_refused_logged = true;
                            log_warn(this, "phone.open refused; notification open skipped");
                        }
                    } else {
                        phone_open_refused_logged = false;
                    }
                }
            }

            bridge.service(loop_start, kBridgePollMs);
            const int64_t now = now_ms();
            audio.service(now);

            bool do_paint = false;
            bool do_mark = false;
            bool mark_value = false;
            {
                std::lock_guard<std::mutex> lk(mu);
                refresh_typing_desired_locked(*this);
                if (app_open && ui_ready) {
                    // Animated GIFs redraw at ~12 fps while visible; otherwise the normal cadence.
                    const int64_t interval = ui.animating() ? 80 : kPeriodicRenderMs;
                    const bool need_render =
                        dirty || ui.dirty() || (now - last_render_ms >= interval);
                    if (need_render) {
                        ui.render(now);
                        const uint8_t* pix = ui.pixels();
                        if (pix && paint_buf.size() == kScreenBytes) {
                            std::memcpy(paint_buf.data(), pix, kScreenBytes);
                            do_paint = true;
                        }
                        dirty = false;
                        last_render_ms = now;
                    }
                } else if (!app_open && dirty) {
                    dirty = false;  // painted again when the app opens
                }

                if (!mark_valid || unread != last_mark || force_mark) {
                    do_mark = true;
                    mark_value = unread;
                    last_mark = unread;
                    mark_valid = true;
                    force_mark = false;
                }
            }

            if (do_paint && host && host->phone.paint && app_id != 0 &&
                paint_buf.size() == kScreenBytes) {
                const bool painted = host->phone.paint(host->phone.ctx, app_id, paint_buf.data(),
                                                       paint_buf.size());
                if (!painted) {
                    std::lock_guard<std::mutex> lk(mu);
                    if (app_open) dirty = true;
                }
            }
            if (do_mark && host && host->phone.mark && app_id != 0) {
                host->phone.mark(host->phone.ctx, app_id,
                                 mark_value ? PENGVIN_PHONE_APP_MARK : 0u);
            }

            sync_typing_host(*this);

            const int64_t elapsed = now_ms() - loop_start;
            if (elapsed < kLoopIntervalMs) sleep_ms(static_cast<int>(kLoopIntervalMs - elapsed));
        } catch (...) {
            // Never let an exception unwind out of the worker thread (std::terminate).
            safe_log(this, PENGVIN_LOG_ERROR, "worker loop error");
            sleep_ms(kLoopIntervalMs);
        }
    }

    // Worker teardown: stop audio and close the helper pipes (the helper exits on stdin EOF).
    try {
        audio.shutdown();
    } catch (...) {
        safe_log(this, PENGVIN_LOG_ERROR, "worker: audio shutdown failed");
    }
    try {
        bridge.shutdown();
    } catch (...) {
        safe_log(this, PENGVIN_LOG_ERROR, "worker: bridge shutdown failed");
    }
}

// ---------------------------------------------------------------------------
// Phone / mod callbacks (title script thread; must return at once)
// ---------------------------------------------------------------------------

void cb_phone_opened(uintptr_t user) {
    Mod* m = reinterpret_cast<Mod*>(user);
    if (!m) return;
    try {
        const int64_t now = now_ms();
        {
            std::lock_guard<std::mutex> lk(m->mu);
            m->app_open = true;
            if (m->ui_ready) {
                m->ui.on_opened(now);
                m->ui.mark_dirty();
            }
            refresh_typing_desired_locked(*m);
            m->dirty = true;
        }
        update_prompt_guard(*m);
    } catch (...) {
        safe_log(m, PENGVIN_LOG_ERROR, "on_opened failed");
    }
}

bool render_snapshot_locked(Mod& m, int64_t now, std::vector<uint8_t>& out) {
    if (!m.ui_ready) return false;
    m.ui.render(now);
    const uint8_t* pix = m.ui.pixels();
    if (!pix) return false;
    if (out.size() != kScreenBytes) out.resize(kScreenBytes);
    std::memcpy(out.data(), pix, kScreenBytes);
    return true;
}

// Handles BACK while the app is open. Returns true when the phone should close the app.
// Ui::on_press has no "consumed" return value, so BACK is treated as consumed when the UI was
// editing text or when it changed the rendered screen (navigated back a screen); if the screen is
// unchanged, BACK at the root closes Vicord.
bool handle_back_locked(Mod& m, bool again, int64_t now) {
    if (!m.ui_ready) return true;
    if (again) {
        m.ui.on_press(vicord::PRESS_BACK, true, now);
        m.ui.mark_dirty();
        m.dirty = true;
        return false;
    }
    const bool typing_before = m.ui.wants_text();
    bool have_before = false;
    if (!typing_before) have_before = render_snapshot_locked(m, now, m.back_before);
    m.ui.on_press(vicord::PRESS_BACK, false, now);
    if (typing_before || m.ui.wants_text()) {
        m.ui.mark_dirty();
        m.dirty = true;
        return false;
    }
    if (!have_before) return true;
    m.ui.render(now);
    const uint8_t* pix = m.ui.pixels();
    if (pix && std::memcmp(pix, m.back_before.data(), kScreenBytes) != 0) {
        m.ui.mark_dirty();
        m.dirty = true;
        return false;
    }
    return true;
}

bool cb_phone_press(uintptr_t user, uint32_t press, bool again) {
    Mod* m = reinterpret_cast<Mod*>(user);
    if (!m || m->stopping.load(std::memory_order_acquire)) return false;
    try {
        const int64_t now = now_ms();
        bool close_app = false;
        {
            std::lock_guard<std::mutex> lk(m->mu);
            if (m->ui_ready) {
                if (press == vicord::PRESS_BACK) {
                    close_app = handle_back_locked(*m, again, now);
                } else {
                    m->ui.on_press(press, again, now);
                    m->ui.mark_dirty();
                    m->dirty = true;
                }
            } else if (press == vicord::PRESS_BACK) {
                close_app = true;
            }
            refresh_typing_desired_locked(*m);
        }
        return !close_app;
    } catch (...) {
        // Safe fallback: false lets the phone close the app on Back (recovering to the home
        // screen) instead of unwinding into the game.
        safe_log(m, PENGVIN_LOG_ERROR, "on_press failed");
        return false;
    }
}

void cb_phone_closed(uintptr_t user, uint32_t why) {
    Mod* m = reinterpret_cast<Mod*>(user);
    if (!m) return;
    try {
        const int64_t now = now_ms();
        {
            std::lock_guard<std::mutex> lk(m->mu);
            m->app_open = false;
            if (m->ui_ready) {
                m->ui.on_closed(why, now);
                m->ui.mark_dirty();
            }
            refresh_typing_desired_locked(*m);
            m->dirty = true;
        }
        update_prompt_guard(*m);
    } catch (...) {
        safe_log(m, PENGVIN_LOG_ERROR, "on_closed failed");
    }
}

void cb_config_button(uintptr_t user, uint32_t id) {
    Mod* m = reinterpret_cast<Mod*>(user);
    if (!m) return;
    try {
        if (id == m->cfg_reconnect) {
            m->bridge.send_json("{\"t\":\"reconnect\"}");
            m->bridge.request_respawn();
        } else if (id == m->cfg_sign_out) {
            m->bridge.send_json("{\"t\":\"sign_out\"}");
        } else if (id == m->cfg_login) {
            m->bridge.send_json("{\"t\":\"login_open\"}");
        }
    } catch (...) {
        safe_log(m, PENGVIN_LOG_ERROR, "config button failed");
    }
}

// AC26: native-looking handsfree prompt above the game's bottom-right call banner. Drawn on
// PengVIn's overlay worker; only reads the lock-free visibility flag.
void cb_overlay(uintptr_t user, const pengvin_overlay_t* s) {
    Mod* m = reinterpret_cast<Mod*>(user);
    if (!m || !s) return;
    if (!m->handsfree_prompt_visible.load(std::memory_order_acquire)) return;
    if (m->stopping.load(std::memory_order_acquire)) return;
    try {
        if (s->size < offsetof(pengvin_overlay_t, measure) + sizeof(s->measure)) return;
        if (!s->rect || !s->outline || !s->text || !s->measure) return;
        const float W = s->width, H = s->height;
        if (!std::isfinite(W) || !std::isfinite(H) || W < 64.0f || H < 64.0f) return;
        auto view = [](const char* t) {
            return pengvin_utf8_t{reinterpret_cast<const uint8_t*>(t), std::strlen(t)};
        };
        auto measure = [&](const char* text, float scale, float& w, float& h) {
            w = 0.0f;
            h = 0.0f;
            s->measure(s->ctx, view(text), scale, &w, &h);
        };

        const float u = H / 1080.0f;
        const float label_scale = 1.9f;
        const float key_scale = 1.55f;
        float label_w = 0.0f, label_h = 0.0f, y_w = 0.0f, y_h = 0.0f, tab_w = 0.0f, tab_h = 0.0f;
        measure("Handsfree", label_scale, label_w, label_h);
        measure("Y", key_scale, y_w, y_h);
        measure("Tab", key_scale, tab_w, tab_h);
        if (!(label_w > 0.0f && label_h > 0.0f && y_w > 0.0f && y_h > 0.0f && tab_w > 0.0f &&
              tab_h > 0.0f))
            return;

        const float key_h = std::max(32.0f * u, std::max(y_h, tab_h) + 12.0f * u);
        const float key_y_w = std::max(key_h, y_w + 14.0f * u);
        const float key_tab_w = std::max(key_h * 1.15f, tab_w + 14.0f * u);
        const float gap_keys = 5.0f * u;
        const float gap_label = 10.0f * u;
        const float pad_x = 14.0f * u;
        const float pad_y = 7.0f * u;
        const float row_h = std::max(key_h, label_h);
        const float pill_h = row_h + pad_y * 2.0f;
        const float pill_w =
            pad_x * 2.0f + key_y_w + gap_keys + key_tab_w + gap_label + label_w;
        // Same bottom-right anchor as the game's call banner (measured from a 1080p screenshot):
        // right margin ~44 px, banner top ~152 px above the bottom edge; sit 10 px above it.
        float x = W - 44.0f * u - pill_w;
        float y = H - 152.0f * u - 10.0f * u - pill_h;
        if (x < 8.0f) x = 8.0f;
        if (y < 8.0f) y = 8.0f;
        const float cy = y + pill_h * 0.5f;
        const float radius = std::min(10.0f * u, pill_h * 0.5f);

        s->rect(s->ctx, x, y, pill_w, pill_h, 0.02f, 0.02f, 0.025f, 0.72f, radius);
        s->outline(s->ctx, x, y, pill_w, pill_h, 1.0f, 1.0f, 1.0f, 0.14f, radius,
                   std::max(1.0f, 1.1f * u));
        auto keycap = [&](float kx, float w, const char* text, float th, float scale) {
            const float ky = cy - key_h * 0.5f;
            s->rect(s->ctx, kx, ky, w, key_h, 0.0f, 0.0f, 0.0f, 0.42f, 5.0f * u);
            s->outline(s->ctx, kx, ky, w, key_h, 0.93f, 0.93f, 0.93f, 0.88f, 5.0f * u,
                       std::max(1.0f, 1.5f * u));
            s->text(s->ctx, kx + w * 0.5f, cy - th * 0.5f, view(text), scale, 0.97f, 0.97f,
                    0.97f, 0.98f, 1);
        };
        float kx = x + pad_x;
        keycap(kx, key_y_w, "Y", y_h, key_scale);
        kx += key_y_w + gap_keys;
        keycap(kx, key_tab_w, "Tab", tab_h, key_scale);
        kx += key_tab_w + gap_label;
        s->text(s->ctx, kx, cy - label_h * 0.5f, view("Handsfree"), label_scale, 0.97f, 0.97f,
                0.97f, 0.98f, 0);
    } catch (...) {
        // Never let an overlay draw problem affect the game.
    }
}

void cb_tick(uintptr_t user, uint32_t /*frame*/, double /*dt*/, bool /*player_ready*/) {
    Mod* m = reinterpret_cast<Mod*>(user);
    if (!m || !m->host) return;
    try {
        if (m->typing_wanted.load(std::memory_order_acquire)) drain_typed_into_ui(*m);
        update_prompt_guard(*m);
        // Cache whether the phone is up: HOME/FREE flag set or an app/window is open; the phone is
        // away (put away) when flags == 0 and open == 0.
        bool up = m->phone_up.load(std::memory_order_acquire);
        if (m->host->phone.state) {
            pengvin_phone_state_t st{};
            st.size = sizeof(st);
            if (m->host->phone.state(m->host->phone.ctx, &st)) {
                up = (st.flags & (PENGVIN_PHONE_STATE_HOME | PENGVIN_PHONE_STATE_FREE)) != 0 ||
                     st.open != 0;
                m->phone_up.store(up, std::memory_order_release);
            }
        }
        // AC26: show the Y/Tab Handsfree prompt only while a title call can go handsfree and the
        // phone is away (same context as the game's own bottom-right call banner + Esc prompt).
        bool prompt = false;
        if (!m->stopping.load(std::memory_order_acquire) && !up) {
            std::lock_guard<std::mutex> lk(m->call_mu);
            prompt = m->game_call_id != 0 && (m->game_call_answered || !m->game_call_incoming);
        }
        m->handsfree_prompt_visible.store(prompt, std::memory_order_release);
        game_notify_tick(up);
    } catch (...) {
        safe_log(m, PENGVIN_LOG_ERROR, "tick failed");
    }
}

bool cb_on_key(uintptr_t user, uint8_t vk, bool down, uint16_t repeats, uint8_t modifiers) {
    Mod* m = reinterpret_cast<Mod*>(user);
    if (!m) return false;
    try {
        if (m->stopping.load(std::memory_order_acquire)) return false;
        // AC26: while a call answered on the title's native call screen is active, Tab (the
        // keyboard equivalent of controller Y) switches it to handsfree without ending Discord.
        if (down && repeats == 0 && vk == PENGVIN_VK_TAB &&
            !m->typing_wanted.load(std::memory_order_acquire) && can_activate_handsfree(*m)) {
            if (activate_handsfree(*m)) {
                m->keys_ours.insert(vk);
                return true;
            }
        }
        // Interactive message notification: while the phone is away and a Vicord message
        // notification is live, Up consumes the press and opens Vicord at that conversation.
        if (down && repeats == 0 && vk == PENGVIN_VK_UP &&
            !m->phone_up.load(std::memory_order_acquire)) {
            bool has_message = false;
            try {
                has_message = game_notify_has_message();
            } catch (...) {
                has_message = false;
            }
            if (has_message) {
                m->keys_ours.insert(vk);
                std::string channel;
                bool took = false;
                try {
                    took = game_notify_take_message(channel);
                } catch (...) {
                    took = false;
                }
                if (took && !channel.empty()) m->queue_pending_open(channel);
                return true;
            }
        }
        if (!down) {
            auto it = m->keys_ours.find(vk);
            if (it != m->keys_ours.end()) {
                m->keys_ours.erase(it);
                return true;
            }
            return false;
        }
        const bool typing = m->typing_wanted.load(std::memory_order_acquire);
        bool was_ours = m->keys_ours.count(vk) != 0;
        if (was_ours && !typing) {
            // A key captured while typing stays ours until it is released.
            return true;
        }
        if (!typing) return false;

        // What was typed up to this key comes before what the key does.
        drain_typed_into_ui(*m);
        if (repeats == 0) {
            m->keys_ours.insert(vk);
            was_ours = true;
        }
        const bool edit_key =
            vk == PENGVIN_VK_BACK || vk == PENGVIN_VK_TAB || vk == PENGVIN_VK_RETURN ||
            vk == PENGVIN_VK_ESCAPE || vk == PENGVIN_VK_DELETE || vk == PENGVIN_VK_LEFT ||
            vk == PENGVIN_VK_UP || vk == PENGVIN_VK_RIGHT || vk == PENGVIN_VK_DOWN;
        const bool repeats_ok =
            repeats == 0 ||
            (was_ours && (vk == PENGVIN_VK_BACK || vk == PENGVIN_VK_LEFT ||
                          vk == PENGVIN_VK_RIGHT || vk == PENGVIN_VK_UP ||
                          vk == PENGVIN_VK_DOWN));
        if (edit_key && repeats_ok) {
            std::lock_guard<std::mutex> lk(m->mu);
            if (m->ui_ready && m->app_open) {
                (void)m->ui.on_edit_key(vk, repeats, modifiers, now_ms());
                m->ui.mark_dirty();
                m->dirty = true;
            }
            refresh_typing_desired_locked(*m);
        }
        return true;
    } catch (...) {
        safe_log(m, PENGVIN_LOG_ERROR, "on_key failed");
        // While typing keep consuming the key so it cannot leak into the game.
        return m->typing_wanted.load(std::memory_order_acquire);
    }
}

// Title's native call news, on the title script thread. Must return at once; commands go through
// the bridge's non-blocking outbox.
void cb_call_news(uintptr_t user, uint32_t id, uint32_t news) {
    Mod* m = reinterpret_cast<Mod*>(user);
    if (!m) return;
    try {
        if (m->stopping.load(std::memory_order_acquire)) return;
        if (news == PENGVIN_CALL_RINGS) return;  // ringing started; nothing to do
        bool ours = false;
        {
            std::lock_guard<std::mutex> lk(m->call_mu);
            ours = (id != 0 && m->game_call_id == id);
        }
        if (!ours) return;

        if (news == PENGVIN_CALL_ANSWERED) {
            bool incoming = false;
            {
                std::lock_guard<std::mutex> lk(m->call_mu);
                if (m->game_call_id != id) return;
                m->game_call_answered = true;
                incoming = m->game_call_incoming;
            }
            if (incoming) {
                m->bridge.send_json("{\"t\":\"call_answer\"}");
                log_info(m, "title call answered; answering Discord call");
            } else {
                // Outgoing/voice-channel title call dialled and auto-answered: the helper's
                // Discord call is already running (ringing or connected); nothing to answer.
                log_info(m, "title dialling call auto-answered; keeping Discord call");
            }
            return;
        }

        const char* command = nullptr;
        bool incoming = false;
        {
            std::lock_guard<std::mutex> lk(m->call_mu);
            if (m->game_call_id != id) return;
            incoming = m->game_call_incoming;
        }
        if (news == PENGVIN_CALL_DECLINED || news == PENGVIN_CALL_MISSED) {
            command = incoming ? "{\"t\":\"call_decline\"}" : "{\"t\":\"call_hangup\"}";
        } else if (news == PENGVIN_CALL_HUNG_UP) {
            command = "{\"t\":\"call_hangup\"}";
        } else if (news == PENGVIN_CALL_OVER || news == PENGVIN_CALL_REFUSED) {
            command = nullptr;  // our own calls.end / title refused: just clear
        } else {
            return;
        }

        {
            std::lock_guard<std::mutex> lk(m->call_mu);
            if (m->game_call_id != id) return;
            take_game_call_locked(*m);
        }
        if (command != nullptr) m->bridge.send_json(command);
    } catch (...) {
        safe_log(m, PENGVIN_LOG_ERROR, "call news failed");
    }
}

// Gamepad input callback (input thread): consume D-pad Up while the phone is away and a Vicord
// message notification is live, opening that conversation and dismissing the notification.
uint32_t cb_gamepad(uintptr_t user, uint32_t slot, bool connected, pengvin_pad_t* pad) {
    Mod* m = reinterpret_cast<Mod*>(user);
    if (!m) return 0;
    try {
        if (slot >= 32) return 0;
        const uint32_t bit = 1u << slot;
        // AC26: controller Y while a title game call is answered switches to handsfree.
        {
            const bool cur_y =
                connected && pad != nullptr && (pad->buttons & PENGVIN_PAD_Y) != 0;
            const uint32_t old_y =
                cur_y ? m->pad_y_prev.fetch_or(bit, std::memory_order_acq_rel)
                      : m->pad_y_prev.fetch_and(~bit, std::memory_order_acq_rel);
            const bool y_pressed = cur_y && (old_y & bit) == 0;
            if (y_pressed && !m->stopping.load(std::memory_order_acquire) &&
                can_activate_handsfree(*m)) {
                if (activate_handsfree(*m)) return PENGVIN_PAD_Y;
            }
        }
        const bool cur_up =
            connected && pad != nullptr && (pad->buttons & PENGVIN_PAD_DPAD_UP) != 0;
        const uint32_t old = cur_up ? m->pad_prev.fetch_or(bit, std::memory_order_acq_rel)
                                    : m->pad_prev.fetch_and(~bit, std::memory_order_acq_rel);
        const bool newly_pressed = cur_up && (old & bit) == 0;
        if (!newly_pressed) return 0;
        if (m->stopping.load(std::memory_order_acquire)) return 0;
        if (m->phone_up.load(std::memory_order_acquire)) return 0;  // phone up: normal input
        bool has_message = false;
        try {
            has_message = game_notify_has_message();
        } catch (...) {
            has_message = false;
        }
        if (!has_message) return 0;
        std::string channel;
        bool took = false;
        try {
            took = game_notify_take_message(channel);
        } catch (...) {
            took = false;
        }
        if (took && !channel.empty()) m->queue_pending_open(channel);
        return PENGVIN_PAD_DPAD_UP;
    } catch (...) {
        safe_log(m, PENGVIN_LOG_ERROR, "on_gamepad failed");
        return 0;
    }
}

void cb_shutdown(uintptr_t user) {
    Mod* m = reinterpret_cast<Mod*>(user);
    if (!m) return;
    try {
        m->stopping.store(true, std::memory_order_release);
        m->handsfree_prompt_visible.store(false, std::memory_order_release);
        if (m->worker.joinable()) m->worker.join();
        // End any active title game call (the other side also sees the Discord call end via the
        // helper pipe closing).
        uint32_t end_id = 0;
        {
            std::lock_guard<std::mutex> lk(m->call_mu);
            end_id = take_game_call_locked(*m);
        }
        if (end_id != 0 && m->host && m->host->calls.end) {
            try {
                m->host->calls.end(m->host->calls.ctx, end_id);
            } catch (...) {
            }
        }
        try {
            game_notify_shutdown();
        } catch (...) {
            safe_log(m, PENGVIN_LOG_WARN, "game notification shutdown failed");
        }
        if (m->host) {
            restore_title_prompts(*m);
            if (m->host->input.focus && m->typing_held) {
                m->host->input.focus(m->host->input.ctx, false);
                m->typing_held = false;
            }
            if (m->host->input_ext.set_want_text && m->want_text_sent) {
                m->host->input_ext.set_want_text(m->host->input_ext.ctx, false);
                m->want_text_sent = false;
            }
        }
        m->audio.shutdown();
        m->bridge.shutdown();
        log_info(m, "stopped");
    } catch (...) {
        safe_log(m, PENGVIN_LOG_ERROR, "shutdown cleanup failed");
        try {
            if (m->worker.joinable()) m->worker.join();
        } catch (...) {
        }
    }
    try {
        delete m;
    } catch (...) {
    }
}

}  // namespace

extern "C" PENGVIN_MOD_EXPORT bool pengvin_mod_entry(const pengvin_host_api_t* host,
                                                      pengvin_mod_callbacks_t* callbacks) {
    if (!host || !callbacks) return false;
    if (host->abi_version != PENGVIN_MOD_ABI_VERSION) return false;
    // We use the phone (ABI v1.7) tables and the native calls interface (ABI v1.9).
    if (host->size < offsetof(pengvin_host_api_t, calls) + sizeof(pengvin_calls_api_t)) {
        return false;
    }
    if (callbacks->size < sizeof(pengvin_mod_callbacks_t)) return false;

    Mod* m = nullptr;
    try {
        m = new Mod();
        m->host = host;
        m->callbacks = callbacks;
        m->mod_dir = from_utf8(host->mod_dir);
        m->data_dir = from_utf8(host->data_dir);
        m->helper_data_dir = m->data_dir.empty() ? m->mod_dir : m->data_dir;

        std::string ui_err;
        m->ui_ready = m->ui.init(m->mod_dir, ui_err);
        if (!m->ui_ready) log_error(m, "cannot initialize UI: " + ui_err);
        m->ui.set_send([m](const std::string& json) { m->on_ui_send(json); });

        // Round Vicord tile on the phone home screen, added during entry.
        std::vector<uint8_t> icon = vicord::make_app_icon(256);
        pengvin_phone_app_t app{};
        app.size = sizeof(app);
        app.flags = 0;
        app.key = PENGVIN_UTF8_LIT("vicord");
        app.name = PENGVIN_UTF8_LIT("Vicord");
        app.icon = icon.empty() ? nullptr : icon.data();
        app.icon_width = 256;
        app.icon_height = 256;
        app.title_icon = 0;
        app.title_app = 0;
        app.reserved = 0;
        app.on_chosen = nullptr;
        app.on_opened = &cb_phone_opened;
        app.on_press = &cb_phone_press;
        app.on_wheel = nullptr;
        app.on_closed = &cb_phone_closed;
        app.on_rotated = nullptr;
        app.user = reinterpret_cast<uintptr_t>(m);
        if (host->phone.add) {
            m->app_id = host->phone.add(host->phone.ctx, &app);
        }
        if (m->app_id == 0) {
            log_error(m, "the phone refused the Vicord tile");
            delete m;
            return false;
        }

        // Native bottom-right phone notification feed: the CText::Get detour, feed symbols and
        // provider are prepared lazily on the first tick. Falls back to host->toast when any of
        // them is unavailable.
        try {
            if (game_notify_init(host)) {
                log_info(m,
                         "native game notifications: armed (CText::Get detour on first tick)");
            } else {
                log_info(m, "native game notifications: using overlay toast fallback");
            }
        } catch (...) {
            log_warn(m, "native game notifications: setup failed; using overlay toast fallback");
        }

        m->bridge.init(host, m->mod_dir, m->helper_data_dir);
        vicord::BridgeCallbacks cbs;
        cbs.on_event = [m](const vicord::JsonValue& ev) { m->handle_event(ev); };
        cbs.on_pcm = [m](const float* samples, size_t count) {
            try {
                m->audio.push_pcm(samples, count);
            } catch (...) {
                safe_log(m, PENGVIN_LOG_ERROR, "audio push failed");
            }
        };
        cbs.on_image = [m](uint32_t id, uint16_t w, uint16_t h, std::vector<uint8_t>&& rgba) {
            // Keep a bounded copy for calls.start caller pictures/chat photos; register only small
            // avatar images with the native notification feed so large chat photos never evict
            // notification avatars from game_notify's image store.
            try {
                m->store_image(id, w, h, rgba);
            } catch (...) {
                safe_log(m, PENGVIN_LOG_WARN, "image cache failed");
            }
            if (w <= kMaxNotifyImageDim && h <= kMaxNotifyImageDim &&
                rgba.size() <= kMaxNotifyImageBytes) {
                try {
                    game_notify_set_image(id, w, h, rgba);
                } catch (...) {
                    safe_log(m, PENGVIN_LOG_WARN, "game notification image failed");
                }
            }
            try {
                std::lock_guard<std::mutex> lk(m->mu);
                if (m->ui_ready) {
                    m->ui.apply_image(id, w, h, rgba);
                    m->ui.mark_dirty();
                }
                m->dirty = true;
            } catch (...) {
                safe_log(m, PENGVIN_LOG_ERROR, "image apply failed");
            }
        };
        cbs.on_animation = [m](uint32_t id, uint16_t w, uint16_t h, std::vector<uint16_t>&& durations,
                               std::vector<uint8_t>&& rgba) {
            try {
                std::lock_guard<std::mutex> lk(m->mu);
                if (m->ui_ready) {
                    m->ui.apply_animation(id, w, h, durations, rgba);
                    m->ui.mark_dirty();
                }
                m->dirty = true;
            } catch (...) {
                safe_log(m, PENGVIN_LOG_ERROR, "animation apply failed");
            }
        };
        cbs.on_down = [m](const std::string& reason) { m->handle_helper_down(reason); };
        m->bridge.set_callbacks(std::move(cbs));
        m->audio.init(host);

        callbacks->user = reinterpret_cast<uintptr_t>(m);
        callbacks->tick = &cb_tick;
        callbacks->overlay = &cb_overlay;
        callbacks->on_key = &cb_on_key;
        callbacks->on_gamepad = &cb_gamepad;
        callbacks->shutdown = &cb_shutdown;

        m->worker = std::thread(&Mod::worker_main, m);

        // Settings buttons in Pause -> Settings -> PengVIn -> Mods -> Vicord (only after the phone
        // accepted the tile).
        if (host->config.register_button) {
            m->cfg_reconnect = host->config.register_button(
                host->config.ctx, PENGVIN_UTF8_LIT("reconnect"), PENGVIN_UTF8_LIT("Reconnect"),
                PENGVIN_UTF8_LIT("Reconnect Vicord to Discord"), &cb_config_button,
                reinterpret_cast<uintptr_t>(m));
            m->cfg_sign_out = host->config.register_button(
                host->config.ctx, PENGVIN_UTF8_LIT("sign_out"), PENGVIN_UTF8_LIT("Sign out"),
                PENGVIN_UTF8_LIT("Sign out of Discord and clear the saved login"),
                &cb_config_button, reinterpret_cast<uintptr_t>(m));
            m->cfg_login = host->config.register_button(
                host->config.ctx, PENGVIN_UTF8_LIT("login_open"),
                PENGVIN_UTF8_LIT("Sign in again"),
                PENGVIN_UTF8_LIT("Open the Discord sign-in window on the PC"), &cb_config_button,
                reinterpret_cast<uintptr_t>(m));
        }

        log_info(m, "loaded; tile id " + std::to_string(m->app_id));
        return true;
    } catch (...) {
        if (m) {
            m->stopping.store(true, std::memory_order_release);
            try {
                if (m->worker.joinable()) m->worker.join();
            } catch (...) {
            }
            try {
                if (m->app_id != 0 && host->phone.remove) {
                    host->phone.remove(host->phone.ctx, m->app_id);
                }
            } catch (...) {
            }
            try {
                uint32_t end_id = 0;
                {
                    std::lock_guard<std::mutex> lk(m->call_mu);
                    end_id = take_game_call_locked(*m);
                }
                if (end_id != 0 && host->calls.end) {
                    host->calls.end(host->calls.ctx, end_id);
                }
            } catch (...) {
            }
            try {
                game_notify_shutdown();
            } catch (...) {
            }
            try {
                delete m;
            } catch (...) {
            }
        }
        return false;
    }
}
