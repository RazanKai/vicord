// Fake PengVIn host smoke test for libvicord.so.
//
// Loads the real native mod with a minimal fake PengVIn host table (phone, config, toast, audio
// clips + streams, input/typing, programs.run with a small relay that records the mod's bridge
// commands and can inject demo helper commands), launches the real `vicord-helper --demo`
// through programs.run honoring PENGVIN_PROGRAM_NETWORK, and drives the UI like a player:
//
//   AC1/AC3  tile "vicord"/"Vicord" with a valid 256x256 icon, Reconnect / Sign out / Sign in again
//            buttons, opening paints a non-blank Discord-mobile UI with blurple accents, prompt
//            guard hides/restores the title's phone-home prompts
//   AC3/AC4  open the demo DM, type with the real keyboard, send -> helper receives `send`; open
//            marks read; unread -> phone.mark(MARK) and cleared on open; notify -> exactly one
//            toast with the expected text + chime clip slot 7 + ~4 s duration
//   AC5/AC7  outgoing call from the DM -> call_start; stream_open/stream_write receive PCM; mute
//            sends `mute`; hang-up sends `call_hangup` and closes the stream; OUTGOING calls never
//            use the title calls API. Incoming 1-to-1/group calls start the title's own incoming
//            call via host->calls.start (name + caller/group picture + on_news) and suppress the
//            toast/chime; title on_news ANSWERED/DECLINED/HUNG_UP send call_answer/call_decline/
//            call_hangup; with calls.start refused the "Alex is calling you" fallback toast +
//            chime is shown; helper call idle / in-app answer take back an active game call via
//            calls.end; server voice join raises NO toast/chime and no game call
//   AC3/AC4  DM/mention notifies still show toast + chime in the fake host (no real game image,
//            so the native notification feed gracefully reports unavailable and the mod falls
//            back to host->toast; the feed itself is covered by game_notify_tests)
//   AC9/11   forbidden APIs stay at zero (line.state, inject_key, phone.close, saves.*); phone.open
//            is implemented but not called without a live native message notification; calls API
//            use is limited to syncing incoming calls; shutdown joins the worker, restores
//            prompts, clears input focus/want_text, closes stream/chime, ends an active game
//            call, helper exits 0 within 2 s, tile removed; reload works
//   AC10     helper idle RSS printed from /proc/<pid>/status while the phone is closed

#include "json.hpp"
#include "pengvin_mod.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <poll.h>
#include <set>
#include <signal.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

static int g_checks = 0;
static int g_failed = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
            ++g_failed;                                                                  \
        }                                                                                \
    } while (0)

static int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

static int64_t now_ns() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

static bool wait_until(const std::function<bool()>& pred, int timeout_ms) {
    int64_t end = now_ms() + timeout_ms;
    while (now_ms() < end) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
}

static void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// Fake title UiPromptBar used to verify Vicord hides the leftover title phone-home prompts while
// open and restores them after closing (same layout as Pingu's verified guard).
constexpr uintptr_t kFakeTitleBase = 0x100000000ull;
constexpr uintptr_t kFakePromptManager = 0x200000000ull;
constexpr uintptr_t kFakePromptData = 0x200010000ull;
constexpr uintptr_t kFakePromptEntrySize = 0x2f8ull;
constexpr uintptr_t kFakePromptKeyOffset = 0x2e0ull;
constexpr uint32_t kFakePromptKeys[3] = {0x308588e6u, 0xfbd7b3e6u, 0x43dbf61fu};
constexpr const char* kFakePromptLabels[3] = {"Exit", "Reminders", "Select"};

static const char* kNotifyDmTitle = "Alex is calling you";
static const char* kNotifyGroupTitle = "Alex started a group call · Alex, Sam, Jo +1";

struct FakeHost {
    std::mutex mu;
    std::string pkg_dir, data_dir;
    std::string logs;
    std::vector<std::pair<std::string, uint32_t>> toasts;  // text, duration_ms
    std::map<uintptr_t, uint8_t> memory;

    void memory_put(uintptr_t addr, const void* data, size_t len) {
        const auto* bytes = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < len; ++i) memory[addr + i] = bytes[i];
    }

    void setup_fake_prompts() {
        std::lock_guard<std::mutex> lk(mu);
        uint64_t manager = kFakePromptManager;
        memory_put(kFakeTitleBase + 0x78AEEE0u, &manager, sizeof(manager));
        uint32_t count = 3;
        memory_put(kFakePromptManager + 0x64u, &count, sizeof(count));
        uint64_t data = kFakePromptData;
        memory_put(kFakePromptManager + 0x68u, &data, sizeof(data));
        for (int i = 0; i < 3; ++i) {
            const uintptr_t e = kFakePromptData + static_cast<uintptr_t>(i) * kFakePromptEntrySize;
            for (size_t j = 0; j < 16; ++j) memory[e + j] = 0;
            for (size_t j = 0; kFakePromptLabels[i][j] != 0 && j < 15; ++j)
                memory[e + j] = static_cast<uint8_t>(kFakePromptLabels[i][j]);
            uint32_t key = kFakePromptKeys[i];
            memory_put(e + kFakePromptKeyOffset, &key, sizeof(key));
        }
        // Title symbols used by game_prompt.cpp (prompt lookup/plain setter + HUD lock/unlock).
        auto put_pattern = [&](uintptr_t addr, std::initializer_list<uint8_t> bytes) {
            for (size_t i = 0; i < bytes.size(); ++i) {
                const uint8_t b = *(bytes.begin() + i);
                memory[addr + i] = b;
            }
        };
        put_pattern(kFakeTitleBase + 0x29E8D30u, {0x56, 0x48, 0x83, 0xEC, 0x20, 0xE8});
        put_pattern(kFakeTitleBase + 0x508D30u,
                    {0x48, 0x85, 0xC9, 0x74, 0x12, 0x4D, 0x85, 0xC0, 0x75, 0x05, 0xE9});
        put_pattern(kFakeTitleBase + 0x4B40u,
                    {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC,
                     0x28, 0x8B, 0x69, 0x1C});
        put_pattern(kFakeTitleBase + 0x4D9DAB0u,
                    {0x48, 0x8B, 0x01, 0xFF, 0x49, 0x10, 0x75, 0x2A, 0x49, 0xB8, 0x00,
                     0x00, 0x00, 0x00, 0xFF, 0xFF});
        for (int i = 0; i < 16; ++i) memory[kFakeTitleBase + 0xAAD44E0u + i] = 0;
    }

    uint32_t prompt_count_locked() const {
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            auto it = memory.find(kFakePromptManager + 0x64u + static_cast<uintptr_t>(i));
            if (it == memory.end()) return 0xFFFFFFFFu;
            v |= static_cast<uint32_t>(it->second) << (8 * i);
        }
        return v;
    }

    uint32_t prompt_count() {
        std::lock_guard<std::mutex> lk(mu);
        return prompt_count_locked();
    }

    void set_prompt_count(uint32_t count) {
        std::lock_guard<std::mutex> lk(mu);
        memory_put(kFakePromptManager + 0x64u, &count, sizeof(count));
    }

    struct Button {
        std::string key, label, description;
        pengvin_config_button_fn cb = nullptr;
        uintptr_t user = 0;
        uint32_t id = 0;
    };
    std::map<uint32_t, Button> buttons;
    uint32_t next_cfg = 1;

    pengvin_phone_app_t app{};
    bool phone_added = false;
    uint32_t app_id = 0;
    std::vector<uint8_t> app_icon;
    uint32_t phone_flags = 0;
    uint32_t phone_open_app = 0;
    bool phone_app_open = false;
    int phone_open_calls = 0;  // notification activation only (host->phone.open)
    int phone_close_calls = 0; // forbidden
    int phone_state_calls = 0;
    bool phone_open_refused = false;
    std::vector<uint32_t> phone_open_ids;
    int phone_remove_calls = 0;
    uint32_t removed_app_id = 0;
    std::vector<uint8_t> screen;
    int paint_count = 0;

    uint32_t last_mark_flags = 0;
    bool mark_seen = false;
    int mark_count = 0;
    std::vector<uint32_t> mark_history;

    int programs_runs = 0;
    uint32_t last_program_flags = 0;
    std::string last_program_argv0;
    std::vector<std::string> last_program_argv;
    pid_t helper_pid = -1;

    // Relay between the mod's socketpair write end and the helper's stdin. Records all JSON
    // commands the mod sends and lets the test inject extra demo frames.
    int helper_in_fd = -1;
    std::mutex helper_in_mu;
    std::thread relay_thread;
    std::string relay_parse;
    std::vector<std::string> mod_commands;

    // Title incoming-call API (host->calls, ABI v1.9): incoming DM/group calls ring on the
    // title's own call UI and stay synced with the helper. Outgoing calls never touch it.
    struct GameCall {
        uint32_t id = 0;
        uint32_t flags = 0;
        std::string name;
        uint32_t picture_width = 0;
        uint32_t picture_height = 0;
        std::vector<uint8_t> picture;
        void (*on_news)(uintptr_t, uint32_t, uint32_t) = nullptr;
        uintptr_t user = 0;
        bool ended = false;
    };
    std::vector<GameCall> game_calls;
    std::vector<uint32_t> game_call_ends;
    uint32_t next_call_id = 1;
    int calls_start_calls = 0;
    int calls_end_calls = 0;
    bool calls_start_refused = false;
    bool calls_end_fires_over = true;

    // Allowed-but-unused APIs / stubs.
    int line_state_calls = 0;  // forbidden
    int inject_key_calls = 0;  // forbidden
    int saves_calls = 0;       // forbidden
    int gamepad_calls = 0;
    int memory_call_win64_calls = 0;
    int detour_install_calls = 0;
    int natives_invoke_calls = 0;
    int natives_script_thread_calls = 0;
    std::vector<uint64_t> native_hashes;
    struct NativeCall {
        uint64_t hash = 0;
        std::vector<uint64_t> args;
    };
    std::vector<NativeCall> native_calls;
    uint32_t next_prompt_handle = 0x7700;
    uint32_t active_prompt_handle = 0;
    int prompt_begin_calls = 0;
    int prompt_delete_calls = 0;
    int prompt_valid_calls = 0;
    int prompt_lookup_calls = 0;
    int prompt_set_text_calls = 0;
    int prompt_lock_calls = 0;
    int prompt_unlock_calls = 0;
    uint32_t last_prompt_control_action = 0;
    std::vector<std::string> prompt_texts;

    // Notification chime / clips.
    struct AudioPlay {
        uint32_t slot = 0;
        uint32_t rate = 0;
        uint16_t channels = 0;
        size_t count = 0;
        float gain = 0.0f;
    };
    std::vector<AudioPlay> audio_plays;
    std::vector<uint32_t> audio_stops;
    bool playing[8] = {};

    // Voice streams.
    struct Stream {
        uint32_t handle = 0;
        uint32_t rate = 48000;
        uint16_t channels = 1;
        float volume = 1.0f;
        bool paused = false;
        bool open = true;
        size_t queued = 0;
        size_t total_written = 0;
        int write_calls = 0;
        int64_t last_ns = 0;
    };
    std::map<uint32_t, Stream> streams;
    uint32_t next_stream = 1;
    int stream_open_calls = 0;
    int stream_close_calls = 0;
    int stream_pause_calls = 0;
    int stream_volume_calls = 0;
    int stream_flush_calls = 0;
    size_t stream_total_written = 0;
    bool stream_paused_last = false;

    bool want_text = false;
    bool focus = false;
    int set_want_text_calls = 0;
    int focus_calls = 0;
    std::deque<uint32_t> typed;



    pid_t helper_pid_value() {
        std::lock_guard<std::mutex> lk(mu);
        return helper_pid;
    }

    std::string logs_copy() {
        std::lock_guard<std::mutex> lk(mu);
        return logs;
    }

    std::vector<std::pair<std::string, uint32_t>> toasts_copy() {
        std::lock_guard<std::mutex> lk(mu);
        return toasts;
    }

    void clear_toasts() {
        std::lock_guard<std::mutex> lk(mu);
        toasts.clear();
    }

    std::vector<std::string> commands() {
        std::lock_guard<std::mutex> lk(mu);
        return mod_commands;
    }

    size_t game_call_count() {
        std::lock_guard<std::mutex> lk(mu);
        return game_calls.size();
    }

    bool last_game_call(GameCall& out) {
        std::lock_guard<std::mutex> lk(mu);
        if (game_calls.empty()) return false;
        out = game_calls.back();
        return true;
    }

    std::vector<uint32_t> game_call_end_ids() {
        std::lock_guard<std::mutex> lk(mu);
        return game_call_ends;
    }

    // Fire the title's on_news callback for one of this mod's game calls (as the title does on
    // its script thread). Direct call is safe: the mod callback only takes call_mu and queues
    // outbox JSON.
    bool fire_call_news(uint32_t id, uint32_t news) {
        void (*cb)(uintptr_t, uint32_t, uint32_t) = nullptr;
        uintptr_t user = 0;
        {
            std::lock_guard<std::mutex> lk(mu);
            for (const auto& c : game_calls) {
                if (c.id == id) {
                    cb = c.on_news;
                    user = c.user;
                }
            }
        }
        if (!cb) return false;
        cb(user, id, news);
        return true;
    }

    // Inject a raw framed demo command into the helper's stdin (as if the mod sent it).
    bool inject_frame(uint8_t kind, const void* data, size_t len) {
        std::string frame;
        frame.push_back(static_cast<char>(len & 0xFFu));
        frame.push_back(static_cast<char>((len >> 8) & 0xFFu));
        frame.push_back(static_cast<char>((len >> 16) & 0xFFu));
        frame.push_back(static_cast<char>((len >> 24) & 0xFFu));
        frame.push_back(static_cast<char>(kind));
        frame.append(static_cast<const char*>(data), len);
        std::lock_guard<std::mutex> lk(helper_in_mu);
        if (helper_in_fd < 0) return false;
        size_t off = 0;
        while (off < frame.size()) {
            ssize_t n = ::send(helper_in_fd, frame.data() + off, frame.size() - off, MSG_NOSIGNAL);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                return false;
            }
            off += static_cast<size_t>(n);
        }
        return true;
    }

    bool inject_json(const std::string& json) {
        return inject_frame(1, json.data(), json.size());
    }

    bool has_command(const std::function<bool(const vicord::JsonValue&)>& pred) {
        std::lock_guard<std::mutex> lk(mu);
        for (const std::string& js : mod_commands) {
            bool ok = false;
            vicord::JsonValue v = vicord::JsonValue::parse(js, &ok);
            if (ok && v.is_object() && pred(v)) return true;
        }
        return false;
    }

    bool wait_command(const std::function<bool(const vicord::JsonValue&)>& pred, int timeout_ms) {
        return wait_until([&] { return has_command(pred); }, timeout_ms);
    }

    void join_relay() {
        if (relay_thread.joinable()) relay_thread.join();
    }
};

static FakeHost* fake_from(uintptr_t ctx) { return reinterpret_cast<FakeHost*>(ctx); }
static FakeHost* g_fake_memory = nullptr;

static bool f_memory_read(uintptr_t addr, uint8_t* out, size_t len) {
    if (!g_fake_memory || (!out && len != 0)) return false;
    std::lock_guard<std::mutex> lk(g_fake_memory->mu);
    for (size_t i = 0; i < len; ++i) {
        auto it = g_fake_memory->memory.find(addr + i);
        if (it == g_fake_memory->memory.end()) return false;
        out[i] = it->second;
    }
    return true;
}

static bool f_memory_write(uintptr_t addr, const uint8_t* data, size_t len) {
    if (!g_fake_memory || (!data && len != 0)) return false;
    std::lock_guard<std::mutex> lk(g_fake_memory->mu);
    for (size_t i = 0; i < len; ++i) {
        if (g_fake_memory->memory.find(addr + i) == g_fake_memory->memory.end()) return false;
    }
    for (size_t i = 0; i < len; ++i) g_fake_memory->memory[addr + i] = data[i];
    return true;
}

static bool f_memory_is_readable(uintptr_t addr, size_t len) {
    if (!g_fake_memory) return false;
    std::lock_guard<std::mutex> lk(g_fake_memory->mu);
    for (size_t i = 0; i < len; ++i) {
        if (g_fake_memory->memory.find(addr + i) == g_fake_memory->memory.end()) return false;
    }
    return true;
}

static std::string utf8(const pengvin_utf8_t& v) {
    return std::string(reinterpret_cast<const char*>(v.data), v.len);
}

static void f_log(uintptr_t ctx, pengvin_log_level_t level, pengvin_utf8_t msg) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    f->logs += (level == PENGVIN_LOG_ERROR ? "E:" : level == PENGVIN_LOG_WARN ? "W:" : "I:");
    f->logs += utf8(msg) + "\n";
}

static void f_toast(uintptr_t ctx, pengvin_utf8_t msg, uint32_t duration_ms) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    f->toasts.push_back({utf8(msg), duration_ms});
}

static pengvin_config_id_t f_register_button(uintptr_t ctx, pengvin_utf8_t key,
                                             pengvin_utf8_t label, pengvin_utf8_t desc,
                                             pengvin_config_button_fn cb, uintptr_t user) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    FakeHost::Button b;
    b.key = utf8(key);
    b.label = utf8(label);
    b.description = utf8(desc);
    b.cb = cb;
    b.user = user;
    b.id = f->next_cfg++;
    f->buttons[b.id] = b;
    return b.id;
}

static uint32_t f_phone_add(uintptr_t ctx, const pengvin_phone_app_t* app) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    f->app = *app;
    f->app_icon.clear();
    if (app->icon && app->icon_width && app->icon_height) {
        const size_t n = static_cast<size_t>(app->icon_width) * app->icon_height * 4u;
        f->app_icon.assign(app->icon, app->icon + n);
    }
    f->phone_added = true;
    f->app_id = 56;
    return f->app_id;
}

static bool f_phone_paint(uintptr_t ctx, uint32_t id, const uint8_t* rgba, size_t len) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    if (id != f->app_id || len != 512u * 1024u * 4u) return false;
    f->screen.assign(rgba, rgba + len);
    f->paint_count++;
    return true;
}

static bool f_phone_mark(uintptr_t ctx, uint32_t id, uint32_t flags) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    if (id != f->app_id) return false;
    f->last_mark_flags = flags;
    f->mark_seen = true;
    f->mark_count++;
    f->mark_history.push_back(flags);
    return true;
}

static bool f_phone_open(uintptr_t ctx, uint32_t id) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    if (id != f->app_id) return false;
    f->phone_open_calls++;
    f->phone_open_ids.push_back(id);
    if (f->phone_open_refused) return false;
    // The real host opens the app on the next home frame (and calls on_opened then); tests
    // simulate that by calling ModHandle::open_app() after seeing the recorded open request.
    return true;
}

static bool f_phone_close(uintptr_t ctx, uint32_t id) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    f->phone_close_calls++;
    (void)id;
    return false;
}

static bool f_phone_remove(uintptr_t ctx, uint32_t id) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    f->phone_remove_calls++;
    f->removed_app_id = id;
    f->phone_added = false;
    return true;
}

static bool f_phone_state(uintptr_t ctx, pengvin_phone_state_t* out) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    f->phone_state_calls++;
    if (!out || out->size < 24) return false;
    out->flags = f->phone_flags;
    out->selected = f->app_id;
    out->slot = 0;
    out->open = f->phone_open_app;
    out->reserved = 0;
    return true;
}

static uint32_t f_phone_tiles(uintptr_t ctx, pengvin_phone_tile_t* out, uint32_t stride, uint32_t cap) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    if (!f->phone_added) return 0;
    if (out && cap > 0 && stride >= sizeof(pengvin_phone_tile_t)) {
        pengvin_phone_tile_t* t = reinterpret_cast<pengvin_phone_tile_t*>(reinterpret_cast<uint8_t*>(out));
        std::memset(t, 0, sizeof(*t));
        t->id = f->app_id;
        t->flags = PENGVIN_PHONE_TILE_MOD | PENGVIN_PHONE_TILE_MARK;
        std::strncpy(t->name, "Vicord", sizeof(t->name) - 1);
    }
    return 1;
}

static bool f_inject_key(uintptr_t ctx, uint8_t vk, bool down) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    f->inject_key_calls++;
    (void)vk;
    (void)down;
    return true;
}

static int32_t f_programs_run(uintptr_t ctx, const pengvin_program_run_t* run,
                              pengvin_program_started_t* started) {
    FakeHost* f = fake_from(ctx);
    if (!run || !started || run->argc == 0 || !run->argv || run->input < 0) return EINVAL;
    if ((run->flags & PENGVIN_PROGRAM_NETWORK) == 0) {
        // Like the real host: network access requires PENGVIN_PROGRAM_NETWORK.
        return EACCES;
    }
    std::vector<std::string> args;
    for (uint32_t i = 0; i < run->argc; ++i) args.emplace_back(run->argv[i]);
    {
        std::lock_guard<std::mutex> lk(f->mu);
        f->programs_runs++;
        f->last_program_flags = run->flags;
        f->last_program_argv0 = args[0];
        f->last_program_argv = args;
    }
    int mod_in_dup = ::dup(run->input);
    if (mod_in_dup < 0) return errno;

    int helper_in[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, helper_in) != 0) return errno;
    int outpipe[2], errpipe[2];
    if (pipe(outpipe) != 0) return errno;
    if (pipe(errpipe) != 0) {
        close(outpipe[0]);
        close(outpipe[1]);
        return errno;
    }
    std::vector<char*> cargs;
    cargs.reserve(args.size() + 1);
    for (auto& a : args) cargs.push_back(const_cast<char*>(a.c_str()));
    cargs.push_back(nullptr);

    pid_t pid = fork();
    if (pid < 0) return errno;
    if (pid == 0) {
        dup2(helper_in[0], 0);
        dup2(outpipe[1], 1);
        dup2(errpipe[1], 2);
        close(helper_in[0]);
        close(helper_in[1]);
        close(outpipe[0]);
        close(outpipe[1]);
        close(errpipe[0]);
        close(errpipe[1]);
        setenv("PENGVIN_PROGRAM_NETWORK", "1", 1);
        execv(cargs[0], cargs.data());
        dprintf(2, "execv %s failed: %s\n", cargs[0], std::strerror(errno));
        _exit(127);
    }
    close(helper_in[0]);
    close(outpipe[1]);
    close(errpipe[1]);
    {
        std::lock_guard<std::mutex> lk(f->helper_in_mu);
        f->helper_in_fd = helper_in[1];
    }
    started->size = sizeof(*started);
    started->pid = static_cast<uint32_t>(pid);
    started->output = outpipe[0];
    started->errors = errpipe[0];
    for (int i = 0; i < 8; ++i) started->extra[i] = -1;
    {
        std::lock_guard<std::mutex> lk(f->mu);
        f->helper_pid = pid;
    }
    // Relay: forwards the mod's commands to the helper's stdin and records JSON commands.
    f->relay_parse.clear();
    f->relay_thread = std::thread([f, mod_in_dup]() {
        char tmp[8192];
        std::string parse;
        for (;;) {
            pollfd pfd{mod_in_dup, POLLIN, 0};
            int pr = ::poll(&pfd, 1, 100);
            if (pr < 0 && errno == EINTR) continue;
            if (pr <= 0) continue;
            ssize_t n = ::read(mod_in_dup, tmp, sizeof(tmp));
            if (n <= 0) {
                if (n < 0 && (errno == EINTR)) continue;
                break;
            }
            parse.append(tmp, static_cast<size_t>(n));
            size_t off = 0;
            while (parse.size() - off >= 5) {
                uint32_t len = static_cast<uint8_t>(parse[off]) |
                               (static_cast<uint32_t>(static_cast<uint8_t>(parse[off + 1])) << 8) |
                               (static_cast<uint32_t>(static_cast<uint8_t>(parse[off + 2])) << 16) |
                               (static_cast<uint32_t>(static_cast<uint8_t>(parse[off + 3])) << 24);
                uint8_t kind = static_cast<uint8_t>(parse[off + 4]);
                if (len > 512u * 1024u) {
                    parse.clear();
                    off = 0;
                    break;
                }
                if (parse.size() - off < 5u + len) break;
                if (kind == 1) {
                    std::string js(parse.data() + off + 5, len);
                    std::lock_guard<std::mutex> lk(f->mu);
                    f->mod_commands.push_back(js);
                }
                off += 5u + len;
            }
            if (off > 0) parse.erase(0, off);
            std::lock_guard<std::mutex> lk(f->helper_in_mu);
            if (f->helper_in_fd >= 0) {
                size_t sent = 0;
                while (sent < static_cast<size_t>(n)) {
                    ssize_t w = ::send(f->helper_in_fd, tmp + sent,
                                       static_cast<size_t>(n) - sent, MSG_NOSIGNAL);
                    if (w <= 0) {
                        if (w < 0 && errno == EINTR) continue;
                        break;
                    }
                    sent += static_cast<size_t>(w);
                }
            }
        }
        {
            std::lock_guard<std::mutex> lk(f->helper_in_mu);
            if (f->helper_in_fd >= 0) {
                ::close(f->helper_in_fd);
                f->helper_in_fd = -1;
            }
        }
        ::close(mod_in_dup);
    });
    return 0;
}

static bool f_audio_play(uintptr_t ctx, uint32_t slot, uint32_t rate, uint16_t channels,
                         const float* samples, size_t count, float gain) {
    FakeHost* f = fake_from(ctx);
    if (slot >= 8 || !samples || count == 0 || rate < 8000 || rate > 192000 ||
        (channels != 1 && channels != 2) || gain < 0.0f || gain > 1.0f) {
        return false;
    }
    for (size_t i = 0; i < count; ++i) {
        if (!std::isfinite(samples[i])) return false;
    }
    std::lock_guard<std::mutex> lk(f->mu);
    f->audio_plays.push_back({slot, rate, channels, count, gain});
    f->playing[slot] = true;
    return true;
}

static void f_audio_stop(uintptr_t ctx, uint32_t slot) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    f->audio_stops.push_back(slot);
    if (slot < 8) f->playing[slot] = false;
}

static bool f_audio_playing(uintptr_t ctx, uint32_t slot) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    return slot < 8 && f->playing[slot];
}

static void drain_stream_locked(FakeHost::Stream& s) {
    const int64_t t = now_ns();
    if (s.last_ns != 0 && s.queued > 0) {
        const int64_t dt = t - s.last_ns;
        if (dt > 0) {
            const size_t drained = static_cast<size_t>(
                static_cast<long double>(dt) * s.rate / 1000000000.0L);
            s.queued = drained >= s.queued ? 0 : s.queued - drained;
        }
    }
    s.last_ns = t;
}

static uint32_t f_stream_open(uintptr_t ctx, uint32_t rate, uint16_t channels, float gain) {
    FakeHost* f = fake_from(ctx);
    if (rate < 8000 || rate > 192000 || (channels != 1 && channels != 2) || gain < 0.0f ||
        gain > 1.0f) {
        return 0;
    }
    std::lock_guard<std::mutex> lk(f->mu);
    FakeHost::Stream s;
    s.handle = f->next_stream++;
    s.rate = rate;
    s.channels = channels;
    s.volume = gain;
    s.last_ns = now_ns();
    f->streams[s.handle] = s;
    f->stream_open_calls++;
    return s.handle;
}

static size_t f_stream_write(uintptr_t ctx, uint32_t handle, const float* samples,
                             size_t sample_count) {
    FakeHost* f = fake_from(ctx);
    if (!samples || sample_count == 0) return 0;
    for (size_t i = 0; i < sample_count; ++i) {
        if (!std::isfinite(samples[i])) return 0;
    }
    std::lock_guard<std::mutex> lk(f->mu);
    auto it = f->streams.find(handle);
    if (it == f->streams.end() || !it->second.open) return 0;
    FakeHost::Stream& s = it->second;
    drain_stream_locked(s);
    if (s.paused) return 0;
    // PengVIn's per-stream ring holds ~200 ms.
    const size_t capacity = static_cast<size_t>(s.rate) * s.channels / 5u;
    const size_t space = capacity > s.queued ? capacity - s.queued : 0;
    size_t take = sample_count < space ? sample_count : space;
    if (sample_count > 1000000u) take = 0;
    if (take > 0) {
        s.queued += take;
        s.total_written += take;
        s.write_calls++;
        f->stream_total_written += take;
    }
    return take;
}

static size_t f_stream_queued(uintptr_t ctx, uint32_t handle) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    auto it = f->streams.find(handle);
    if (it == f->streams.end() || !it->second.open) return 0;
    drain_stream_locked(it->second);
    return it->second.queued;
}

static void f_stream_set_volume(uintptr_t ctx, uint32_t handle, float gain) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    f->stream_volume_calls++;
    auto it = f->streams.find(handle);
    if (it != f->streams.end()) it->second.volume = gain;
}

static bool f_stream_set_paused(uintptr_t ctx, uint32_t handle, bool paused) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    f->stream_pause_calls++;
    f->stream_paused_last = paused;
    auto it = f->streams.find(handle);
    if (it == f->streams.end()) return false;
    it->second.paused = paused;
    return true;
}

static bool f_stream_flush(uintptr_t ctx, uint32_t handle) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    f->stream_flush_calls++;
    auto it = f->streams.find(handle);
    if (it == f->streams.end()) return false;
    it->second.queued = 0;
    return true;
}

static void f_stream_close(uintptr_t ctx, uint32_t handle) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    f->stream_close_calls++;
    auto it = f->streams.find(handle);
    if (it != f->streams.end()) it->second.open = false;
}

static bool f_input_focus(uintptr_t ctx, bool active) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    f->focus = active;
    f->focus_calls++;
    return true;
}

static void f_set_want_text(uintptr_t ctx, bool want) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    f->want_text = want;
    f->set_want_text_calls++;
}

static size_t f_drain_typed(uintptr_t ctx, uint32_t* out, size_t cap) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    size_t n = 0;
    while (n < cap && !f->typed.empty()) {
        out[n++] = f->typed.front();
        f->typed.pop_front();
    }
    return n;
}

// Title incoming-call API (ABI v1.9): records the call the mod starts for an incoming Discord
// DM/group call and lets tests fire on_news on the title script thread. Outgoing calls must
// never reach these.
static uint32_t f_calls_start(uintptr_t ctx, const pengvin_call_t* call) {
    FakeHost* f = fake_from(ctx);
    if (!call || call->size < PENGVIN_CALL_SIZE_V1_9) return 0;
    const std::string name = utf8(call->name);
    if (name.empty() || name.size() > 128) return 0;
    if ((call->flags & ~PENGVIN_CALL_DIALS) != 0) return 0;
    if (call->picture != nullptr) {
        if (call->picture_width == 0 || call->picture_height == 0 ||
            call->picture_width > PENGVIN_PHONE_ICON_MOST ||
            call->picture_height > PENGVIN_PHONE_ICON_MOST) {
            return 0;
        }
    }
    std::lock_guard<std::mutex> lk(f->mu);
    f->calls_start_calls++;
    if (f->calls_start_refused) return 0;
    FakeHost::GameCall gc;
    gc.id = f->next_call_id++;
    gc.flags = call->flags;
    gc.name = name;
    gc.on_news = call->on_news;
    gc.user = call->user;
    if (call->picture != nullptr && call->picture_width && call->picture_height) {
        const size_t n = static_cast<size_t>(call->picture_width) * call->picture_height * 4u;
        gc.picture.assign(call->picture, call->picture + n);
        gc.picture_width = call->picture_width;
        gc.picture_height = call->picture_height;
    }
    f->game_calls.push_back(gc);
    return gc.id;
}

static bool f_calls_end(uintptr_t ctx, uint32_t id) {
    FakeHost* f = fake_from(ctx);
    void (*cb)(uintptr_t, uint32_t, uint32_t) = nullptr;
    uintptr_t user = 0;
    bool fire_over = false;
    {
        std::lock_guard<std::mutex> lk(f->mu);
        f->calls_end_calls++;
        f->game_call_ends.push_back(id);
        for (auto& c : f->game_calls) {
            if (c.id != id) continue;
            if (c.ended) return false;
            c.ended = true;
            if (f->calls_end_fires_over) {
                cb = c.on_news;
                user = c.user;
                fire_over = true;
            }
            break;
        }
    }
    if (fire_over && cb) cb(user, id, PENGVIN_CALL_OVER);
    return true;
}

// Host stubs for the native notification feed (game_notify.cpp): with no real game image in
// this fake host the first tick rejects the title layout and the mod falls back to host->toast.
// The detailed fake-game feed/picture/prompt tests live in game_notify_tests.cpp.
static bool f_memory_call_win64(uintptr_t func, const uint64_t* args,
                                size_t /*arg_count*/, uint64_t* out_rax,
                                uint32_t* out_signal) {
    FakeHost* f = g_fake_memory;
    if (!f) return false;
    if (out_rax) *out_rax = 0;
    if (out_signal) *out_signal = 0;
    if (func < kFakeTitleBase || func - kFakeTitleBase > 0xB000000u) {
        std::lock_guard<std::mutex> lk(f->mu);
        f->memory_call_win64_calls++;
        return false;
    }
    const uint32_t rva = static_cast<uint32_t>(func - kFakeTitleBase);
    std::lock_guard<std::mutex> lk(f->mu);
    f->memory_call_win64_calls++;
    switch (rva) {
        case 0x4B40u:
            f->prompt_lock_calls++;
            return true;
        case 0x4D9DAB0u:
            f->prompt_unlock_calls++;
            return true;
        case 0x29E8D30u:
            f->prompt_lookup_calls++;
            if (out_rax) *out_rax = 0x760000u + (args ? (args[0] & 0xFFFFu) : 0u);
            return true;
        case 0x508D30u: {
            f->prompt_set_text_calls++;
            if (args && args[2] != 0) {
                try {
                    f->prompt_texts.emplace_back(
                        reinterpret_cast<const char*>(static_cast<uintptr_t>(args[2])));
                } catch (...) {
                }
            }
            return true;
        }
        default:
            return false;
    }
}

static uint32_t f_detours_install(uintptr_t /*ctx*/, const pengvin_detour_desc_t* /*desc*/,
                                  uint64_t* out_handle) {
    if (g_fake_memory) {
        std::lock_guard<std::mutex> lk(g_fake_memory->mu);
        g_fake_memory->detour_install_calls++;
    }
    if (out_handle) *out_handle = 0;
    return PENGVIN_HOOK_UNSUPPORTED;
}

static uint32_t f_detours_remove(uintptr_t /*ctx*/, uint64_t /*handle*/) {
    return PENGVIN_HOOK_NOT_FOUND;
}

static uint32_t f_detours_set_enabled(uintptr_t /*ctx*/, uint64_t /*handle*/, bool /*enabled*/) {
    return PENGVIN_HOOK_NOT_FOUND;
}

static bool f_natives_invoke(uint64_t hash, const uint64_t* args, size_t arg_count,
                             uint64_t* results, size_t result_cap) {
    FakeHost* f = g_fake_memory;
    if (!f) return false;
    constexpr uint64_t kPromptRegisterBegin = 0xA5AE6BE6FB06821Bull;
    constexpr uint64_t kPromptSetControlAction = 0x6B5F7DA74ACAD48Bull;
    constexpr uint64_t kPromptDelete = 0xB2EC30A6FF121772ull;
    constexpr uint64_t kPromptIsValid = 0x22EA7656CB8B9604ull;
    std::lock_guard<std::mutex> lk(f->mu);
    f->natives_invoke_calls++;
    f->native_hashes.push_back(hash);
    FakeHost::NativeCall rec;
    rec.hash = hash;
    if (args && arg_count != 0) rec.args.assign(args, args + arg_count);
    f->native_calls.push_back(rec);
    if (results) {
        for (size_t i = 0; i < result_cap; ++i) results[i] = 0;
    }
    if (hash == kPromptRegisterBegin) {
        f->prompt_begin_calls++;
        const uint32_t handle = f->next_prompt_handle++;
        f->active_prompt_handle = handle;
        if (results && result_cap > 0) results[0] = handle;
        return true;
    }
    if (hash == kPromptSetControlAction && args && arg_count >= 2) {
        f->last_prompt_control_action = static_cast<uint32_t>(args[1] & 0xFFFFFFFFull);
    } else if (hash == kPromptDelete) {
        f->prompt_delete_calls++;
        if (args && arg_count >= 1 &&
            static_cast<uint32_t>(args[0] & 0xFFFFFFFFull) == f->active_prompt_handle) {
            f->active_prompt_handle = 0;
        }
    } else if (hash == kPromptIsValid) {
        f->prompt_valid_calls++;
        if (results && result_cap > 0) {
            const bool valid = args && arg_count >= 1 &&
                               static_cast<uint32_t>(args[0] & 0xFFFFFFFFull) ==
                                   f->active_prompt_handle;
            results[0] = valid ? 1u : 0u;
        }
    }
    if (results && result_cap > 0) {
        if (hash != kPromptRegisterBegin && hash != kPromptIsValid) results[0] = 0x77AA;
    }
    return true;
}

static bool f_natives_on_script_thread(void) {
    FakeHost* f = g_fake_memory;
    if (!f) return true;
    std::lock_guard<std::mutex> lk(f->mu);
    f->natives_script_thread_calls++;
    return true;
}

static uint32_t f_line_state(uintptr_t ctx) {
    FakeHost* f = fake_from(ctx);
    std::lock_guard<std::mutex> lk(f->mu);
    f->line_state_calls++;
    return PENGVIN_LINE_FREE;
}

static uint64_t f_saves_watch(uintptr_t, const pengvin_save_watcher_t*, uintptr_t) {
    if (g_fake_memory) {
        std::lock_guard<std::mutex> lk(g_fake_memory->mu);
        g_fake_memory->saves_calls++;
    }
    return 0;
}

static int64_t f_saves_read_now(uintptr_t, pengvin_utf8_t, pengvin_utf8_t, uint8_t*, size_t) {
    if (g_fake_memory) {
        std::lock_guard<std::mutex> lk(g_fake_memory->mu);
        g_fake_memory->saves_calls++;
    }
    return PENGVIN_SAVE_ABSENT;
}

static bool f_saves_unwatch(uintptr_t, uint64_t) {
    if (g_fake_memory) {
        std::lock_guard<std::mutex> lk(g_fake_memory->mu);
        g_fake_memory->saves_calls++;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Host setup / driving helpers
// ---------------------------------------------------------------------------

static void fill_host(pengvin_host_api_t& host, FakeHost& fake) {
    host = pengvin_host_api_t{};
    host.abi_version = PENGVIN_MOD_ABI_VERSION;
    host.size = sizeof(host);
    host.ctx = reinterpret_cast<uintptr_t>(&fake);
    host.title_base = kFakeTitleBase;
    host.title_image_size = 0xB000000u;
    fake.setup_fake_prompts();
    g_fake_memory = &fake;
}

static pengvin_mod_callbacks_t make_callbacks() {
    pengvin_mod_callbacks_t cb{};
    cb.size = sizeof(cb);
    return cb;
}

static void fill_host_strings(pengvin_host_api_t& host, FakeHost& fake) {
    // mod_id / mod_dir / data_dir views must outlive the mod entry call.
    static std::string mod_id = "vicord";
    host.mod_id = pengvin_utf8_t{reinterpret_cast<const uint8_t*>(mod_id.data()), mod_id.size()};
    host.mod_dir = pengvin_utf8_t{reinterpret_cast<const uint8_t*>(fake.pkg_dir.data()),
                                 fake.pkg_dir.size()};
    host.data_dir = pengvin_utf8_t{reinterpret_cast<const uint8_t*>(fake.data_dir.data()),
                                  fake.data_dir.size()};
}

static void fill_host_callbacks(pengvin_host_api_t& host, FakeHost& fake) {
    uintptr_t f = reinterpret_cast<uintptr_t>(&fake);
    host.log = &f_log;
    host.toast = &f_toast;
    host.config.ctx = f;
    host.config.register_button = &f_register_button;
    host.phone.ctx = f;
    host.phone.add = &f_phone_add;
    host.phone.paint = &f_phone_paint;
    host.phone.mark = &f_phone_mark;
    host.phone.open = &f_phone_open;
    host.phone.close = &f_phone_close;
    host.phone.state = &f_phone_state;
    host.phone.remove = &f_phone_remove;
    host.phone.tiles = &f_phone_tiles;
    host.programs.ctx = f;
    host.programs.run = &f_programs_run;
    host.audio.ctx = f;
    host.audio.clip_play_pcm = &f_audio_play;
    host.audio.clip_stop = &f_audio_stop;
    host.audio.clip_is_playing = &f_audio_playing;
    host.audio.stream_open = &f_stream_open;
    host.audio.stream_write = &f_stream_write;
    host.audio.stream_queued = &f_stream_queued;
    host.audio.stream_set_volume = &f_stream_set_volume;
    host.audio.stream_set_paused = &f_stream_set_paused;
    host.audio.stream_flush = &f_stream_flush;
    host.audio.stream_close = &f_stream_close;
    host.input.ctx = f;
    host.input.focus = &f_input_focus;
    host.input_ext.ctx = f;
    host.input_ext.set_want_text = &f_set_want_text;
    host.input_ext.drain_typed = &f_drain_typed;
    host.input_ext.inject_key = &f_inject_key;
    host.calls.ctx = f;
    host.calls.start = &f_calls_start;
    host.calls.end = &f_calls_end;
    host.line.ctx = f;
    host.line.state = &f_line_state;
    host.saves.ctx = f;
    host.saves.watch = &f_saves_watch;
    host.saves.unwatch = &f_saves_unwatch;
    host.saves.read_now = &f_saves_read_now;
    host.memory.read = &f_memory_read;
    host.memory.write = &f_memory_write;
    host.memory.is_readable = &f_memory_is_readable;
    host.memory.call_win64 = &f_memory_call_win64;
    host.detours.ctx = f;
    host.detours.install = &f_detours_install;
    host.detours.remove = &f_detours_remove;
    host.detours.set_enabled = &f_detours_set_enabled;
    host.natives.invoke = &f_natives_invoke;
    host.natives.on_script_thread = &f_natives_on_script_thread;
}

struct ModHandle {
    void* dl = nullptr;
    bool (*entry)(const pengvin_host_api_t*, pengvin_mod_callbacks_t*) = nullptr;
    pengvin_mod_callbacks_t cb{};
    FakeHost* fake = nullptr;

    bool open_app() {
        FakeHost& f = *fake;
        {
            std::lock_guard<std::mutex> lk(f.mu);
            if (!f.phone_added) return false;
            f.phone_flags = PENGVIN_PHONE_STATE_HOME | PENGVIN_PHONE_STATE_FREE;
            f.phone_open_app = f.app_id;
            f.phone_app_open = true;
        }
        if (!f.app.on_opened) return false;
        f.app.on_opened(f.app.user);
        return true;
    }

    void close_app(uint32_t why = PENGVIN_PHONE_CLOSED_BACK) {
        FakeHost& f = *fake;
        {
            std::lock_guard<std::mutex> lk(f.mu);
            f.phone_open_app = 0;
            f.phone_app_open = false;
            f.phone_flags = PENGVIN_PHONE_STATE_HOME | PENGVIN_PHONE_STATE_FREE;
        }
        if (f.app.on_closed) f.app.on_closed(f.app.user, why);
    }

    // Press a phone button like the player. If the app returns false for Back, the host closes it.
    bool press(uint32_t button, bool again = false) {
        FakeHost& f = *fake;
        bool handled = false;
        if (f.app.on_press) handled = f.app.on_press(f.app.user, button, again);
        if (!handled && button == PENGVIN_PHONE_BACK) {
            {
                std::lock_guard<std::mutex> lk(f.mu);
                f.phone_open_app = 0;
                f.phone_app_open = false;
                f.phone_flags = PENGVIN_PHONE_STATE_HOME | PENGVIN_PHONE_STATE_FREE;
            }
            if (f.app.on_closed) f.app.on_closed(f.app.user, PENGVIN_PHONE_CLOSED_BACK);
        }
        return handled;
    }

    bool key(uint8_t vk, bool down, uint16_t repeats = 0) {
        if (!cb.on_key) return false;
        return cb.on_key(cb.user, vk, down, repeats, 0);
    }

    void press_key(uint8_t vk) {
        key(vk, true, 0);
        key(vk, false, 0);
    }

    void tick(uint32_t frame = 0) {
        if (cb.tick) cb.tick(cb.user, frame, 0.016, true);
    }

    // Drives the mod's on_gamepad callback (title input thread). Returns the consumed button mask.
    uint32_t gamepad(uint32_t slot, bool connected, const pengvin_pad_t* pad) {
        if (!cb.on_gamepad) return 0;
        pengvin_pad_t local{};
        if (pad) local = *pad;
        return cb.on_gamepad(cb.user, slot, connected, pad ? &local : nullptr);
    }

    // Queue real-keyboard characters and pump one tick so the mod drains them into the UI.
    void type_text(const std::string& text) {
        FakeHost& f = *fake;
        {
            std::lock_guard<std::mutex> lk(f.mu);
            for (char c : text) f.typed.push_back(static_cast<unsigned char>(c));
        }
        tick();
    }

    void shutdown() {
        if (cb.shutdown) {
            cb.shutdown(cb.user);
            cb.shutdown = nullptr;
        }
        // PengVIn removes every tile a mod added when the mod shuts down ("All go when the mod
        // shuts down", pengvin_mod.h phone.remove). Emulate that host guarantee here.
        std::lock_guard<std::mutex> lk(fake->mu);
        if (fake->phone_added) {
            fake->phone_added = false;
            fake->phone_remove_calls++;
            fake->removed_app_id = fake->app_id;
        }
    }
};

static bool read_vm_rss_kb(pid_t pid, long& out_kb) {
    std::ifstream in("/proc/" + std::to_string(pid) + "/status");
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("VmRSS:", 0) == 0) {
            long kb = 0;
            if (std::sscanf(line.c_str(), "VmRSS: %ld kB", &kb) == 1) {
                out_kb = kb;
                return true;
            }
        }
    }
    return false;
}

static bool screen_has_blurple(const std::vector<uint8_t>& screen, int* count_out = nullptr) {
    int blurple = 0;
    if (screen.size() < 512u * 1024u * 4u) return false;
    for (size_t i = 0; i + 3 < screen.size(); i += 4) {
        const int r = screen[i], g = screen[i + 1], b = screen[i + 2];
        if (b > 150 && b > r + 45 && b > g + 35) ++blurple;
    }
    if (count_out) *count_out = blurple;
    return blurple > 200;
}

// Pixel difference inside a 512x1024 RGBA screen region (AC24 call bar timer tick check).
static int screen_region_diff(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b,
                              int x0, int y0, int x1, int y1) {
    if (a.size() != 512u * 1024u * 4u || b.size() != a.size()) return -1;
    int diff = 0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const size_t i = (static_cast<size_t>(y) * 512u + static_cast<size_t>(x)) * 4u;
            if (a[i] != b[i] || a[i + 1] != b[i + 1] || a[i + 2] != b[i + 2]) ++diff;
        }
    }
    return diff;
}

// Counts green-ish pixels in a screen region (the connected call timer text is green).
static int screen_region_green(const std::vector<uint8_t>& screen, int x0, int y0, int x1, int y1) {
    if (screen.size() != 512u * 1024u * 4u) return 0;
    int n = 0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const size_t i = (static_cast<size_t>(y) * 512u + static_cast<size_t>(x)) * 4u;
            const int r = screen[i], g = screen[i + 1], b = screen[i + 2];
            if (g > 110 && r < 110 && b < 140 && g > r + 40) ++n;
        }
    }
    return n;
}

static int screen_unique_colors(const std::vector<uint8_t>& screen) {
    if (screen.size() < 4) return 0;
    std::set<uint32_t> colors;
    for (size_t i = 0; i + 3 < screen.size(); i += 4) {
        uint32_t c = (static_cast<uint32_t>(screen[i]) << 16) |
                     (static_cast<uint32_t>(screen[i + 1]) << 8) | screen[i + 2];
        colors.insert(c);
        if (colors.size() > 64) break;
    }
    return static_cast<int>(colors.size());
}

// Wait for the demo helper to finish its handshake: the mod logs "helper started" and the helper
// answers hello. Then wait for the UI to paint after the home data arrives.
static bool wait_helper_ready(ModHandle& mh, int timeout_ms = 8000) {
    FakeHost& f = *mh.fake;
    bool started = wait_until([&] {
        std::lock_guard<std::mutex> lk(f.mu);
        return f.programs_runs >= 1 && f.helper_pid > 0;
    }, timeout_ms);
    if (!started) return false;
    // The mod sends hello as its first frame; the helper then sends hello_ok/status/dms_home.
    return f.wait_command([](const vicord::JsonValue& v) { return v.str("t") == "hello"; }, 3000);
}

// Count toasts with the given text (exact match).
static int count_toasts(FakeHost& f, const std::string& text, uint32_t* duration_out = nullptr) {
    std::lock_guard<std::mutex> lk(f.mu);
    int n = 0;
    for (const auto& t : f.toasts) {
        if (t.first == text) {
            ++n;
            if (duration_out) *duration_out = t.second;
        }
    }
    return n;
}

// Count toasts whose text contains the given substring.
static int count_toasts_containing(FakeHost& f, const std::string& needle) {
    std::lock_guard<std::mutex> lk(f.mu);
    int n = 0;
    for (const auto& t : f.toasts) {
        if (t.first.find(needle) != std::string::npos) ++n;
    }
    return n;
}

static int count_chime_plays(FakeHost& f) {
    std::lock_guard<std::mutex> lk(f.mu);
    int n = 0;
    for (const auto& p : f.audio_plays) {
        if (p.slot == 7) ++n;
    }
    return n;
}

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: entry_smoke <libvicord.so> <package_dir> <data_dir>\n");
        return 2;
    }
    const std::string lib_path = argv[1];
    const std::string pkg_dir = argv[2];
    const std::string data_dir = argv[3];
    ::mkdir(data_dir.c_str(), 0700);
    setenv("VICORD_DEMO", "1", 1);

    void* handle = dlopen(lib_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    CHECK(handle != nullptr);
    if (!handle) {
        std::fprintf(stderr, "dlopen: %s\n", dlerror());
        return 1;
    }
    using EntryFn = bool (*)(const pengvin_host_api_t*, pengvin_mod_callbacks_t*);
    auto entry = reinterpret_cast<EntryFn>(dlsym(handle, "pengvin_mod_entry"));
    CHECK(entry != nullptr);
    if (!entry) return 1;

    FakeHost fake;
    fake.pkg_dir = pkg_dir;
    fake.data_dir = data_dir;

    pengvin_host_api_t host;
    fill_host(host, fake);
    fill_host_strings(host, fake);
    fill_host_callbacks(host, fake);
    pengvin_mod_callbacks_t cb = make_callbacks();

    // --- AC1/AC3/AC11: entry, tile, buttons, helper spawn --------------------------------
    const int64_t test_start_ms = now_ms();
    CHECK(entry(&host, &cb));
    CHECK(cb.tick != nullptr && cb.on_key != nullptr && cb.shutdown != nullptr);
    CHECK(cb.on_gamepad != nullptr);
    CHECK(cb.overlay == nullptr);  // no custom HUD overlay: handsfree uses the game's prompt manager
    {
        std::lock_guard<std::mutex> lk(fake.mu);
        CHECK(fake.phone_added);
        CHECK(fake.app.size == sizeof(pengvin_phone_app_t));
        const std::string key = utf8(fake.app.key);
        const std::string name = utf8(fake.app.name);
        CHECK(key == "vicord");
        CHECK(name == "Vicord");
        CHECK(fake.app.icon != nullptr && fake.app.icon_width == 256 && fake.app.icon_height == 256);
        CHECK(fake.app_icon.size() == 256u * 256u * 4u);
        if (fake.app_icon.size() == 256u * 256u * 4u) {
            // Round tile: opaque centre pixel, transparent corner, more than one colour.
            const size_t centre = (128u * 256u + 128u) * 4u;
            const size_t corner = 0;
            CHECK(fake.app_icon[centre + 3] > 200);
            CHECK(fake.app_icon[corner + 3] < 128);
            std::set<uint32_t> cols;
            for (size_t i = 0; i + 3 < fake.app_icon.size(); i += 4) {
                cols.insert((static_cast<uint32_t>(fake.app_icon[i]) << 24) |
                            (static_cast<uint32_t>(fake.app_icon[i + 1]) << 16) |
                            (static_cast<uint32_t>(fake.app_icon[i + 2]) << 8) | fake.app_icon[i + 3]);
            }
            CHECK(cols.size() > 8);
        }
        CHECK(fake.app.on_opened != nullptr && fake.app.on_press != nullptr &&
              fake.app.on_closed != nullptr);
        CHECK(fake.buttons.size() == 3);
        bool has_reconnect = false, has_sign_out = false, has_login = false;
        for (const auto& kv : fake.buttons) {
            const auto& b = kv.second;
            if (b.label == "Reconnect" && b.key == "reconnect") has_reconnect = true;
            if (b.label == "Sign out" && b.key == "sign_out") has_sign_out = true;
            if (b.label == "Sign in again" && b.key == "login_open") has_login = true;
        }
        CHECK(has_reconnect && has_sign_out && has_login);
    }
    ModHandle mh{handle, entry, cb, &fake};
    CHECK(wait_helper_ready(mh, 8000));
    {
        std::lock_guard<std::mutex> lk(fake.mu);
        CHECK(fake.programs_runs == 1);
        CHECK(fake.last_program_flags == PENGVIN_PROGRAM_NETWORK);
        CHECK(fake.last_program_argv0 == pkg_dir + "/vicord-helper");
        bool has_demo = false, has_datadir = false;
        for (size_t i = 0; i < fake.last_program_argv.size(); ++i) {
            if (fake.last_program_argv[i] == "--demo") has_demo = true;
            if (fake.last_program_argv[i] == "--data-dir" &&
                i + 1 < fake.last_program_argv.size() && fake.last_program_argv[i + 1] == data_dir) {
                has_datadir = true;
            }
        }
        CHECK(has_demo);
        CHECK(has_datadir);
        CHECK(fake.logs.find("helper started (pid ") != std::string::npos);
    }

    // --- AC10: helper idle RSS while the phone is closed ---------------------------------
    {
        pid_t pid = fake.helper_pid_value();
        CHECK(pid > 0);
        sleep_ms(300);
        long rss_kb = 0;
        bool ok = read_vm_rss_kb(pid, rss_kb);
        std::printf("entry_smoke: helper idle RSS = %ld kB (%.1f MB)\n", rss_kb,
                    static_cast<double>(rss_kb) / 1024.0);
        CHECK(ok && rss_kb > 0);
        CHECK(rss_kb > 0 && rss_kb < 200 * 1024);
    }

    // --- AC3: open the app, Discord-mobile UI paints, prompt guard hides title prompts -----
    // Let the helper's home snapshot arrive before opening (demo helper sends dms_home on hello).
    sleep_ms(300);
    CHECK(mh.open_app());
    CHECK(wait_until([&] {
        std::lock_guard<std::mutex> lk(fake.mu);
        return fake.paint_count >= 1 && fake.screen.size() == 512u * 1024u * 4u;
    }, 3000));
    {
        std::lock_guard<std::mutex> lk(fake.mu);
        int blurple = 0;
        const bool has_blurple = screen_has_blurple(fake.screen, &blurple);
        const int colors = screen_unique_colors(fake.screen);
        std::printf("entry_smoke: home paint blurple pixels = %d, unique colours = %d\n", blurple,
                    colors);
        CHECK(has_blurple);
        CHECK(colors >= 8);
        CHECK(fake.prompt_count_locked() == 0 &&
              fake.logs.find("hid 3 title prompt-bar prompts while Vicord is open") !=
                  std::string::npos);
        CHECK(fake.logs.find("prompt guard: base=") != std::string::npos);
    }
    mh.tick();
    // If the title re-adds a prompt while Vicord is open, the next tick hides it again.
    fake.set_prompt_count(1);
    mh.tick();
    CHECK(wait_until([&] {
        std::lock_guard<std::mutex> lk(fake.mu);
        return fake.prompt_count_locked() == 0 &&
               fake.logs.find("re-hid 1 title prompt-bar prompt(s) while Vicord is open") !=
                   std::string::npos;
    }, 1000));

    // --- app_closed on phone close + reopen: prompts restored/re-hidden, open re-sent ------
    {
        const bool home_reached = wait_until([&] {
            return fake.has_command([](const vicord::JsonValue& v) {
                const std::string t = v.str("t");
                return (t == "open" && v.str("view") == "dms") || t == "refresh";
            });
        }, 5000);
        CHECK(home_reached);
        sleep_ms(200);
        auto count_cmd = [&](const std::string& t) {
            std::lock_guard<std::mutex> lk(fake.mu);
            int n = 0;
            for (const auto& js : fake.mod_commands) {
                bool ok = false;
                vicord::JsonValue v = vicord::JsonValue::parse(js, &ok);
                if (ok && v.is_object() && v.str("t") == t) ++n;
            }
            return n;
        };
        const int closed_before = count_cmd("app_closed");
        const int open_dms_before = count_cmd("open");
        mh.close_app();
        CHECK(wait_until([&] { return count_cmd("app_closed") > closed_before; }, 1500));
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.prompt_count_locked() == 3 &&
                   fake.logs.find("restored 3 title prompt-bar prompts after Vicord closed") !=
                       std::string::npos;
        }, 1500));
        sleep_ms(150);
        mh.open_app();
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.prompt_count_locked() == 0;
        }, 1500));
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            int n = 0;
            for (const auto& js : fake.mod_commands) {
                bool ok = false;
                vicord::JsonValue v = vicord::JsonValue::parse(js, &ok);
                if (ok && v.is_object() && v.str("t") == "open") ++n;
            }
            return n > open_dms_before;
        }, 2000));
        sleep_ms(150);
    }

    // =====================================================================================
    // UI-DRIVEN CHECKS (AC3/AC4/AC5/AC7) — see tests/run_tests.sh; keys documented in README.
    // =====================================================================================
#include "entry_smoke_ui.inc"

    // --- Config buttons: Reconnect, Sign out, Sign in again send their commands ----------
    {
        uint32_t rec_id = 0, out_id = 0, login_id = 0;
        pengvin_config_button_fn rec_cb = nullptr, out_cb = nullptr, login_cb = nullptr;
        uintptr_t rec_user = 0, out_user = 0, login_user = 0;
        {
            std::lock_guard<std::mutex> lk(fake.mu);
            for (const auto& kv : fake.buttons) {
                const auto& b = kv.second;
                if (b.label == "Reconnect") {
                    rec_id = kv.first;
                    rec_cb = b.cb;
                    rec_user = b.user;
                } else if (b.label == "Sign out") {
                    out_id = kv.first;
                    out_cb = b.cb;
                    out_user = b.user;
                } else if (b.label == "Sign in again") {
                    login_id = kv.first;
                    login_cb = b.cb;
                    login_user = b.user;
                }
            }
        }
        CHECK(rec_cb && out_cb && login_cb);
        if (rec_cb) rec_cb(rec_user, rec_id);
        CHECK(fake.wait_command([](const vicord::JsonValue& v) { return v.str("t") == "reconnect"; }, 2000));
        if (login_cb) login_cb(login_user, login_id);
        CHECK(fake.wait_command([](const vicord::JsonValue& v) { return v.str("t") == "login_open"; }, 2000));
        // Sign out clears unread in the helper; the mod clears the tile dot with phone.mark(0).
        const size_t marks_before = [&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.mark_history.size();
        }();
        if (out_cb) out_cb(out_user, out_id);
        CHECK(fake.wait_command([](const vicord::JsonValue& v) { return v.str("t") == "sign_out"; }, 2000));
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            bool seen_clear = false;
            for (size_t i = marks_before; i < fake.mark_history.size(); ++i) {
                if ((fake.mark_history[i] & PENGVIN_PHONE_APP_MARK) == 0) seen_clear = true;
            }
            return seen_clear && (fake.last_mark_flags & PENGVIN_PHONE_APP_MARK) == 0;
        }, 3000));
    }

    // --- ABI 1.9 integration: calls API only for incoming calls; gamepad/phone stubs ---------
    {
        // Incoming calls used host->calls.start (accepted DM, refused DM, declined DM, group)
        // and the in-app decline of the native group call ended it via calls.end. Outgoing
        // calls never touched the API. The native notification feed is unavailable in this fake
        // host (no real game image), so the mod uses its host->toast fallback; phone.open is
        // therefore never called and Up is never consumed.
        {
            std::lock_guard<std::mutex> lk(fake.mu);
            CHECK(fake.calls_start_calls >= 4);
            CHECK(fake.calls_end_calls >= 1);
            CHECK(fake.line_state_calls == 0);
            CHECK(fake.inject_key_calls == 0);
            CHECK(fake.phone_close_calls == 0);
            CHECK(fake.phone_open_calls == 0);
            CHECK(fake.saves_calls == 0);
            CHECK(fake.logs.find(
                      "native game notifications: armed (CText::Get detour on first tick)") !=
                  std::string::npos);
            CHECK(fake.logs.find("falling back to overlay toasts") != std::string::npos);
        }
        // on_gamepad + phone.state: with a connected pad pressing D-pad Up and with the phone
        // put away, there is no live native message notification in this fake host, so the press
        // must NOT be consumed; repeated/held presses and disconnected pads are ignored too.
        {
            std::lock_guard<std::mutex> lk(fake.mu);
            fake.phone_flags = 0;  // phone put away (flags 0, nothing open)
            fake.phone_open_app = 0;
        }
        mh.tick();
        pengvin_pad_t pad{};
        pad.buttons = PENGVIN_PAD_DPAD_UP;
        CHECK(mh.gamepad(0, true, &pad) == 0);
        CHECK(mh.gamepad(0, true, &pad) == 0);  // held: no new edge
        pad.buttons = 0;
        CHECK(mh.gamepad(0, true, &pad) == 0);  // released
        pad.buttons = PENGVIN_PAD_DPAD_UP;
        CHECK(mh.gamepad(0, true, &pad) == 0);  // new edge, still not consumed
        CHECK(mh.gamepad(0, false, &pad) == 0); // disconnected pad
        CHECK(mh.gamepad(0, true, nullptr) == 0);
        CHECK(mh.gamepad(99, true, &pad) == 0); // out-of-range slot
        // Real-keyboard Up while the phone is away and not typing is not consumed either.
        CHECK(!mh.key(PENGVIN_VK_UP, true, 0));
        CHECK(!mh.key(PENGVIN_VK_UP, false, 0));
        // phone.state is polled by the tick; nothing called phone.open spuriously.
        {
            std::lock_guard<std::mutex> lk(fake.mu);
            fake.phone_state_calls = 0;
        }
        mh.tick();
        {
            std::lock_guard<std::mutex> lk(fake.mu);
            CHECK(fake.phone_state_calls >= 1);
            CHECK(fake.phone_open_calls == 0);
            fake.phone_flags = PENGVIN_PHONE_STATE_HOME | PENGVIN_PHONE_STATE_FREE;
            fake.phone_open_app = fake.app_id;
        }
    }

    // --- AC9/AC11: shutdown cleanup; helper exits within 2 s; tile removed -----------------
    {
        // Make sure an audio stream is open (handled by the UI checks), then shut down.
        pid_t helper_pid = fake.helper_pid_value();
        int helper_status = 0;
        CHECK(helper_pid > 0);
        CHECK(waitpid(helper_pid, &helper_status, WNOHANG) == 0);

        int64_t t0 = now_ms();
        mh.shutdown();
        const int64_t shutdown_ms = now_ms() - t0;
        std::printf("entry_smoke: shutdown returned in %lld ms\n",
                    static_cast<long long>(shutdown_ms));
        CHECK(shutdown_ms < 5000);

        bool exited = wait_until([&] {
            int st = 0;
            pid_t r = waitpid(helper_pid, &st, WNOHANG);
            if (r == helper_pid) {
                helper_status = st;
                return true;
            }
            return false;
        }, 2000);
        CHECK(exited);
        if (exited) {
            CHECK(WIFEXITED(helper_status) && WEXITSTATUS(helper_status) == 0);
        }
        fake.join_relay();

        std::lock_guard<std::mutex> lk(fake.mu);
        CHECK(fake.prompt_count_locked() == 3);
        CHECK(!fake.focus);
        CHECK(!fake.want_text);
        CHECK(!fake.phone_added);
        CHECK(fake.phone_remove_calls >= 1 && fake.removed_app_id == fake.app_id);
        CHECK(fake.streams.empty() || [&] {
            for (const auto& kv : fake.streams)
                if (kv.second.open) return false;
            return true;
        }());
        CHECK(fake.logs.find("stopped") != std::string::npos);
    }
    {
        // Verify clip_stop(7) and stream_close happened during shutdown.
        std::lock_guard<std::mutex> lk(fake.mu);
        bool stopped7 = false;
        for (uint32_t slot : fake.audio_stops)
            if (slot == 7) stopped7 = true;
        CHECK(stopped7);
        CHECK(fake.stream_close_calls >= 1);
    }

    // --- AC9/AC11 + unread-dot rules + shutdown during an active call: second load ----------
    {
        sleep_ms(200);
        FakeHost fake2;
        fake2.pkg_dir = pkg_dir;
        fake2.data_dir = data_dir;
        pengvin_host_api_t host2;
        fill_host(host2, fake2);
        fill_host_strings(host2, fake2);
        fill_host_callbacks(host2, fake2);
        pengvin_mod_callbacks_t cb2 = make_callbacks();
        CHECK(entry(&host2, &cb2));
        ModHandle mh2{handle, entry, cb2, &fake2};
        CHECK(wait_helper_ready(mh2, 8000));
        CHECK(mh2.open_app());
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lk(fake2.mu);
            return fake2.paint_count >= 1 && fake2.screen.size() == 512u * 1024u * 4u;
        }, 3000));
        mh2.tick();  // title script tick: polls phone.state and pumps game_notify

        auto count_cmd2 = [&](const std::function<bool(const vicord::JsonValue&)>& pred) {
            std::lock_guard<std::mutex> lk(fake2.mu);
            int n = 0;
            for (const auto& js : fake2.mod_commands) {
                bool ok = false;
                vicord::JsonValue v = vicord::JsonValue::parse(js, &ok);
                if (ok && v.is_object() && pred(v)) ++n;
            }
            return n;
        };
        auto mark_hist2 = [&]() {
            std::lock_guard<std::mutex> lk(fake2.mu);
            return fake2.mark_history;
        };
        auto last_mark2 = [&]() {
            std::lock_guard<std::mutex> lk(fake2.mu);
            return fake2.last_mark_flags;
        };
        auto toast_total2 = [&]() {
            std::lock_guard<std::mutex> lk(fake2.mu);
            return static_cast<int>(fake2.toasts.size());
        };
        auto inject2 = [&](const std::string& js) { return fake2.inject_json(js); };

        // Startup unread total (Alex 2 + Game Night 1 + #clips 2 = 5) sets the tile dot.
        const bool reached_home2 = wait_until([&] {
            return count_cmd2([](const vicord::JsonValue& v) {
                const std::string t = v.str("t");
                return (t == "open" && v.str("view") == "dms") || t == "refresh";
            }) > 0;
        }, 5000);
        CHECK(reached_home2);
        CHECK(wait_until([&] { return (last_mark2() & PENGVIN_PHONE_APP_MARK) != 0; }, 2500));
        sleep_ms(250);

        // Clear every unread conversation (Alex, Game Night, server #clips) so the helper sends
        // unread total 0 and the dot clears, before the demo's +3 s timed DM.
        const int channel_opens_before = count_cmd2([](const vicord::JsonValue& v) {
            return v.str("t") == "open" && v.str("view") == "channel";
        });
        const int dms_opens_before = count_cmd2([](const vicord::JsonValue& v) {
            return v.str("t") == "open" && v.str("view") == "dms";
        });
        mh2.press(PENGVIN_PHONE_DOWN);    // Friends pill -> Alex
        mh2.press(PENGVIN_PHONE_ACCEPT);
        CHECK(wait_until([&] {
            return count_cmd2([](const vicord::JsonValue& v) {
                return v.str("t") == "open" && v.str("view") == "channel";
            }) > channel_opens_before;
        }, 2000));
        sleep_ms(100);
        mh2.press(PENGVIN_PHONE_BACK);    // leave chat -> Home, sends open dms
        CHECK(wait_until([&] {
            return count_cmd2([](const vicord::JsonValue& v) {
                return v.str("t") == "open" && v.str("view") == "dms";
            }) > dms_opens_before;
        }, 2000));
        sleep_ms(120);
        mh2.press(PENGVIN_PHONE_DOWN);    // Alex row -> Game Night (group DM)
        mh2.press(PENGVIN_PHONE_ACCEPT);
        CHECK(wait_until([&] {
            return count_cmd2([](const vicord::JsonValue& v) {
                return v.str("t") == "open" && v.str("view") == "channel";
            }) > channel_opens_before + 1;
        }, 2000));
        sleep_ms(100);
        const int dms_opens_before2 = count_cmd2([](const vicord::JsonValue& v) {
            return v.str("t") == "open" && v.str("view") == "dms";
        });
        mh2.press(PENGVIN_PHONE_BACK);
        CHECK(wait_until([&] {
            return count_cmd2([](const vicord::JsonValue& v) {
                return v.str("t") == "open" && v.str("view") == "dms";
            }) > dms_opens_before2;
        }, 2000));
        sleep_ms(120);
        // Home -> server rail -> first server -> #clips (second focusable channel, unread 2).
        mh2.press(PENGVIN_PHONE_LEFT);
        mh2.press(PENGVIN_PHONE_DOWN);
        mh2.press(PENGVIN_PHONE_ACCEPT);
        CHECK(wait_until([&] {
            return count_cmd2([](const vicord::JsonValue& v) {
                return v.str("t") == "open" && v.str("view") == "guild";
            }) > 0;
        }, 2000));
        sleep_ms(200);
        mh2.press(PENGVIN_PHONE_DOWN);    // #general -> #clips
        mh2.press(PENGVIN_PHONE_ACCEPT);
        CHECK(wait_until([&] {
            return count_cmd2([](const vicord::JsonValue& v) {
                return v.str("t") == "open" && v.str("view") == "channel";
            }) > channel_opens_before + 2;
        }, 2000));
        const bool dot_cleared = wait_until([&] {
            std::lock_guard<std::mutex> lk(fake2.mu);
            return (fake2.last_mark_flags & PENGVIN_PHONE_APP_MARK) == 0 &&
                   !fake2.mark_history.empty() &&
                   (fake2.mark_history.back() & PENGVIN_PHONE_APP_MARK) == 0;
        }, 2500);
        CHECK(dot_cleared);
        const size_t marks_after_clear = mark_hist2().size();

        // AC7/AC8: an incoming call starts the title game call (native UI, no fallback
        // toast/chime) and must NOT latch the tile unread dot; declining in the in-app card
        // makes the helper go idle, which takes the game call back via calls.end.
        {
            auto chime_count2 = [&]() {
                std::lock_guard<std::mutex> lk(fake2.mu);
                int n = 0;
                for (const auto& p : fake2.audio_plays)
                    if (p.slot == 7) ++n;
                return n;
            };
            const int toasts_pre_call = toast_total2();
            const int chimes_pre_call = chime_count2();
            const int ends_pre_call = [&] {
                std::lock_guard<std::mutex> lk(fake2.mu);
                return fake2.calls_end_calls;
            }();
            CHECK(inject2("{\"t\":\"demo_incoming\",\"kind\":\"dm\"}"));
            CHECK(wait_until([&] {
                std::lock_guard<std::mutex> lk(fake2.mu);
                return fake2.game_calls.size() == 1 && fake2.calls_start_calls == 1;
            }, 4000));
            sleep_ms(300);
            auto hist = mark_hist2();
            CHECK(hist.size() == marks_after_clear);  // call does not touch the tile dot
            CHECK((last_mark2() & PENGVIN_PHONE_APP_MARK) == 0);
            CHECK(toast_total2() == toasts_pre_call);  // native call UI owns the ring
            CHECK(chime_count2() == chimes_pre_call);
            mh2.press(PENGVIN_PHONE_SECOND);  // decline the incoming call (incoming card)
            CHECK(fake2.wait_command([](const vicord::JsonValue& v) {
                return v.str("t") == "call_decline";
            }, 2000));
            CHECK(wait_until([&] {
                std::lock_guard<std::mutex> lk(fake2.mu);
                return fake2.calls_end_calls > ends_pre_call;
            }, 3000));
            sleep_ms(200);
        }

        // The demo's +3 s DM from Sam sets the dot again (dm notify / unread > 0).
        {
            const int chimes_before = [&] {
                std::lock_guard<std::mutex> lk(fake2.mu);
                int n = 0;
                for (const auto& p : fake2.audio_plays)
                    if (p.slot == 7) ++n;
                return n;
            }();
            const bool got_dm = wait_until([&] {
                std::lock_guard<std::mutex> lk(fake2.mu);
                bool got_toast = false;
                int chimes = 0;
                for (const auto& t : fake2.toasts)
                    if (t.first == "Sam: are you coming online tonight? :video_game:") got_toast = true;
                for (const auto& p : fake2.audio_plays)
                    if (p.slot == 7) ++chimes;
                return got_toast && chimes == chimes_before + 1;
            }, 5000);
            CHECK(got_dm);
            CHECK(wait_until([&] { return (last_mark2() & PENGVIN_PHONE_APP_MARK) != 0; }, 2000));
            CHECK(mark_hist2().size() > marks_after_clear);
            CHECK(toast_total2() == 1);
        }

        // AC9: shutdown while a native incoming call is connected: the game call is ended via
        // calls.end, the audio stream is closed, prompts are restored, input focus/want_text are
        // cleared, the helper exits 0 within 2 s and the tile is removed.
        {
            // #clips chat -> guild -> Home, then open Alex and let an incoming call ring.
            mh2.press(PENGVIN_PHONE_BACK);  // leave chat -> guild
            sleep_ms(150);
            mh2.press(PENGVIN_PHONE_BACK);  // guild -> Home
            sleep_ms(200);
            mh2.press(PENGVIN_PHONE_UP);    // home_sel_ 2 (Game Night) -> 1 (Alex)
            const int opens_before = count_cmd2([](const vicord::JsonValue& v) {
                return v.str("t") == "open" && v.str("view") == "channel";
            });
            mh2.press(PENGVIN_PHONE_ACCEPT);
            CHECK(wait_until([&] {
                return count_cmd2([](const vicord::JsonValue& v) {
                    return v.str("t") == "open" && v.str("view") == "channel";
                }) > opens_before;
            }, 2500));
            CHECK(wait_until([&] {
                std::lock_guard<std::mutex> lk(fake2.mu);
                return fake2.want_text && fake2.focus;
            }, 2000));
            sleep_ms(150);
            CHECK(inject2("{\"t\":\"demo_incoming\",\"kind\":\"dm\"}"));
            CHECK(wait_until([&] {
                std::lock_guard<std::mutex> lk(fake2.mu);
                return fake2.game_calls.size() == 2 && fake2.calls_start_calls == 2;
            }, 4000));
            FakeHost::GameCall active_call;
            CHECK(fake2.last_game_call(active_call));
            CHECK(active_call.id != 0 && active_call.name == "Alex");
            sleep_ms(150);
            // Answer on the title's own call UI -> call_answer; helper connects; PCM plays.
            CHECK(fake2.fire_call_news(active_call.id, PENGVIN_CALL_ANSWERED));
            CHECK(fake2.wait_command([](const vicord::JsonValue& v) {
                return v.str("t") == "call_answer";
            }, 2000));
            const bool streaming = wait_until([&] {
                std::lock_guard<std::mutex> lk(fake2.mu);
                return fake2.stream_open_calls >= 1 && fake2.stream_total_written > 0;
            }, 7000);
            CHECK(streaming);
            {
                std::lock_guard<std::mutex> lk(fake2.mu);
                CHECK(!fake2.streams.empty());
                bool any_open = false;
                for (const auto& kv : fake2.streams)
                    if (kv.second.open) any_open = true;
                CHECK(any_open);
                // Outgoing calls never reach calls.start: only the two incoming calls did.
                CHECK(fake2.calls_start_calls == 2);
            }
            const int closes_before_shutdown = [&] {
                std::lock_guard<std::mutex> lk(fake2.mu);
                return fake2.stream_close_calls;
            }();
            const int ends_before_shutdown = [&] {
                std::lock_guard<std::mutex> lk(fake2.mu);
                return fake2.calls_end_calls;
            }();
            pid_t helper2 = fake2.helper_pid_value();
            CHECK(helper2 > 0);
            int st2 = 0;
            CHECK(waitpid(helper2, &st2, WNOHANG) == 0);
            mh2.shutdown();  // joins worker, ends game call, closes stream/pipes, restores prompts
            {
                std::lock_guard<std::mutex> lk(fake2.mu);
                CHECK(fake2.stream_close_calls > closes_before_shutdown);
                bool any_open = false;
                for (const auto& kv : fake2.streams)
                    if (kv.second.open) any_open = true;
                CHECK(!any_open);
                // Shutdown ended the active title game call via calls.end.
                CHECK(fake2.calls_end_calls > ends_before_shutdown);
                bool ended_active = false;
                for (uint32_t id : fake2.game_call_ends)
                    if (id == active_call.id) ended_active = true;
                CHECK(ended_active);
                bool stopped7 = false;
                for (uint32_t slot : fake2.audio_stops)
                    if (slot == 7) stopped7 = true;
                CHECK(stopped7);
                CHECK(fake2.prompt_count_locked() == 3);
                CHECK(!fake2.focus);
                CHECK(!fake2.want_text);
                CHECK(fake2.phone_remove_calls >= 1 && !fake2.phone_added);
                CHECK(fake2.calls_start_calls == 2 && fake2.calls_end_calls == 2);
                CHECK(fake2.line_state_calls == 0 && fake2.inject_key_calls == 0);
                CHECK(fake2.phone_open_calls == 0 && fake2.phone_close_calls == 0);
                CHECK(fake2.phone_state_calls > 0);
                CHECK(fake2.saves_calls == 0);
            }
            bool exited2 = wait_until([&] {
                int st = 0;
                pid_t r = waitpid(helper2, &st, WNOHANG);
                if (r == helper2) {
                    st2 = st;
                    return true;
                }
                return false;
            }, 2000);
            CHECK(exited2);
            if (exited2) CHECK(WIFEXITED(st2) && WEXITSTATUS(st2) == 0);
            fake2.join_relay();
        }
    }

    dlclose(handle);

    if (g_failed == 0) {
        std::printf("entry_smoke: %d checks passed\n", g_checks);
        return 0;
    }
    std::fprintf(stderr, "entry_smoke: %d of %d checks failed\n", g_failed, g_checks);
    {
        std::lock_guard<std::mutex> lk(fake.mu);
        std::fprintf(stderr, "--- mod log ---\n%s", fake.logs.c_str());
    }
    return 1;
}
