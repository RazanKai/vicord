#include "game_prompt.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace {

// Verified GTA VI 1.0.2.1 title symbols (same RVAs/patterns as VISE's prompt path).
constexpr uint32_t kPromptLookupRva = 0x29E8D30u;
constexpr const char* kPromptLookupPattern = "56 48 83 EC 20 E8";
constexpr uint32_t kPromptSetTextRva = 0x508D30u;
constexpr const char* kPromptSetTextPattern = "48 85 C9 74 12 4D 85 C0 75 05 E9";
constexpr uint32_t kHudLockRva = 0x4B40u;
constexpr const char* kHudLockPattern = "41 57 41 56 56 57 55 53 48 83 EC 28 8B 69 1C";
constexpr uint32_t kHudUnlockRva = 0x4D9DAB0u;
constexpr const char* kHudUnlockPattern = "48 8B 01 FF 49 10 75 2A 49 B8 00 00 00 00 FF FF";
constexpr uint32_t kHudLockObjectRva = 0xAAD44E0u;

// HUD prompt natives (1.0.2.1 catalog).
constexpr uint64_t kPromptRegisterBegin = 0xA5AE6BE6FB06821Bull;
constexpr uint64_t kPromptSetType = 0x6406DC4E0B5A3BAFull;
constexpr uint64_t kPromptSetControlAction = 0x6B5F7DA74ACAD48Bull;
constexpr uint64_t kPromptSetStandardMode = 0x66888BE43399A986ull;
constexpr uint64_t kPromptEndRegistration = 0x5DD527460855D969ull;
constexpr uint64_t kPromptDelete = 0xB2EC30A6FF121772ull;
constexpr uint64_t kPromptIsValid = 0x22EA7656CB8B9604ull;
constexpr uint64_t kPromptSetVisible = 0x021F8A118EDEA533ull;
constexpr uint64_t kPromptSetEnabled = 0xC59CF2DE75F04B2Full;

// INPUT_FRONTEND_Y: the title's prompt glyph is controller Y / keyboard Tab.
constexpr uint64_t kControlActionFrontendY = 0x7C0162C0ull;
constexpr const char kPromptLabel[] = "Handsfree";

const pengvin_host_api_t* g_host = nullptr;
bool g_verified = false;
bool g_disabled = false;
bool g_warned = false;
bool g_created = false;
uint32_t g_handle = 0;
uint64_t g_lookup_fn = 0;
uint64_t g_set_text_fn = 0;
uint64_t g_lock_fn = 0;
uint64_t g_unlock_fn = 0;
uint64_t g_lock_object = 0;

void log_warn_once(const char* msg) noexcept {
    if (g_warned) return;
    g_warned = true;
    if (!g_host || !g_host->log) return;
    try {
        std::string line = "Vicord: native Handsfree prompt unavailable: ";
        line += msg ? msg : "title prompt API missing";
        pengvin_utf8_t view{reinterpret_cast<const uint8_t*>(line.data()), line.size()};
        g_host->log(g_host->ctx, PENGVIN_LOG_WARN, view);
    } catch (...) {
    }
}

void disable(const char* why) noexcept {
    g_disabled = true;
    log_warn_once(why);
}

int hex_digit(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool verify_pattern(const pengvin_host_api_t* host, uint32_t rva, const char* pattern,
                    std::string& error) noexcept {
    const uint64_t base = static_cast<uint64_t>(host->title_base);
    const uint64_t size = static_cast<uint64_t>(host->title_image_size);
    if (!host->memory.read) {
        error = "host memory read is missing";
        return false;
    }
    uint8_t bytes[32] = {};
    std::size_t n = 0;
    const char* p = pattern;
    while (p && *p) {
        while (*p == ' ') ++p;
        if (!*p) break;
        const int hi = hex_digit(p[0]);
        const int lo = hex_digit(p[1]);
        if (hi < 0 || lo < 0 || n >= sizeof(bytes)) {
            error = "bad pattern";
            return false;
        }
        bytes[n++] = static_cast<uint8_t>((hi << 4) | lo);
        p += 2;
    }
    if (n == 0 || static_cast<uint64_t>(rva) + n > size) {
        error = "symbol is outside the title image";
        return false;
    }
    uint8_t actual[32] = {};
    if (!host->memory.read(static_cast<uintptr_t>(base + rva), actual, n)) {
        error = "cannot read title symbol";
        return false;
    }
    if (std::memcmp(actual, bytes, n) != 0) {
        error = "title build mismatch at prompt symbol";
        return false;
    }
    return true;
}

bool verify_host() {
    const pengvin_host_api_t* host = g_host;
    if (!host) return false;
    if (!host->memory.read || !host->memory.call_win64 || !host->natives.invoke ||
        !host->natives.on_script_thread) {
        disable("host memory/natives API is missing");
        return false;
    }
    if (!host->title_base || !host->title_image_size) {
        disable("title image is unknown");
        return false;
    }
    std::string error;
    if (!verify_pattern(host, kPromptLookupRva, kPromptLookupPattern, error) ||
        !verify_pattern(host, kPromptSetTextRva, kPromptSetTextPattern, error) ||
        !verify_pattern(host, kHudLockRva, kHudLockPattern, error) ||
        !verify_pattern(host, kHudUnlockRva, kHudUnlockPattern, error)) {
        disable(error.c_str());
        return false;
    }
    const uint64_t base = static_cast<uint64_t>(host->title_base);
    const uint64_t size = static_cast<uint64_t>(host->title_image_size);
    if (static_cast<uint64_t>(kHudLockObjectRva) + 16u > size) {
        disable("title UI lock object is outside the title image");
        return false;
    }
    g_lookup_fn = base + kPromptLookupRva;
    g_set_text_fn = base + kPromptSetTextRva;
    g_lock_fn = base + kHudLockRva;
    g_unlock_fn = base + kHudUnlockRva;
    g_lock_object = base + kHudLockObjectRva;
    return true;
}

bool natives_usable(const pengvin_host_api_t* host) noexcept {
    return host && host->natives.invoke && host->natives.on_script_thread &&
           host->natives.on_script_thread();
}

bool native_call(const pengvin_host_api_t* host, uint64_t hash, const uint64_t* args,
                 std::size_t argc, uint64_t* results, std::size_t result_cap) noexcept {
    if (!host || !host->natives.invoke) return false;
    uint64_t local[4] = {};
    uint64_t* out = results ? results : local;
    const std::size_t cap = results ? result_cap : 4u;
    for (std::size_t i = 0; i < cap; ++i) out[i] = 0u;
    return host->natives.invoke(hash, args, argc, out, cap);
}

bool set_prompt_pair(const pengvin_host_api_t* host, uint64_t hash, uint32_t handle,
                     uint64_t value) noexcept {
    uint64_t args[2] = {handle, value};
    uint64_t results[4] = {};
    return native_call(host, hash, args, 2u, results, 4u);
}

bool raw_call(const pengvin_host_api_t* host, uint64_t fn, const uint64_t* args,
              std::size_t argc, uint64_t* out_rax = nullptr) noexcept {
    if (!host || !host->memory.call_win64 || fn == 0) return false;
    uint64_t rax = 0;
    uint32_t signal = 0;
    if (!host->memory.call_win64(static_cast<uintptr_t>(fn), args, argc, &rax, &signal)) {
        return false;
    }
    if (out_rax) *out_rax = rax;
    return true;
}

bool create_prompt() {
    const pengvin_host_api_t* host = g_host;
    if (!natives_usable(host)) return false;

    uint64_t results[4] = {};
    if (!native_call(host, kPromptRegisterBegin, nullptr, 0u, results, 4u)) {
        disable("prompt register begin failed");
        return false;
    }
    const uint32_t handle = static_cast<uint32_t>(results[0] & 0xFFFFFFFFull);
    if (handle == 0u) {
        disable("prompt register begin returned no handle");
        return false;
    }
    auto fail = [&](const char* why) -> bool {
        uint64_t del_args[1] = {static_cast<uint64_t>(handle)};
        uint64_t del_results[4] = {};
        (void)native_call(host, kPromptDelete, del_args, 1u, del_results, 4u);
        disable(why);
        return false;
    };

    // Types 7 and 17 are the title's own standard prompt path (as its "Leave" prompt): they
    // waive the input test/global hold and show with no world context.
    if (!set_prompt_pair(host, kPromptSetType, handle, 7u))
        return fail("prompt set type 7 failed");
    if (!set_prompt_pair(host, kPromptSetType, handle, 17u))
        return fail("prompt set type 17 failed");
    if (!set_prompt_pair(host, kPromptSetControlAction, handle, kControlActionFrontendY))
        return fail("prompt set control action failed");
    if (!set_prompt_pair(host, kPromptSetStandardMode, handle, 0u))
        return fail("prompt set standard mode failed");

    // Plain-string label through the title's own prompt lookup + setter under its UI lock.
    const uint64_t lock_args[1] = {g_lock_object};
    if (!raw_call(host, g_lock_fn, lock_args, 1u)) return fail("prompt lock failed");
    uint64_t prompt_ptr = 0u;
    const uint64_t lookup_args[1] = {static_cast<uint64_t>(handle)};
    const bool lookup_ok = raw_call(host, g_lookup_fn, lookup_args, 1u, &prompt_ptr) &&
                           prompt_ptr != 0u;
    bool text_ok = false;
    if (lookup_ok) {
        const uint64_t text_args[3] = {prompt_ptr, 0ull,
                                       static_cast<uint64_t>(reinterpret_cast<uintptr_t>(
                                           kPromptLabel))};
        text_ok = raw_call(host, g_set_text_fn, text_args, 3u);
    }
    (void)raw_call(host, g_unlock_fn, lock_args, 1u);
    if (!lookup_ok) return fail("prompt lookup failed");
    if (!text_ok) return fail("prompt plain label failed");

    const uint64_t end_args[1] = {static_cast<uint64_t>(handle)};
    uint64_t end_results[4] = {};
    if (!native_call(host, kPromptEndRegistration, end_args, 1u, end_results, 4u))
        return fail("prompt end registration failed");
    // Make sure the prompt is visible/enabled for this frame (same as the title's own prompts).
    (void)set_prompt_pair(host, kPromptSetVisible, handle, 1u);
    (void)set_prompt_pair(host, kPromptSetEnabled, handle, 1u);

    g_handle = handle;
    g_created = true;
    return true;
}

void delete_prompt() {
    const uint32_t handle = g_handle;
    g_handle = 0u;
    g_created = false;
    if (handle == 0u) return;
    const pengvin_host_api_t* host = g_host;
    if (!natives_usable(host)) return;
    uint64_t args[1] = {static_cast<uint64_t>(handle)};
    uint64_t results[4] = {};
    if (!native_call(host, kPromptDelete, args, 1u, results, 4u)) {
        disable("prompt delete failed");
    }
}

}  // namespace

bool game_prompt_init(const pengvin_host_api_t* host) {
    g_host = host;
    g_verified = false;
    g_disabled = false;
    g_warned = false;
    g_created = false;
    g_handle = 0u;
    g_lookup_fn = 0u;
    g_set_text_fn = 0u;
    g_lock_fn = 0u;
    g_unlock_fn = 0u;
    g_lock_object = 0u;
    return host != nullptr;
}

void game_prompt_tick(bool wanted) {
    if (!g_host || g_disabled) return;
    if (!g_verified) {
        if (!verify_host()) return;
        g_verified = true;
    }
    if (wanted) {
        if (!natives_usable(g_host)) return;
        if (g_created) {
            if (!g_host->natives.on_script_thread()) return;
            uint64_t args[1] = {static_cast<uint64_t>(g_handle)};
            uint64_t results[4] = {};
            if (!native_call(g_host, kPromptIsValid, args, 1u, results, 4u)) {
                disable("prompt validity check failed");
                return;
            }
            if ((results[0] & 0xFFu) == 0u) {
                // The title dropped the prompt (e.g. script/screen change): make it again.
                g_created = false;
                g_handle = 0u;
            }
        }
        if (!g_created) (void)create_prompt();
    } else if (g_created) {
        delete_prompt();
    }
}

void game_prompt_shutdown() {
    if (g_created) delete_prompt();
    g_host = nullptr;
    g_verified = false;
    g_created = false;
    g_handle = 0u;
}

bool game_prompt_visible() { return g_created && g_handle != 0u; }

uint32_t game_prompt_handle_for_tests() { return g_handle; }

void game_prompt_reset_for_tests() {
    g_host = nullptr;
    g_verified = false;
    g_disabled = false;
    g_warned = false;
    g_created = false;
    g_handle = 0u;
    g_lookup_fn = 0u;
    g_set_text_fn = 0u;
    g_lock_fn = 0u;
    g_unlock_fn = 0u;
    g_lock_object = 0u;
}
