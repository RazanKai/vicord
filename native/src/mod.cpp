// Vicord: a native PengVIn phone app that puts Discord (text + background voice) on the in-game
// phone. The phone UI, input and rendering live in this native mod; all Discord networking and
// voice work runs in a bundled `vicord-helper` child process started through PengVIn's
// network-enabled program runner. The two talk over framed pipes (specs/vicord/protocol.md).
//
// Deliberately NOT used: host->calls, host->line, input_ext.inject_key, phone.close/open,
// host->saves, Contacts/Messages. Calls live entirely in the helper and play through game audio,
// so closing Vicord or putting the phone away never interrupts a call or triggers the game's call
// screen.

#include "pengvin_mod.h"

#ifndef PENGVIN_MOD_EXPORT
#define PENGVIN_MOD_EXPORT __attribute__((visibility("default")))
#endif

#include "audio_out.hpp"
#include "bridge.hpp"
#include "game_notify.hpp"
#include "json.hpp"
#include "prompt_guard.hpp"
#include "render.hpp"
#include "ui.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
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

int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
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

    void worker_main();
    void handle_event(const vicord::JsonValue& ev);
    void handle_helper_down(const std::string& reason);
    void on_ui_send(const std::string& json);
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
        bool close_audio = false;

        if (is_notify) {
            notify_kind = ev.str("kind");
            toast_text = compose_notify_text(ev);
            const long long dur = ev.integer("duration_ms", 4000);
            toast_ms = dur > 0 ? static_cast<uint32_t>(std::min<long long>(dur, 30000)) : 4000;
            toast = !toast_text.empty();
            chime = true;
            // Only DMs and @mentions make the tile unread dot. Calls (call_dm/call_group) show a
            // toast + chime but must not latch the dot: the helper's unread.total never changes
            // for calls, so the dot would stay stuck until sign-out.
            if (notify_kind == "dm" || notify_kind == "mention") {
                unread = true;
                force_mark = true;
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
            if (ev.str("state") == "idle") close_audio = true;
        }

        {
            std::lock_guard<std::mutex> lk(mu);
            if (ui_ready) {
                ui.apply_event(ev);
                ui.mark_dirty();
            }
            dirty = true;
        }

        bool native_queued = false;
        if (is_notify && toast) {
            try {
                int native_kind = 0;
                std::string native_header;
                std::string native_body;
                if (compose_native_notify(notify_kind, ev, native_kind, native_header,
                                          native_body)) {
                    native_queued = game_notify_push(native_kind, native_header, native_body,
                                                     toast_ms);
                }
            } catch (...) {
                native_queued = false;
            }
        }
        if (toast && !native_queued && host && host->toast) {
            host->toast(host->ctx, utf8_view(toast_text), toast_ms);
        }
        if (chime) audio.play_notify_chime();
        if (close_audio) audio.close_stream();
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
        audio.close_stream();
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
                    const bool need_render =
                        dirty || ui.dirty() || (now - last_render_ms >= kPeriodicRenderMs);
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

void cb_tick(uintptr_t user, uint32_t /*frame*/, double /*dt*/, bool /*player_ready*/) {
    Mod* m = reinterpret_cast<Mod*>(user);
    if (!m || !m->host) return;
    try {
        if (m->typing_wanted.load(std::memory_order_acquire)) drain_typed_into_ui(*m);
        update_prompt_guard(*m);
        game_notify_tick();
    } catch (...) {
        safe_log(m, PENGVIN_LOG_ERROR, "tick failed");
    }
}

bool cb_on_key(uintptr_t user, uint8_t vk, bool down, uint16_t repeats, uint8_t modifiers) {
    Mod* m = reinterpret_cast<Mod*>(user);
    if (!m) return false;
    try {
        if (m->stopping.load(std::memory_order_acquire)) return false;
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

void cb_shutdown(uintptr_t user) {
    Mod* m = reinterpret_cast<Mod*>(user);
    if (!m) return;
    try {
        m->stopping.store(true, std::memory_order_release);
        if (m->worker.joinable()) m->worker.join();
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
    // Everything we use is covered by the ABI v1.7 phone table.
    if (host->size < offsetof(pengvin_host_api_t, phone) + sizeof(pengvin_phone_api_t)) {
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
        cbs.on_down = [m](const std::string& reason) { m->handle_helper_down(reason); };
        m->bridge.set_callbacks(std::move(cbs));
        m->audio.init(host);

        callbacks->user = reinterpret_cast<uintptr_t>(m);
        callbacks->tick = &cb_tick;
        callbacks->on_key = &cb_on_key;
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
