// Unit tests for Vicord's native game notification port (game_notify.cpp).
//
// Ported game offsets/patterns in this test fixture come from VISE's GTA VI 1.0.2.1
// implementation (VISE/core/src/game_ui.cpp), which is MIT-licensed:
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
// No game and no PengVIn runtime are needed:
//  - picture_key_for_name is checked against the published GTA VI 1.0.2.1 keys.
//  - The text pool and the CText::Get detour callback are exercised with a fake original
//    trampoline; detour install success/failure is exercised through a fake detours API.
//  - Queue / dedup / expiry / capacity / shutdown are exercised against a fake FeedBackend.
//  - The real VISE NotificationList port is exercised end-to-end against a simulated game
//    image + VM heap + call_win64 stub (Message_Incoming sms rows, condensed call rows with
//    the NOTIFICATION_PHONE_ACCEPT badge, list growth, removal at expiry/shutdown, missing
//    provider and call-fault fallback).

#include "game_notify.hpp"
#include "game_prompt.hpp"
#include "pengvin_mod.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include <sys/mman.h>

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

extern "C" VICORD_MS_ABI void* vicord_asset_override(void* context, void* data,
                                                      uint64_t asset_key,
                                                      void* place) noexcept;
extern "C" VICORD_MS_ABI uint8_t vicord_picture_ready(const void* reference) noexcept;
extern "C" VICORD_MS_ABI void vicord_picture_size(float* out_size, uint64_t key) noexcept;

namespace game_notify {
namespace testing {
void publish_picture_for_tests(uint64_t key, uint32_t texture_hash, uint32_t width,
                               uint32_t height) noexcept;
}  // namespace testing
}  // namespace game_notify

namespace {

// ---------------------------------------------------------------------------
// Fake PengVIn host + guarded fake memory
// ---------------------------------------------------------------------------

struct FakeHost {
    struct Region {
        uintptr_t base;
        size_t size;
    };
    std::vector<Region> regions;
    bool read_ok = true;
    bool write_ok = true;

    std::string logs;
    int log_lines = 0;
    int warnings = 0;
    int toast_calls = 0;

    bool include_call_win64 = true;
    bool include_detours = true;
    uint32_t detour_result = PENGVIN_HOOK_OK;
    int detour_install_calls = 0;
    int detour_disable_calls = 0;
    int detour_remove_calls = 0;
    uint64_t detour_next_handle = 0x4242;
    uint64_t detour_last_disable_handle = 0;
    bool detour_last_disable_enabled = true;
    bool have_last_detour_desc = false;
    pengvin_detour_desc_t last_detour_desc{};
    struct DetourInstallRec {
        pengvin_detour_desc_t desc;
        uint64_t handle;
        uint32_t result;
    };
    std::vector<DetourInstallRec> detour_installs;
    std::vector<uint64_t> detour_disabled_handles;
    uintptr_t fail_detour_target = 0;
    uintptr_t image_base_for_detours = 0;
    uintptr_t fake_original = 0;
    uintptr_t fake_original_asset = 0;
    uintptr_t fake_original_ready = 0;
    uintptr_t fake_original_size = 0;
    uintptr_t tls_block = 0;
    std::function<bool(uintptr_t, const uint64_t*, size_t, uint64_t*, uint32_t*)> call_stub;
    int call_total = 0;

    bool include_memory_ext = true;
    bool run_guarded_ok = true;
    int run_guarded_calls = 0;

    bool include_natives = true;
    bool natives_on_script_thread = true;
    uint64_t fail_native_hash = 0;
    bool prompt_register_returns_zero = false;
    bool prompt_valid = true;
    uint64_t next_prompt_handle = 0x77AA;
    struct NativeCall {
        uint64_t hash;
        std::vector<uint64_t> args;
    };
    std::vector<NativeCall> native_calls;

    void add_region(uintptr_t base, size_t size) { regions.push_back({base, size}); }

    bool contains(uintptr_t addr, size_t len) const {
        if (len == 0) return true;
        for (const auto& r : regions) {
            if (addr >= r.base && addr - r.base <= r.size && len <= r.size - (addr - r.base))
                return true;
        }
        return false;
    }

    bool read(uintptr_t addr, uint8_t* out, size_t len) const {
        if (!read_ok || (!out && len != 0)) return false;
        if (!contains(addr, len)) return false;
        if (len) std::memcpy(out, reinterpret_cast<const void*>(addr), len);
        return true;
    }

    bool write(uintptr_t addr, const uint8_t* data, size_t len) {
        if (!write_ok || (!data && len != 0)) return false;
        if (!contains(addr, len)) return false;
        if (len) std::memcpy(reinterpret_cast<void*>(addr), data, len);
        return true;
    }

    template <typename T>
    T rd(uintptr_t addr) const {
        T v{};
        std::memcpy(&v, reinterpret_cast<const void*>(addr), sizeof(T));
        return v;
    }

    template <typename T>
    void wr(uintptr_t addr, T v) {
        std::memcpy(reinterpret_cast<void*>(addr), &v, sizeof(T));
    }
};

FakeHost* g_fake_host = nullptr;

bool f_mem_read(uintptr_t addr, uint8_t* out, size_t len) {
    return g_fake_host && g_fake_host->read(addr, out, len);
}

bool f_mem_write(uintptr_t addr, const uint8_t* data, size_t len) {
    return g_fake_host && g_fake_host->write(addr, data, len);
}

bool f_mem_is_readable(uintptr_t addr, size_t len) {
    return g_fake_host && g_fake_host->contains(addr, len);
}

uintptr_t f_title_tls_block() { return g_fake_host ? g_fake_host->tls_block : 0; }

bool f_call_win64(uintptr_t func, const uint64_t* args, size_t count, uint64_t* out_rax,
                  uint32_t* out_signal) {
    FakeHost* f = g_fake_host;
    if (!f || !f->call_stub) {
        if (out_signal) *out_signal = 1;
        return false;
    }
    ++f->call_total;
    return f->call_stub(func, args, count, out_rax, out_signal);
}

uint32_t f_detours_install(uintptr_t ctx, const pengvin_detour_desc_t* desc,
                           uint64_t* out_handle) {
    FakeHost* f = reinterpret_cast<FakeHost*>(ctx);
    if (!f || !desc) return PENGVIN_HOOK_INVALID;
    ++f->detour_install_calls;
    f->have_last_detour_desc = true;
    f->last_detour_desc = *desc;
    uint32_t result = PENGVIN_HOOK_OK;
    if (f->detour_result != PENGVIN_HOOK_OK) {
        result = f->detour_result;
    } else if (f->fail_detour_target != 0 && desc->target == f->fail_detour_target) {
        result = PENGVIN_HOOK_TAKEN;
    }
    uint64_t handle = 0;
    if (result == PENGVIN_HOOK_OK) {
        if (desc->out_original) {
            uintptr_t orig = 0;
            if (f->image_base_for_detours != 0 &&
                desc->target >= f->image_base_for_detours) {
                const uint64_t rva = desc->target - f->image_base_for_detours;
                if (rva == 0x4037A10u) orig = f->fake_original_asset;
                else if (rva == 0x13B8A20u) orig = f->fake_original_ready;
                else if (rva == 0x15BE960u) orig = f->fake_original_size;
            }
            if (orig == 0) orig = f->fake_original;
            *reinterpret_cast<uintptr_t*>(desc->out_original) = orig;
        }
        handle = f->detour_next_handle++;
        if (out_handle) *out_handle = handle;
    }
    f->detour_installs.push_back({*desc, handle, result});
    return result;
}

uint32_t f_detours_remove(uintptr_t ctx, uint64_t handle) {
    FakeHost* f = reinterpret_cast<FakeHost*>(ctx);
    if (!f) return PENGVIN_HOOK_INVALID;
    ++f->detour_remove_calls;
    (void)handle;
    return PENGVIN_HOOK_OK;
}

uint32_t f_detours_set_enabled(uintptr_t ctx, uint64_t handle, bool enabled) {
    FakeHost* f = reinterpret_cast<FakeHost*>(ctx);
    if (!f) return PENGVIN_HOOK_INVALID;
    ++f->detour_disable_calls;
    f->detour_last_disable_handle = handle;
    f->detour_last_disable_enabled = enabled;
    if (!enabled) f->detour_disabled_handles.push_back(handle);
    return PENGVIN_HOOK_OK;
}

bool f_run_guarded(uintptr_t, pengvin_guarded_fn func, uintptr_t arg, uint32_t* out_signal,
                   uintptr_t* out_addr) {
    FakeHost* f = g_fake_host;
    if (!f || !func || !f->run_guarded_ok) {
        if (out_signal) *out_signal = 11;
        if (out_addr) *out_addr = 0;
        return false;
    }
    ++f->run_guarded_calls;
    func(arg);
    return true;
}

bool f_natives_invoke(uint64_t hash, const uint64_t* args, size_t argc, uint64_t* results,
                      size_t result_cap) {
    FakeHost* f = g_fake_host;
    if (!f || !f->include_natives) return false;
    FakeHost::NativeCall rec;
    rec.hash = hash;
    if (args && argc != 0) rec.args.assign(args, args + argc);
    f->native_calls.push_back(rec);
    if (f->fail_native_hash != 0 && f->fail_native_hash == hash) return false;
    if (results && result_cap > 0) {
        const size_t n = result_cap < 4 ? result_cap : 4;
        for (size_t i = 0; i < n; ++i) results[i] = 0;
        if (hash == 0xA5AE6BE6FB06821Bull && !f->prompt_register_returns_zero) {
            results[0] = f->next_prompt_handle++;
        } else if (hash == 0x22EA7656CB8B9604ull) {  // UI_PROMPT_IS_VALID
            results[0] = f->prompt_valid ? 1u : 0u;
        }
    }
    return true;
}

bool f_natives_on_script_thread() {
    return g_fake_host ? g_fake_host->natives_on_script_thread : false;
}

void f_log(uintptr_t ctx, pengvin_log_level_t level, pengvin_utf8_t msg) {
    FakeHost* f = reinterpret_cast<FakeHost*>(ctx);
    if (!f) return;
    ++f->log_lines;
    if (level == PENGVIN_LOG_WARN) ++f->warnings;
    f->logs.append(reinterpret_cast<const char*>(msg.data), msg.len);
    f->logs.push_back('\n');
}

void f_toast(uintptr_t ctx, pengvin_utf8_t msg, uint32_t) {
    FakeHost* f = reinterpret_cast<FakeHost*>(ctx);
    if (f) ++f->toast_calls;
}

pengvin_host_api_t make_host(FakeHost& f) {
    pengvin_host_api_t host{};
    host.abi_version = PENGVIN_MOD_ABI_VERSION;
    host.size = sizeof(host);
    host.ctx = reinterpret_cast<uintptr_t>(&f);
    host.log = &f_log;
    host.toast = &f_toast;
    host.memory.read = &f_mem_read;
    host.memory.write = &f_mem_write;
    host.memory.is_readable = &f_mem_is_readable;
    host.memory.title_tls_block = &f_title_tls_block;
    if (f.include_call_win64) host.memory.call_win64 = &f_call_win64;
    if (f.include_detours) {
        host.detours.ctx = reinterpret_cast<uintptr_t>(&f);
        host.detours.install = &f_detours_install;
        host.detours.remove = &f_detours_remove;
        host.detours.set_enabled = &f_detours_set_enabled;
    }
    if (f.include_memory_ext) {
        host.memory_ext.ctx = reinterpret_cast<uintptr_t>(&f);
        host.memory_ext.run_guarded = &f_run_guarded;
    }
    if (f.include_natives) {
        host.natives.invoke = &f_natives_invoke;
        host.natives.on_script_thread = &f_natives_on_script_thread;
    }
    return host;
}

struct OriginalRecorder {
    int calls = 0;
    void* last_ctx = nullptr;
    uint32_t last_hash = 0;
    uint32_t last_flag = 0;
};
OriginalRecorder g_original;
const char* g_original_text = "original-text";

extern "C" VICORD_MS_ABI const uint8_t* fake_ctext_original(void* ctx, uint32_t hash,
                                                            uint32_t flag) {
    ++g_original.calls;
    g_original.last_ctx = ctx;
    g_original.last_hash = hash;
    g_original.last_flag = flag;
    return reinterpret_cast<const uint8_t*>(g_original_text);
}

// ---------------------------------------------------------------------------
// Fake clock
// ---------------------------------------------------------------------------

uint64_t g_now = 100000;

uint64_t fake_clock() { return g_now; }

// ---------------------------------------------------------------------------
// Fake feed backend for Engine state machine tests
// ---------------------------------------------------------------------------

struct FakeBackend : game_notify::FeedBackend {
    bool refresh_result = true;
    bool append_result = true;
    bool bound = true;
    bool faulted_flag = false;

    int begin_ticks = 0;
    int refresh_calls = 0;
    int append_calls = 0;
    int remove_calls = 0;
    int probe_calls = 0;
    int expiry_drops = 0;

    struct AppendRec {
        uint32_t uid;
        int kind;
        uint32_t header;
        uint32_t body;
    };
    struct RemoveRec {
        uint32_t uid;
        uint32_t header;
    };
    std::vector<AppendRec> appends;
    std::vector<RemoveRec> removes;
    int suppress_calls = 0;
    std::vector<uint32_t> suppress_hashes;

    void begin_tick() override { ++begin_ticks; }
    bool refresh() override {
        ++refresh_calls;
        return refresh_result;
    }
    bool append(uint32_t uid, int kind, uint32_t header_hash, uint32_t body_hash) override {
        ++append_calls;
        if (!append_result) return false;
        appends.push_back({uid, kind, header_hash, body_hash});
        return true;
    }
    bool remove(uint32_t uid, uint32_t header_hash) override {
        ++remove_calls;
        removes.push_back({uid, header_hash});
        return true;
    }
    void suppress_call_ended_rows(const uint32_t* hashes, std::size_t count) override {
        ++suppress_calls;
        suppress_hashes.assign(hashes, hashes + count);
    }
    bool provider_bound_any_thread() override {
        ++probe_calls;
        return bound;
    }
    bool faulted() const override { return faulted_flag; }
    void on_unpublished_expiry() override { ++expiry_drops; }
};

// ---------------------------------------------------------------------------
// Simulated GTA VI 1.0.2.1 image + VM heap + call_win64 for the real backend
// ---------------------------------------------------------------------------

uint8_t* mmap_anon(size_t size) {
    void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
}

struct Pat {
    uint32_t rva;
    const char* pattern;
};

const Pat kPats[] = {
    {0x4B40u, "41 57 41 56 56 57 55 53 48 83 EC 28 8B 69 1C"},
    {0x4D9DAB0u, "48 8B 01 FF 49 10 75 2A 49 B8 00 00 00 00 FF FF"},
    // Prompt manager direct symbols (VISE prompt_symbols).
    {0x29E8D30u, "56 48 83 EC 20 E8"},
    {0x508D30u, "48 85 C9 74 12 4D 85 C0 75 05 E9"},
    {0x1517F10u, "56 57 53 48 83 EC 30 48 89 CE E8"},
    {0x44D1310u, "56 57 53 48 83 EC 60 48 8D 54 24 20 48 C7 02 00 00 00 00 E8"},
    {0x5E526E0u,
     "41 56 56 57 53 48 83 EC 68 89 D6 48 8D 54 24 28 48 C7 02 00 00 00 00"},
    {0x7CD470u, "56 57 53 48 83 EC 30 48 8D 5C 24 28 48 89 CE 48 89 D7"},
    {0x3DFDBB0u, "4C 8B 49 20 48 89 C8 45 8B 51 6C 41 F6 C2 1C 74 50"},
    {0xAEB590u, "56 48 83 EC 20 85 D2 89 CE 0F 44 D1 4C 89 C1 E8"},
    {0x1540FD0u, "56 48 83 EC 30 85 C9 0F 84 8D 00 00 00 89 CE"},
    {0x1A1B1D8u, "8B 05 6A 97 40 08 4C 8B 35 6B 97 40 08"},
    // Picture registration symbols (VISE picture_symbols + hud.allocate).
    {0x34BEB0u, "41 57 41 56 41 55 41 54 56 57 55 53 48 83 EC 68"},
    {0x1D5A370u, "56 48 83 EC 20 48 89 CE E8"},
    {0x1D5A370u + 0x2Eu, "48 89 46 20 89 46 28 48 89 46 30 89 46 38"},
    {0x5C061F0u,
     "56 57 53 48 83 EC 30 48 89 CF 89 54 24 24 4C 89 C6 48 83 C1 20 31 DB 0F B7 47 28"},
    {0x5C061F0u + 0x2Bu, "48 83 C7 30 4C 8D 44 24 28 89 DA 48 89 F9 49 89 30"},
    {0x1D5A3E0u, "41 57 41 56 56 57 55 53 48 83 EC 28 48 89 CF 48 8B 09"},
    {0x1D5A310u, "44 8B 91 98 00 00 00 49 89 D0 48 89 D0 31 D2"},
    {0x503F4F0u, "41 56 56 57 53 48 83 EC 28 89 D6 89 CF E8"},
    {0x25EFAF0u, "41 56 56 57 53 48 83 EC 28 48 8B 01 48 89 CF"},
    {0x4FB0380u, "56 48 83 EC 20 66 B8 FF FF 66 F0 0F C1 41 46"},
    {0x4F97130u, "BA 10 00 00 00 E9"},
};

void write_pattern(uint8_t* image, uint32_t rva, const char* pattern) {
    uint8_t* out = image + rva;
    const char* p = pattern;
    size_t n = 0;
    while (*p) {
        while (*p == ' ') ++p;
        if (!*p) break;
        if (p[0] == '?' && p[1] == '?') {
            out[n++] = 0;
            p += 2;
            continue;
        }
        const auto hex = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return 0;
        };
        out[n++] = static_cast<uint8_t>((hex(p[0]) << 4) | hex(p[1]));
        p += 2;
    }
}

constexpr uint32_t kRvaLock = 0x4B40u;
constexpr uint32_t kRvaUnlock = 0x4D9DAB0u;
constexpr uint32_t kRvaLockObject = 0xAAD44E0u;
constexpr uint32_t kRvaPromptLookup = 0x29E8D30u;
constexpr uint32_t kRvaPromptSetText = 0x508D30u;
constexpr uint32_t kRvaBindingTable = 0x9E24948u;
constexpr uint32_t kRvaResolveBinding = 0x1540FD0u;
constexpr uint32_t kRvaYoungBase = 0xABCE178u;
constexpr uint32_t kRvaOldBase = 0xABCE1E8u;
constexpr uint32_t kRvaCards = 0xABCE1F8u;
constexpr uint32_t kRvaNotifyField = 0x1517F10u;
constexpr uint32_t kRvaNotifyAppended = 0x44D1310u;
constexpr uint32_t kRvaNotifyRemoved = 0x5E526E0u;
constexpr uint32_t kRvaNew = 0x7CD470u;
constexpr uint32_t kRvaArrayStore = 0x3DFDBB0u;
constexpr uint32_t kRvaNewArray = 0xAEB590u;

constexpr uint32_t kRvaPictureStore = 0xAB42E88u;
constexpr uint32_t kRvaPictureStoreVtable = 0x61CF7C0u;
constexpr uint32_t kRvaHudAllocate = 0x4F97130u;
constexpr uint32_t kRvaPictureMakeDictionary = 0x1D5A370u;
constexpr uint32_t kRvaPictureAddTexture = 0x5C061F0u;
constexpr uint32_t kRvaPictureRegisterDictionary = 0x1D5A3E0u;
constexpr uint32_t kRvaPictureKeyExists = 0x1D5A310u;
constexpr uint32_t kRvaPictureSlotHolders = 0x503F4F0u;
constexpr uint32_t kRvaPictureRemoveSlot = 0x25EFAF0u;
constexpr uint32_t kRvaPictureReleaseTexture = 0x4FB0380u;
constexpr uint32_t kRvaFakeDictDtor = 0x600000u;
constexpr uint32_t kRvaPictureCreateTexture = 0x34BEB0u;
constexpr uint32_t kRvaPictureStoreLookup = 0x1A2FED0u;
constexpr uint32_t kRvaAssetOverride = 0x4037A10u;
constexpr uint32_t kRvaPictureReady = 0x13B8A20u;
constexpr uint32_t kRvaPictureSize = 0x15BE960u;
constexpr uint64_t kStockWallpaperKey = 0xC58E8A5D46542B25ull;
constexpr uint64_t kStockBlurredWallpaperKey = 0x54F160E4511CF7A3ull;

struct OverrideOriginalRec {
    int asset_calls = 0;
    void* last_asset_context = nullptr;
    void* last_asset_data = nullptr;
    uint64_t last_asset_key = 0;
    void* last_asset_place = nullptr;
    int ready_calls = 0;
    const void* last_ready_reference = nullptr;
    int size_calls = 0;
    uint64_t last_size_key = 0;
};
OverrideOriginalRec g_override_orig;

extern "C" VICORD_MS_ABI void* fake_asset_override_original(void* context, void* data,
                                                             uint64_t key, void* place) {
    ++g_override_orig.asset_calls;
    g_override_orig.last_asset_context = context;
    g_override_orig.last_asset_data = data;
    g_override_orig.last_asset_key = key;
    g_override_orig.last_asset_place = place;
    return reinterpret_cast<void*>(static_cast<uintptr_t>(0x7777));
}

extern "C" VICORD_MS_ABI uint8_t fake_picture_ready_original(const void* reference) {
    ++g_override_orig.ready_calls;
    g_override_orig.last_ready_reference = reference;
    return 7u;
}

extern "C" VICORD_MS_ABI void fake_picture_size_original(float* out_size, uint64_t key) {
    ++g_override_orig.size_calls;
    g_override_orig.last_size_key = key;
    if (out_size) {
        out_size[0] = 9.0f;
        out_size[1] = 8.0f;
    }
}

constexpr uint64_t kPromptRegisterBegin = 0xA5AE6BE6FB06821Bull;
constexpr uint64_t kPromptSetType = 0x6406DC4E0B5A3BAFull;
constexpr uint64_t kPromptSetControlAction = 0x6B5F7DA74ACAD48Bull;
constexpr uint64_t kPromptSetStandardMode = 0x66888BE43399A986ull;
constexpr uint64_t kPromptSetAttribute = 0x1D1E7FC0A9F1892Aull;
constexpr uint64_t kPromptEndRegistration = 0x5DD527460855D969ull;
constexpr uint64_t kPromptDelete = 0xB2EC30A6FF121772ull;
constexpr uint64_t kPromptActionPhone = 0x4CF871D0ull;

struct CreateTextureRec {
    int calls = 0;
    uint64_t a0 = 0;
    uint8_t desc[16] = {};
    uint32_t a2 = 0;
    uint32_t a3 = 0;
    uint8_t source[40] = {};
    uint32_t a5 = 0;
    uint8_t a6 = 0;
    uint8_t extra[0x30] = {};
    uint64_t a8 = 0;
    void* a9 = nullptr;
};
CreateTextureRec g_create_tex;
std::vector<uint8_t> g_create_tex_pixels;
bool g_create_texture_fail = false;
bool g_create_texture_null_result = false;

struct FakeGame;
FakeGame* g_active_game = nullptr;

extern "C" VICORD_MS_ABI void* fake_create_texture_impl(uint64_t a0, const void* a1, uint32_t a2,
                                                        uint32_t a3, const void* a4, uint32_t a5,
                                                        uint8_t a6, void* a7, uint64_t a8,
                                                        void* a9);
extern "C" VICORD_MS_ABI void* fake_store_lookup_impl(void* renderer, uint32_t flags,
                                                       uint64_t key, uint32_t hash,
                                                       const void* rect);

constexpr uint32_t kProviderName = 0x82EA56E5u;
constexpr uint32_t kProviderClassHash = 0x16978FA7u;
constexpr uint32_t kWrapperClassHash = 0x3300F2B0u;
constexpr uint32_t kListClassHash = 0x847B8FC4u;
constexpr uint32_t kMsgClassHash = 0x4C7E4923u;
constexpr uint32_t kBodyClassHash = 0xCC2E90B3u;
constexpr uint32_t kIncomingMessage = 0xA71D97B9u;
constexpr uint32_t kCondensedMessage = 0xE6C53148u;
constexpr uint32_t kBodyText = 0xEE5CC3BDu;
constexpr uint64_t kAcceptBadgeKey = 0xA7895FE56D4456E3ull;

struct FakeGame {
    FakeHost* host = nullptr;
    uint8_t* image = nullptr;
    size_t image_size = 0xB000000u;
    uint8_t* heap = nullptr;
    size_t heap_size = 0x400000u;
    uint8_t* cards = nullptr;
    size_t cards_size = 0x8000u;
    uintptr_t heap_next = 0;

    uint64_t program = 0;
    uint64_t provider_class = 0;
    uint64_t msg_class = 0;
    uint64_t body_class = 0;
    uint64_t wrapper_class = 0;
    uint64_t list_class = 0;
    uint64_t tls = 0;
    uint64_t context = 0;
    uint64_t thread_obj = 0;
    uint64_t provider = 0;
    uint64_t list_obj = 0;
    uint64_t storage0 = 0;
    uint64_t binding = 0;
    uint32_t thread_id = 0x1234u;
    uint32_t provider_handle = 0xB00006F2u;

    bool lock_faults = false;
    bool provider_missing = false;
    bool registry_empty = false;
    bool resolved_object_ok = true;

    int lock_calls = 0;
    int unlock_calls = 0;
    int prompt_lookup_calls = 0;
    int prompt_set_text_calls = 0;
    std::string last_prompt_text;
    int new_calls = 0;
    int array_store_calls = 0;
    int new_array_calls = 0;
    int resolve_calls = 0;
    int unknown_calls = 0;
    std::vector<uint64_t> field_calls;
    std::vector<uint64_t> appended_calls;
    std::vector<std::pair<uint64_t, uint32_t>> removed_calls;

    // Picture registration simulation.
    bool allocate_returns_null = false;
    bool add_texture_result = true;
    bool register_dictionary_fails = false;
    std::unordered_set<uint64_t> existing_picture_keys;
    uint32_t slot_holders_result = 1;
    uint32_t next_picture_slot = 7;
    uint64_t dict_vtable = 0;
    int allocate_calls = 0;
    int make_dict_calls = 0;
    int add_texture_calls = 0;
    int register_dict_calls = 0;
    int key_exists_calls = 0;
    int release_texture_calls = 0;
    int slot_holders_calls = 0;
    int remove_slot_calls = 0;
    int dict_dtor_calls = 0;
    uint64_t last_alloc_size = 0;
    uint64_t last_key_exists_store = 0;
    uint64_t last_key_exists_key = 0;
    uint64_t last_add_dict = 0;
    uint64_t last_add_hash = 0;
    uint64_t last_add_texture = 0;
    uint64_t last_reg_store_ptr = 0;
    uint64_t last_reg_slot_ptr = 0;
    uint64_t last_reg_store_initial = 0;
    uint64_t last_reg_slot_initial = 0;
    uint64_t last_reg_key = 0;
    uint64_t last_reg_dict = 0;
    uint32_t last_reg_slot_written = 0;
    uint64_t last_release_texture = 0;
    uint64_t last_slot_holders_store = 0;
    uint32_t last_slot_holders_slot = 0;
    uint64_t last_remove_store_ptr = 0;
    uint64_t last_remove_store_value = 0;
    uint32_t last_remove_slot = 0;
    uint64_t last_dtor_dict = 0;
    int last_dtor_arg = 0;

    // Asset override simulation.
    int store_lookup_calls = 0;
    void* last_store_renderer = nullptr;
    uint32_t last_store_flags = 0;
    uint64_t last_store_key = 0;
    uint32_t last_store_hash = 0;
    uint8_t last_store_rect[16] = {};
    void* store_lookup_result = nullptr;

    bool ok() const { return image && heap && cards; }

    void destroy() {
        if (g_active_game == this) g_active_game = nullptr;
        if (image && image != MAP_FAILED) munmap(image, image_size);
        if (heap && heap != MAP_FAILED) munmap(heap, heap_size);
        if (cards && cards != MAP_FAILED) munmap(cards, cards_size);
        image = nullptr;
        heap = nullptr;
        cards = nullptr;
    }

    uint64_t bump(size_t size) {
        heap_next = (heap_next + 7u) & ~uintptr_t{7u};
        const uint64_t at = heap_next;
        heap_next += size + 8u;
        return at;
    }

    void make_descriptor(uint64_t klass, uint32_t type, uint16_t size) {
        host->wr<uint32_t>(klass + 0x18u, type);
        host->wr<uint32_t>(klass + 0x6Cu, 0u);
        host->wr<uint16_t>(klass + 0x70u, size);
    }

    uint32_t binding_hash(uint32_t name) {
        uint32_t h = name;
        h = (h ^ (h >> 16u)) * 0x85EBCA6Bu;
        h = (h ^ (h >> 13u)) * 0xC2B2AE35u;
        h ^= h >> 16u;
        return h;
    }

    bool setup(FakeHost& fh, bool with_provider = true) {
        host = &fh;
        fh.regions.clear();
        fh.tls_block = 0;
        fh.logs.clear();
        fh.log_lines = 0;
        fh.warnings = 0;
        fh.call_total = 0;
        fh.read_ok = true;
        fh.write_ok = true;
        fh.include_call_win64 = true;
        fh.include_detours = true;
        fh.detour_result = PENGVIN_HOOK_OK;
        fh.detour_install_calls = 0;
        fh.detour_disable_calls = 0;
        fh.detour_remove_calls = 0;
        fh.detour_next_handle = 0x4242;
        fh.detour_last_disable_handle = 0;
        fh.detour_last_disable_enabled = true;
        fh.have_last_detour_desc = false;
        fh.last_detour_desc = pengvin_detour_desc_t{};
        fh.detour_installs.clear();
        fh.detour_disabled_handles.clear();
        fh.fail_detour_target = 0;
        fh.image_base_for_detours = 0;
        fh.fake_original = 0;
        fh.fake_original_asset = reinterpret_cast<uintptr_t>(&fake_asset_override_original);
        fh.fake_original_ready = reinterpret_cast<uintptr_t>(&fake_picture_ready_original);
        fh.fake_original_size = reinterpret_cast<uintptr_t>(&fake_picture_size_original);
        g_override_orig = OverrideOriginalRec{};
        fh.include_memory_ext = true;
        fh.run_guarded_ok = true;
        fh.run_guarded_calls = 0;
        fh.include_natives = true;
        fh.natives_on_script_thread = true;
        fh.fail_native_hash = 0;
        fh.prompt_register_returns_zero = false;
        fh.prompt_valid = true;
        fh.next_prompt_handle = 0x77AA;
        fh.native_calls.clear();

        g_create_tex = CreateTextureRec{};
        g_create_texture_fail = false;
        g_create_texture_null_result = false;

        image = mmap_anon(image_size);
        heap = mmap_anon(heap_size);
        cards = mmap_anon(cards_size);
        if (!ok()) return false;
        g_active_game = this;
        fh.add_region(reinterpret_cast<uintptr_t>(image), image_size);
        fh.add_region(reinterpret_cast<uintptr_t>(heap), heap_size);
        fh.add_region(reinterpret_cast<uintptr_t>(cards), cards_size);
        heap_next = reinterpret_cast<uintptr_t>(heap) + 0x3B0000u;
        const uint64_t image_base = reinterpret_cast<uintptr_t>(image);
        const uint64_t heap_base = reinterpret_cast<uintptr_t>(heap);
        fh.image_base_for_detours = image_base;

        for (const auto& pat : kPats) write_pattern(image, pat.rva, pat.pattern);
        // Raw ms_abi trampoline for the picture store lookup (0x1A2FED0).
        {
            uint8_t* at = image + kRvaPictureStoreLookup;
            at[0] = 0x48;
            at[1] = 0xB8;
            const uintptr_t target = reinterpret_cast<uintptr_t>(&fake_store_lookup_impl);
            std::memcpy(at + 2, &target, sizeof(target));
            at[10] = 0xFF;
            at[11] = 0xE0;  // jmp rax
        }
        // CText-like trampoline after CText::Get's 16-byte-equivalent prologue at create_texture.
        {
            uint8_t* at = image + kRvaPictureCreateTexture + 16u;
            static const uint8_t code_prefix[] = {
                0x48, 0x81, 0xC4, 0x68, 0x00, 0x00, 0x00,  // add rsp, 0x68
                0x5B, 0x5D, 0x5F, 0x5E,                    // pop rbx/rbp/rdi/rsi
                0x41, 0x5C, 0x41, 0x5D, 0x41, 0x5E, 0x41, 0x5F,  // pop r12-r15
                0x48, 0xB8,                                // movabs rax, imm64
            };
            std::memcpy(at, code_prefix, sizeof(code_prefix));
            const uintptr_t target = reinterpret_cast<uintptr_t>(&fake_create_texture_impl);
            std::memcpy(at + sizeof(code_prefix), &target, sizeof(target));
            at[sizeof(code_prefix) + 8] = 0xFF;
            at[sizeof(code_prefix) + 9] = 0xE0;  // jmp rax
        }
        host->wr<uint64_t>(image_base + kRvaPictureStore,
                           image_base + kRvaPictureStoreVtable);
        dict_vtable = bump(0x10u);
        host->wr<uint64_t>(dict_vtable, image_base + kRvaFakeDictDtor);

        program = heap_base;
        provider_class = program + 0x3A0260u;
        msg_class = program + 0x385498u;
        body_class = program + 0x36DD88u;
        wrapper_class = bump(0x100u);
        list_class = bump(0x100u);
        make_descriptor(provider_class, kProviderClassHash, 0x28u);
        host->wr<uint64_t>(provider_class + 0x50u, program);
        make_descriptor(msg_class, kMsgClassHash, 0x68u);
        make_descriptor(body_class, kBodyClassHash, 0x58u);
        make_descriptor(wrapper_class, kWrapperClassHash, 0x10u);
        make_descriptor(list_class, kListClassHash, 0x18u);

        tls = bump(0x20u);
        context = bump(0x20u);
        thread_obj = bump(0x400u);
        host->wr<uint64_t>(tls + 0x1478u, context);
        host->wr<uint64_t>(context + 0x08u, thread_obj);
        host->wr<uint32_t>(thread_obj + 0x348u, thread_id);
        fh.tls_block = tls;

        host->wr<uint64_t>(image_base + kRvaYoungBase, heap_base + 0x300000u);
        host->wr<uint64_t>(image_base + kRvaOldBase, heap_base);
        host->wr<uint64_t>(image_base + kRvaCards, reinterpret_cast<uintptr_t>(cards));

        const uint32_t groups = 16u;
        const uint64_t table = bump(static_cast<size_t>(groups) * 0x190u);
        host->wr<uint32_t>(image_base + kRvaBindingTable, groups);
        host->wr<uint64_t>(image_base + kRvaBindingTable + 8u, table);
        if (!with_provider || provider_missing) {
            if (!with_provider || registry_empty) {
                host->wr<uint32_t>(image_base + kRvaBindingTable, 0u);
            }
        } else {
            binding = bump(0x500u);
            host->wr<uint32_t>(binding + 0x4C0u, provider_handle);
            host->wr<uint32_t>(binding + 0x4C4u, thread_id);
            host->wr<uint32_t>(binding + 0x4C8u, kProviderClassHash);
            const uint32_t h = binding_hash(kProviderName);
            const uint32_t index = (h >> 7u) & (groups - 1u);
            const uint64_t group = table + static_cast<uint64_t>(index) * 0x190u;
            const uint64_t entry = group + 0x10u;
            host->wr<uint8_t>(group, static_cast<uint8_t>(h & 0x7Fu));
            host->wr<uint32_t>(entry, kProviderName);
            host->wr<uint64_t>(entry + 8u, binding);

            provider = bump(0x80u);
            host->wr<uint64_t>(provider, provider_class);
            list_obj = bump(0x40u);
            host->wr<uint64_t>(list_obj, list_class);
            storage0 = bump(0x40u);
            host->wr<uint32_t>(storage0 + 8u, 0u);
            host->wr<uint32_t>(storage0 + 0xCu, 0u);
            host->wr<uint64_t>(storage0 + 0x20u, wrapper_class);
            host->wr<uint64_t>(list_obj + 8u, storage0);
            host->wr<uint32_t>(list_obj + 0x10u, 0u);
            host->wr<uint32_t>(list_obj + 0x14u, 0u);
            host->wr<uint64_t>(provider + 0x28u, list_obj);
        }

        fh.call_stub = [this](uintptr_t func, const uint64_t* args, size_t,
                              uint64_t* out_rax, uint32_t* out_signal) {
            return dispatch(func, args, out_rax, out_signal);
        };
        return true;
    }

    bool dispatch(uintptr_t func, const uint64_t* args, uint64_t* out_rax,
                  uint32_t* out_signal) {
        const uint64_t base = reinterpret_cast<uintptr_t>(image);
        if (func < base || func - base >= image_size) {
            ++unknown_calls;
            if (out_signal) *out_signal = 1;
            return false;
        }
        const uint32_t rva = static_cast<uint32_t>(func - base);
        switch (rva) {
            case kRvaLock:
                ++lock_calls;
                if (lock_faults) {
                    if (out_signal) *out_signal = 2;
                    return false;
                }
                return true;
            case kRvaUnlock:
                ++unlock_calls;
                return true;
            case kRvaPromptLookup:
                ++prompt_lookup_calls;
                if (out_rax) *out_rax = 0x720000u + (args[0] & 0xFFFFu);
                return true;
            case kRvaPromptSetText:
                ++prompt_set_text_calls;
                if (args[2] != 0) {
                    last_prompt_text =
                        reinterpret_cast<const char*>(static_cast<uintptr_t>(args[2]));
                }
                return true;
            case kRvaNotifyField:
                field_calls.push_back(args[0]);
                return true;
            case kRvaNotifyAppended:
                appended_calls.push_back(args[0]);
                return true;
            case kRvaNotifyRemoved:
                removed_calls.push_back({args[0], static_cast<uint32_t>(args[1])});
                return true;
            case kRvaNew: {
                ++new_calls;
                const uint64_t obj = bump(0x80u);
                host->wr<uint64_t>(obj, args[1]);
                *reinterpret_cast<uint64_t*>(static_cast<uintptr_t>(args[0])) = obj;
                return true;
            }
            case kRvaArrayStore: {
                ++array_store_calls;
                host->wr<uint64_t>(args[0] + 0x28u + args[1] * 8u, args[2]);
                return true;
            }
            case kRvaNewArray: {
                ++new_array_calls;
                const uint32_t capacity = static_cast<uint32_t>(args[1]);
                const uint64_t storage = bump(0x30u + static_cast<size_t>(capacity) * 8u);
                host->wr<uint32_t>(storage + 8u, static_cast<uint32_t>(args[0]));
                host->wr<uint32_t>(storage + 0xCu, capacity);
                host->wr<uint64_t>(storage + 0x20u, args[2]);
                if (out_rax) *out_rax = storage;
                return true;
            }
            case kRvaResolveBinding: {
                ++resolve_calls;
                if (out_rax)
                    *out_rax = (resolved_object_ok && args[0] == provider_handle) ? provider : 0;
                return true;
            }
            case kRvaHudAllocate: {
                ++allocate_calls;
                last_alloc_size = args[0];
                if (allocate_returns_null) {
                    if (out_rax) *out_rax = 0;
                    return true;
                }
                const uint64_t dict = bump(static_cast<size_t>(args[0] < 0x40u ? 0x40u : args[0]));
                std::memset(reinterpret_cast<void*>(static_cast<uintptr_t>(dict)), 0,
                            static_cast<size_t>(args[0] < 0x40u ? 0x40u : args[0]));
                if (out_rax) *out_rax = dict;
                return true;
            }
            case kRvaPictureMakeDictionary: {
                ++make_dict_calls;
                const uint64_t dict = args[0];
                host->wr<uint64_t>(dict, dict_vtable);
                host->wr<uint32_t>(dict + 0x18u, 1u);
                return true;
            }
            case kRvaFakeDictDtor: {
                ++dict_dtor_calls;
                last_dtor_dict = args[0];
                last_dtor_arg = static_cast<int>(args[1]);
                return true;
            }
            case kRvaPictureAddTexture: {
                ++add_texture_calls;
                last_add_dict = args[0];
                last_add_hash = args[1];
                last_add_texture = args[2];
                if (out_rax) *out_rax = add_texture_result ? 1u : 0u;
                return true;
            }
            case kRvaPictureRegisterDictionary: {
                ++register_dict_calls;
                last_reg_store_ptr = args[0];
                last_reg_slot_ptr = args[1];
                last_reg_store_initial = host->rd<uint64_t>(static_cast<uintptr_t>(args[0]));
                last_reg_slot_initial = host->rd<uint32_t>(static_cast<uintptr_t>(args[1]));
                last_reg_key = args[2];
                last_reg_dict = args[3];
                if (!register_dictionary_fails) {
                    const uint32_t slot = next_picture_slot++;
                    host->wr<uint32_t>(static_cast<uintptr_t>(args[1]), slot);
                    last_reg_slot_written = slot;
                    existing_picture_keys.insert(args[2]);
                }
                return true;
            }
            case kRvaPictureKeyExists: {
                ++key_exists_calls;
                last_key_exists_store = args[0];
                last_key_exists_key = args[1];
                if (out_rax)
                    *out_rax = existing_picture_keys.count(args[1]) != 0u ? 1u : 0u;
                return true;
            }
            case kRvaPictureSlotHolders: {
                ++slot_holders_calls;
                last_slot_holders_store = args[0];
                last_slot_holders_slot = static_cast<uint32_t>(args[1]);
                if (out_rax) *out_rax = slot_holders_result;
                return true;
            }
            case kRvaPictureRemoveSlot: {
                ++remove_slot_calls;
                last_remove_store_ptr = args[0];
                last_remove_store_value =
                    host->rd<uint64_t>(static_cast<uintptr_t>(args[0]));
                last_remove_slot = static_cast<uint32_t>(args[1]);
                return true;
            }
            case kRvaPictureReleaseTexture: {
                ++release_texture_calls;
                last_release_texture = args[0];
                return true;
            }
            default:
                ++unknown_calls;
                if (out_signal) *out_signal = 3;
                return false;
        }
    }

    uint32_t list_count() const {
        return list_obj ? host->rd<uint32_t>(list_obj + 0x10u) : 0u;
    }
    uint64_t list_storage() const { return host->rd<uint64_t>(list_obj + 8u); }
    uint64_t element(uint32_t index) const {
        return host->rd<uint64_t>(list_storage() + 0x28u + static_cast<uint64_t>(index) * 8u);
    }
};

extern "C" VICORD_MS_ABI void* fake_store_lookup_impl(void* renderer, uint32_t flags,
                                                       uint64_t key, uint32_t hash,
                                                       const void* rect) {
    FakeGame* g = g_active_game;
    if (!g) return nullptr;
    ++g->store_lookup_calls;
    g->last_store_renderer = renderer;
    g->last_store_flags = flags;
    g->last_store_key = key;
    g->last_store_hash = hash;
    if (rect) std::memcpy(g->last_store_rect, rect, 16);
    return g->store_lookup_result;
}

extern "C" VICORD_MS_ABI void* fake_create_texture_impl(uint64_t a0, const void* a1, uint32_t a2,
                                                        uint32_t a3, const void* a4, uint32_t a5,
                                                        uint8_t a6, void* a7, uint64_t a8,
                                                        void* a9) {
    ++g_create_tex.calls;
    g_create_tex.a0 = a0;
    if (a1) std::memcpy(g_create_tex.desc, a1, 16);
    g_create_tex.a2 = a2;
    g_create_tex.a3 = a3;
    if (a4) {
        std::memcpy(g_create_tex.source, a4, 40);
        const void* pixels = nullptr;
        uint64_t size = 0;
        std::memcpy(&pixels, g_create_tex.source, 8);
        std::memcpy(&size, g_create_tex.source + 8, 8);
        g_create_tex_pixels.clear();
        if (pixels != nullptr && size <= 4u * 1024u * 1024u) {
            const auto* bytes = static_cast<const uint8_t*>(pixels);
            g_create_tex_pixels.assign(bytes, bytes + size);
        }
    }
    g_create_tex.a5 = a5;
    g_create_tex.a6 = a6;
    if (a7) std::memcpy(g_create_tex.extra, a7, 0x30);
    g_create_tex.a8 = a8;
    g_create_tex.a9 = a9;
    if (g_create_texture_fail || g_create_texture_null_result || !g_active_game) return nullptr;
    return reinterpret_cast<void*>(static_cast<uintptr_t>(g_active_game->bump(0x80u)));
}

std::string entry_text(uint32_t hash) {
    const char* text = game_notify::lookup_text(hash);
    return text ? std::string(text) : std::string();
}

void reset_global() {
    game_notify_shutdown();
    game_notify::reset_text_pool_for_tests();
    game_notify::set_ctext_original_for_tests(nullptr);
    game_notify::set_clock_for_tests(nullptr);
    g_original = OriginalRecorder{};
    g_fake_host = nullptr;
}

// ---------------------------------------------------------------------------
// Test sections
// ---------------------------------------------------------------------------

void test_picture_key() {
    using game_notify::picture_key_for_name;
    CHECK(picture_key_for_name("NOTIFICATION_PHONE_ACCEPT") == 0xA7895FE56D4456E3ull);
    CHECK(picture_key_for_name("notification_phone_accept") == 0xA7895FE56D4456E3ull);
    CHECK(picture_key_for_name("APP_ICON_TEXT_MESSENGER_SMALL") == 0x3656CF6A2E116706ull);
    CHECK(picture_key_for_name("NOTIFICATION_PHONE_ACCEPT") != 0x3656CF6A2E116706ull);
    CHECK(picture_key_for_name("A\\B") == picture_key_for_name("a/b"));
}

void test_text_pool() {
    using namespace game_notify;
    reset_text_pool_for_tests();
    CHECK(kTextHashFirst == 0x56494345u);
    CHECK(kTextSlots == 512u);
    CHECK(kCtextGetRva == 0x375D280u);
    CHECK(text_pool_used_for_tests() == 0);
    CHECK(lookup_text(0) == nullptr);
    CHECK(lookup_text(kTextHashFirst) == nullptr);
    CHECK(lookup_text(kTextHashFirst - 1) == nullptr);
    CHECK(lookup_text(kTextHashFirst + static_cast<uint32_t>(kTextSlots)) == nullptr);

    const uint32_t h1 = add_text("Hello world");
    CHECK(h1 == kTextHashFirst);
    CHECK(text_pool_used_for_tests() == 1);
    const char* text1 = lookup_text(h1);
    CHECK(text1 != nullptr);
    CHECK(std::strcmp(text1, "Hello world") == 0);
    CHECK(text1[11] == '\0');

    // Dedup: same words -> same hash, no new slot.
    CHECK(add_text("Hello world") == h1);
    CHECK(text_pool_used_for_tests() == 1);
    const uint32_t h2 = add_text("Second");
    CHECK(h2 == h1 + 1u);
    CHECK(text_pool_used_for_tests() == 2);
    CHECK(lookup_text(h2) != nullptr && std::strcmp(lookup_text(h2), "Second") == 0);
    CHECK(lookup_text(kTextHashFirst + 5u) == nullptr);

    // Rejections mirror VISE's text rule (non-empty, <=511 bytes, no control characters).
    CHECK(add_text("") == 0u);
    CHECK(add_text("a\nb") == 0u);
    CHECK(add_text(std::string(512, 'a')) == 0u);
    const uint32_t max_hash = add_text(std::string(511, 'a'));
    CHECK(max_hash == kTextHashFirst + 2u);
    CHECK(lookup_text(max_hash) != nullptr && std::strlen(lookup_text(max_hash)) == 511u);
    CHECK(text_pool_used_for_tests() == 3);

    // UTF-8 passes through untouched.
    const std::string utf8 = "caf\xC3\xA9 \xE2\x9C\x93";
    const uint32_t uh = add_text(utf8);
    CHECK(uh != 0u);
    CHECK(std::strcmp(lookup_text(uh), utf8.c_str()) == 0);

    // Capacity: fixed immutable pool.
    reset_text_pool_for_tests();
    for (std::size_t i = 0; i < kTextSlots; ++i) {
        const std::string s = "t" + std::to_string(i);
        CHECK(add_text(s) == kTextHashFirst + static_cast<uint32_t>(i));
    }
    CHECK(text_pool_used_for_tests() == kTextSlots);
    CHECK(add_text("overflow") == 0u);
    CHECK(add_text("t0") == kTextHashFirst);  // dedup still finds existing text
    const char* last = lookup_text(kTextHashFirst + static_cast<uint32_t>(kTextSlots - 1u));
    CHECK(last != nullptr);
    CHECK(std::strcmp(last, ("t" + std::to_string(kTextSlots - 1u)).c_str()) == 0);
    reset_text_pool_for_tests();
    CHECK(text_pool_used_for_tests() == 0);
}

void test_ctext_detour_callback() {
    using namespace game_notify;
    reset_global();
    reset_text_pool_for_tests();
    set_ctext_original_for_tests(reinterpret_cast<const void*>(&fake_ctext_original));

    const uint32_t h1 = add_text("Alex");
    const uint32_t h2 = add_text("are you on tonight?");
    CHECK(h1 == kTextHashFirst);
    CHECK(h2 == kTextHashFirst + 1u);

    // Our hashes return NUL-terminated strings directly and never touch the original.
    const uint8_t* p = vicord_ctext_get(reinterpret_cast<void*>(0x1234), h1, 7u);
    CHECK(p != nullptr);
    CHECK(std::strcmp(reinterpret_cast<const char*>(p), "Alex") == 0);
    CHECK(p[4] == 0u);
    const uint8_t* q = vicord_ctext_get(nullptr, h2, 0u);
    CHECK(q != nullptr);
    CHECK(std::strcmp(reinterpret_cast<const char*>(q), "are you on tonight?") == 0);
    CHECK(g_original.calls == 0);

    // Everything else is forwarded unchanged to the chained original.
    const uint32_t foreign[] = {
        0x00000000u, 0x12345678u,
        0x4C415251u,  // VISE LARP
        0x4C415252u,  // VISE LARP slot
        0x4C41424Du,  // VISE LABL
        0x50650000u,  // PengVIn phone label range
        0x50651234u,  // PengVIn phone label range
        0xFFFFFFFFu,
        kTextHashFirst - 1u,
        kTextHashFirst + static_cast<uint32_t>(kTextSlots),  // just past our range
        kTextHashFirst + 77u,                                // empty slot inside our range
    };
    uint32_t expected_calls = 0;
    for (const uint32_t h : foreign) {
        const uint8_t* got = vicord_ctext_get(reinterpret_cast<void*>(0x5000u + h), h, 3u);
        ++expected_calls;
        CHECK(g_original.calls == static_cast<int>(expected_calls));
        CHECK(g_original.last_ctx == reinterpret_cast<void*>(0x5000u + h));
        CHECK(g_original.last_hash == h);
        CHECK(g_original.last_flag == 3u);
        CHECK(got != nullptr);
        CHECK(std::strcmp(reinterpret_cast<const char*>(got), "original-text") == 0);
    }

    // No original chain (e.g. before install): foreign hashes return null, ours still work.
    set_ctext_original_for_tests(nullptr);
    const int calls_before = g_original.calls;
    CHECK(vicord_ctext_get(nullptr, 0x4C415251u, 0u) == nullptr);
    CHECK(vicord_ctext_get(nullptr, 0x50651234u, 0u) == nullptr);
    CHECK(vicord_ctext_get(nullptr, 0x12345678u, 0u) == nullptr);
    CHECK(g_original.calls == calls_before);
    CHECK(std::strcmp(reinterpret_cast<const char*>(vicord_ctext_get(nullptr, h1, 0u)),
                      "Alex") == 0);
    reset_global();
}

void test_call_ended_suppression_detour_and_engine() {
    using namespace game_notify;
    reset_global();
    reset_text_pool_for_tests();
    reset_call_ended_for_tests();

    // Matcher: recognizes the title's ended-call text however the banner capitalizes/punctuates
    // it, but never ordinary call/status strings.
    CHECK(call_ended_text_matches("Call ended"));
    CHECK(call_ended_text_matches("Call Ended."));
    CHECK(call_ended_text_matches("  the call ended  "));
    CHECK(call_ended_text_matches("ENDED"));
    CHECK(!call_ended_text_matches(nullptr));
    CHECK(!call_ended_text_matches(""));
    CHECK(!call_ended_text_matches("Calling Alex…"));
    CHECK(!call_ended_text_matches("Handsfree - call continues"));
    CHECK(!call_ended_text_matches("In call with Alex"));

    // CText::Get detour: while suppression is active and inside the capture window, a foreign
    // hash resolving to "Call ended" is remembered and answered with the handsfree text; other
    // texts pass through unchanged; after suppression clears the title's own text returns.
    g_original = OriginalRecorder{};
    g_original_text = "Call ended";
    set_ctext_original_for_tests(reinterpret_cast<const void*>(&fake_ctext_original));
    game_notify_set_call_ended_suppression(true);
    CHECK(game_notify_call_ended_suppression_active());
    const uint32_t ended_hash = 0x1234ABCDu;
    const uint8_t* first =
        vicord_ctext_get(reinterpret_cast<void*>(0x1111), ended_hash, 0u);
    CHECK(first != nullptr);
    CHECK(std::strcmp(reinterpret_cast<const char*>(first), kHandsfreeContinueText) == 0);
    CHECK(g_original.calls == 1);
    CHECK(call_ended_hash_known_for_tests(ended_hash));
    // Known hash is answered directly for the whole suppression window (no original call).
    const uint8_t* second = vicord_ctext_get(nullptr, ended_hash, 0u);
    CHECK(second != nullptr);
    CHECK(std::strcmp(reinterpret_cast<const char*>(second), kHandsfreeContinueText) == 0);
    CHECK(g_original.calls == 1);
    // Unrelated text passes through untouched even while suppression is active.
    g_original_text = "Alex";
    const uint8_t* other = vicord_ctext_get(nullptr, 0x2222BBBBu, 0u);
    CHECK(other != nullptr);
    CHECK(std::strcmp(reinterpret_cast<const char*>(other), "Alex") == 0);
    CHECK(!call_ended_hash_known_for_tests(0x2222BBBBu));
    g_original_text = "Call ended";
    // Once the helper call ends, suppression clears and real titles show "Call ended" normally.
    game_notify_set_call_ended_suppression(false);
    CHECK(!game_notify_call_ended_suppression_active());
    const uint8_t* after = vicord_ctext_get(nullptr, ended_hash, 0u);
    CHECK(after != nullptr);
    CHECK(std::strcmp(reinterpret_cast<const char*>(after), "Call ended") == 0);
    CHECK(g_original.calls == 3);

    // Engine sweep hook: an active suppression tick passes the captured hash to the backend even
    // with no Vicord notifications queued; clearing suppression stops the sweep.
    FakeBackend fb;
    Engine e;
    g_now = 5000;
    e.configure(&fb, &fake_clock);
    e.set_available(true);
    game_notify_set_call_ended_suppression(true);
    e.tick();
    CHECK(fb.suppress_calls == 1);
    CHECK(fb.suppress_hashes.size() == 1 && fb.suppress_hashes[0] == ended_hash);
    game_notify_set_call_ended_suppression(false);
    e.tick();
    CHECK(fb.suppress_calls == 1);

    set_ctext_original_for_tests(nullptr);
    g_original_text = "original-text";
    reset_call_ended_for_tests();
    reset_global();
}

void test_ctext_detour_install_paths() {
    using namespace game_notify;

    // --- Success: joined via host->detours.install on first tick -------------------------
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        fake.fake_original = reinterpret_cast<uintptr_t>(&fake_ctext_original);
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 700000;
        CHECK(game_notify_init(&host));
        CHECK(!game_notify_available());  // armed; detour not installed before first tick
        CHECK(fake.detour_install_calls == 0);
        CHECK(!game_notify_push(kKindSms, "Alex", "hi", 4000, std::string(), 0u));
        game_notify_tick(false);
        CHECK(game_notify_available());
        CHECK(fake.detour_install_calls == 1);
        CHECK(fake.have_last_detour_desc);
        const pengvin_detour_desc_t& d = fake.last_detour_desc;
        CHECK(d.size == sizeof(pengvin_detour_desc_t));
        CHECK(d.flags == 0u);
        CHECK(d.target == host.title_base + 0x375D280ull);
        CHECK(d.target == host.title_base + kCtextGetRva);
        CHECK(d.expected == nullptr);
        CHECK(d.expected_len == 0u);
        uintptr_t expected_detour = 0;
        const auto detour_fn = &vicord_ctext_get;
        std::memcpy(&expected_detour, &detour_fn, sizeof(expected_detour));
        CHECK(d.detour == expected_detour);
        CHECK(d.detour != 0u);
        CHECK(d.out_original != nullptr);
        CHECK(reinterpret_cast<uintptr_t>(d.out_original) % 8u == 0u);
        CHECK(get_ctext_original_for_tests() ==
              reinterpret_cast<const void*>(&fake_ctext_original));
        CHECK(fake.warnings == 0);

        // Our text hashes resolve through the detour; foreign hashes reach the chain original.
        set_clock_for_tests(&fake_clock);
        CHECK(game_notify_push(kKindSms, "Alex", "hi there", 4000, std::string(), 0u));
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        const uint8_t* alex = vicord_ctext_get(nullptr, kTextHashFirst, 0u);
        CHECK(alex != nullptr);
        CHECK(std::strcmp(reinterpret_cast<const char*>(alex), "Alex") == 0);
        const uint8_t* hi = vicord_ctext_get(nullptr, kTextHashFirst + 1u, 0u);
        CHECK(hi != nullptr);
        CHECK(std::strcmp(reinterpret_cast<const char*>(hi), "hi there") == 0);
        const int orig_before = g_original.calls;
        const uint8_t* orig = vicord_ctext_get(reinterpret_cast<void*>(0xBEEF), 0x50651234u, 1u);
        CHECK(g_original.calls == orig_before + 1);
        CHECK(g_original.last_ctx == reinterpret_cast<void*>(0xBEEF));
        CHECK(g_original.last_hash == 0x50651234u);
        CHECK(g_original.last_flag == 1u);
        CHECK(orig != nullptr);
        CHECK(std::strcmp(reinterpret_cast<const char*>(orig), "original-text") == 0);

        game_notify_shutdown();
        CHECK(!game_notify_available());
        CHECK(fake.detour_disable_calls == 1);
        CHECK(fake.detour_last_disable_handle == 0x4242u);
        CHECK(fake.detour_last_disable_enabled == false);
        CHECK(fake.detour_remove_calls == 0);
        CHECK(!game_notify_push(kKindSms, "Alex", "hi", 4000, std::string(), 0u));
        game_notify_shutdown();  // idempotent: no second disable
        CHECK(fake.detour_disable_calls == 1);
        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }

    // --- detours.install failure code: warn once, unavailable, fallback ------------------
    for (const uint32_t code :
         {PENGVIN_HOOK_TAKEN, PENGVIN_HOOK_BUSY, PENGVIN_HOOK_UNSUPPORTED}) {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        fake.detour_result = code;
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 710000;
        CHECK(game_notify_init(&host));
        set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(!game_notify_available());
        CHECK(fake.detour_install_calls == 1);
        CHECK(fake.warnings == 1);
        CHECK(fake.logs.find("unavailable") != std::string::npos);
        CHECK(fake.logs.find("falling back") != std::string::npos);
        CHECK(!game_notify_push(kKindSms, "Alex", "hi", 4000, std::string(), 0u));
        const int lines = fake.log_lines;
        game_notify_tick(false);
        CHECK(fake.log_lines == lines);
        CHECK(fake.detour_install_calls == 1);
        game_notify_shutdown();
        CHECK(fake.detour_disable_calls == 0);  // no handle was installed
        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }

    // --- Host without detour chains (table older than ABI 1.6 or null install) -----------
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        fake.include_detours = false;
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 720000;
        CHECK(game_notify_init(&host));
        set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(!game_notify_available());
        CHECK(fake.warnings == 1);
        CHECK(fake.logs.find("detour chains") != std::string::npos);
        CHECK(fake.logs.find("falling back") != std::string::npos);
        CHECK(!game_notify_push(kKindSms, "Alex", "hi", 4000, std::string(), 0u));
        game_notify_shutdown();
        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }
}

void test_engine_basic_publish_and_expiry() {
    using namespace game_notify;
    reset_global();
    FakeBackend fb;
    Engine e;
    g_now = 1000;
    e.configure(&fb, &fake_clock);
    e.set_available(true);
    CHECK(e.available());
    CHECK(!e.has_work());

    CHECK(e.enqueue(kKindSms, 11, 22, 4500));
    CHECK(e.has_work());
    CHECK(e.item_count() == 1);
    CHECK(fb.appends.empty());

    e.tick();
    CHECK(fb.begin_ticks == 1);
    CHECK(fb.refresh_calls >= 1);
    CHECK(fb.append_calls == 1);
    CHECK(fb.appends.size() == 1);
    CHECK(fb.appends[0].uid != 0);
    CHECK(fb.appends[0].kind == kKindSms);
    CHECK(fb.appends[0].header == 11);
    CHECK(fb.appends[0].body == 22);
    CHECK(e.item_count() == 1);
    CHECK(e.has_work());

    g_now += 4499;
    e.tick();
    CHECK(fb.remove_calls == 0);
    CHECK(fb.append_calls == 1);
    CHECK(e.item_count() == 1);

    g_now += 1;
    e.tick();
    CHECK(fb.remove_calls == 1);
    CHECK(fb.removes.size() == 1);
    CHECK(fb.removes[0].uid == fb.appends[0].uid);
    CHECK(fb.removes[0].header == 11);
    CHECK(e.item_count() == 0);
    CHECK(!e.has_work());
}

void test_engine_duration_clamp() {
    using namespace game_notify;
    reset_global();
    FakeBackend fb;
    Engine e;
    e.configure(&fb, &fake_clock);
    e.set_available(true);

    // 0 -> 4000 ms.
    g_now = 10000;
    CHECK(e.enqueue(kKindSms, 1, 2, 0));
    e.tick();
    g_now = 13999;
    e.tick();
    CHECK(fb.remove_calls == 0);
    g_now = 14000;
    e.tick();
    CHECK(fb.remove_calls == 1);

    // 1 -> 1000 ms.
    g_now = 20000;
    CHECK(e.enqueue(kKindCall, 3, 4, 1));
    e.tick();
    g_now = 20999;
    e.tick();
    CHECK(fb.remove_calls == 1);
    g_now = 21000;
    e.tick();
    CHECK(fb.remove_calls == 2);
    CHECK(fb.appends.back().kind == kKindCall);

    // 999999 -> 30000 ms.
    g_now = 30000;
    CHECK(e.enqueue(kKindSms, 5, 6, 999999));
    e.tick();
    g_now = 59999;
    e.tick();
    CHECK(fb.remove_calls == 2);
    g_now = 60000;
    e.tick();
    CHECK(fb.remove_calls == 3);
}

void test_engine_dedup() {
    using namespace game_notify;
    reset_global();
    FakeBackend fb;
    Engine e;
    e.configure(&fb, &fake_clock);
    e.set_available(true);

    // Duplicate while pending: one item, one append.
    g_now = 1000;
    CHECK(e.enqueue(kKindSms, 7, 8, 4000));
    CHECK(e.enqueue(kKindSms, 7, 8, 4000));
    CHECK(e.item_count() == 1);
    e.tick();
    CHECK(fb.append_calls == 1);

    // Duplicate while live: same row, expiry extended to 1000 + 3000 + 4000 = 8000.
    g_now = 4000;
    CHECK(e.enqueue(kKindSms, 7, 8, 4000));
    CHECK(e.item_count() == 1);
    e.tick();
    CHECK(fb.append_calls == 1);
    g_now = 7999;
    e.tick();
    CHECK(fb.remove_calls == 0);
    g_now = 8000;
    e.tick();
    CHECK(fb.remove_calls == 1);
    CHECK(e.item_count() == 0);

    // Same header with a different body, or a different kind, is a separate row.
    g_now = 10000;
    CHECK(e.enqueue(kKindSms, 9, 10, 4000));
    CHECK(e.enqueue(kKindSms, 9, 11, 4000));
    CHECK(e.enqueue(kKindCall, 9, 10, 4000));
    CHECK(e.item_count() == 3);
    e.tick();
    CHECK(fb.append_calls == 4);
}

void test_engine_capacity() {
    using namespace game_notify;
    reset_global();
    FakeBackend fb;
    Engine e;
    e.configure(&fb, &fake_clock);
    e.set_available(true);
    g_now = 1000;

    for (std::size_t i = 0; i < kMaxNotifications; ++i) {
        CHECK(e.enqueue(kKindSms, 100u + static_cast<uint32_t>(i), 200u + static_cast<uint32_t>(i),
                        4000));
    }
    CHECK(e.item_count() == kMaxNotifications);
    CHECK(!e.enqueue(kKindSms, 999, 998, 4000));
    CHECK(e.item_count() == kMaxNotifications);

    e.tick();
    CHECK(fb.append_calls == static_cast<int>(kMaxNotifications));
    CHECK(fb.appends.size() == kMaxNotifications);
    e.tick();
    CHECK(fb.append_calls == static_cast<int>(kMaxNotifications));

    g_now += 4000;
    e.tick();
    CHECK(fb.remove_calls == static_cast<int>(kMaxNotifications));
    CHECK(e.item_count() == 0);
    CHECK(e.enqueue(kKindCall, 1, 2, 4000));
    CHECK(e.item_count() == 1);
}

void test_engine_failures_and_provider_state() {
    using namespace game_notify;
    reset_global();
    FakeBackend fb;
    Engine e;
    e.configure(&fb, &fake_clock);
    e.set_available(true);
    g_now = 1000;

    // refresh false keeps a queued notification for the next tick.
    CHECK(e.enqueue(kKindSms, 1, 2, 4000));
    fb.refresh_result = false;
    e.tick();
    CHECK(fb.append_calls == 0);
    CHECK(e.item_count() == 1);
    fb.refresh_result = true;
    e.tick();
    CHECK(fb.append_calls == 1);
    CHECK(e.item_count() == 1);

    // append false drops the item (VISE update_notifications behaviour).
    CHECK(e.enqueue(kKindSms, 3, 4, 4000));
    fb.append_result = false;
    e.tick();
    CHECK(fb.append_calls == 2);
    CHECK(e.item_count() == 1);  // only the earlier published item remains

    // Expired + refresh false + unbound provider -> item dropped without remove.
    g_now = 1000 + 4000;
    fb.refresh_result = false;
    fb.bound = false;
    e.tick();
    CHECK(fb.remove_calls == 0);
    CHECK(fb.probe_calls >= 1);
    CHECK(e.item_count() == 0);

    // Expired + refresh false + still bound -> item kept until remove succeeds.
    fb.refresh_result = true;
    fb.bound = true;
    fb.append_result = true;
    g_now = 20000;
    CHECK(e.enqueue(kKindSms, 5, 6, 1000));
    e.tick();
    CHECK(e.item_count() == 1);
    g_now = 21000;
    fb.refresh_result = false;
    fb.bound = true;
    e.tick();
    CHECK(e.item_count() == 1);
    fb.refresh_result = true;
    e.tick();
    CHECK(fb.remove_calls == 1);
    CHECK(e.item_count() == 0);

    // Never-published notification expiring notifies the backend.
    g_now = 30000;
    fb.refresh_result = false;
    CHECK(e.enqueue(kKindSms, 7, 8, 1000));
    g_now = 31000;
    e.tick();
    CHECK(fb.expiry_drops == 1);
    CHECK(e.item_count() == 0);
}

void test_engine_shutdown_and_validation() {
    using namespace game_notify;
    reset_global();
    FakeBackend fb;
    Engine e;
    e.configure(&fb, &fake_clock);
    CHECK(!e.available());

    // Unavailable / invalid input.
    CHECK(!e.enqueue(kKindSms, 1, 2, 4000));
    e.set_available(true);
    CHECK(!e.enqueue(2, 1, 2, 4000));
    CHECK(!e.enqueue(-1, 1, 2, 4000));
    CHECK(!e.enqueue(kKindSms, 0, 2, 4000));
    CHECK(!e.enqueue(kKindSms, 1, 0, 4000));
    CHECK(!e.has_work());

    g_now = 1000;
    CHECK(e.enqueue(kKindSms, 10, 20, 4000));
    CHECK(e.enqueue(kKindCall, 30, 40, 4000));
    e.tick();
    CHECK(fb.append_calls == 2);
    CHECK(e.enqueue(kKindSms, 50, 60, 4000));  // pending, never published
    CHECK(e.item_count() == 3);

    e.shutdown();
    CHECK(fb.remove_calls == 2);  // two published rows removed; pending one just dropped
    CHECK(e.item_count() == 0);
    CHECK(e.stopped());
    CHECK(!e.available());
    CHECK(!e.enqueue(kKindSms, 10, 20, 4000));
    const int appends_before = fb.append_calls;
    const int removes_before = fb.remove_calls;
    e.tick();
    CHECK(fb.append_calls == appends_before);
    CHECK(fb.remove_calls == removes_before);
    e.shutdown();  // idempotent
    CHECK(e.item_count() == 0);
}

void test_engine_threaded_enqueue() {
    using namespace game_notify;
    reset_global();
    FakeBackend fb;
    Engine e;
    e.configure(&fb, &fake_clock);
    e.set_available(true);
    g_now = 5000;

    std::thread producer([&e]() {
        for (uint32_t i = 0; i < 10; ++i) {
            CHECK(e.enqueue(game_notify::kKindSms, 500u + i, 600u + i, 2000));
        }
    });
    producer.join();
    CHECK(e.item_count() == 10);
    e.tick();
    CHECK(fb.append_calls == 10);
    CHECK(fb.appends.size() == 10);
}

void test_global_init_failure_paths() {
    using namespace game_notify;
    reset_global();

    // Null host.
    CHECK(!game_notify_init(nullptr));
    CHECK(!game_notify_available());
    CHECK(!game_notify_push(kKindSms, "Alex", "hi", 4000, std::string(), 0u));
    game_notify_tick(false);
    game_notify_shutdown();

    // Host without call_win64 (entry_smoke's minimal fake host): safe failure.
    {
        reset_global();
        FakeHost fake;
        fake.include_detours = false;
        fake.include_call_win64 = false;
        pengvin_host_api_t host = make_host(fake);
        host.title_base = 0x100000000ull;
        host.title_image_size = 0xB000000u;
        g_fake_host = &fake;
        CHECK(!game_notify_init(&host));
        CHECK(!game_notify_available());
        CHECK(!game_notify_push(kKindSms, "Alex", "hi", 4000, std::string(), 0u));
        game_notify_tick(false);
        game_notify_shutdown();
        g_fake_host = nullptr;
    }

    // Host armed but game symbols are not in the fake image: first tick disables once and
    // never tries to install the detour.
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        pengvin_host_api_t host = make_host(fake);
        host.title_base = 0x100000000ull;
        host.title_image_size = 0xB000000u;
        g_fake_host = &fake;
        CHECK(game_notify_init(&host));
        CHECK(!game_notify_available());
        game_notify_tick(false);
        CHECK(!game_notify_available());
        CHECK(fake.warnings == 1);
        CHECK(fake.logs.find("unavailable") != std::string::npos);
        CHECK(fake.detour_install_calls == 0);
        CHECK(!game_notify_push(kKindSms, "Alex", "hi", 4000, std::string(), 0u));
        const int lines = fake.log_lines;
        game_notify_tick(false);
        CHECK(fake.log_lines == lines);
        game_notify_shutdown();
        g_fake_host = nullptr;
    }
}

void test_fake_game_sms_and_call_flow() {
    using namespace game_notify;
    reset_global();
    reset_text_pool_for_tests();

    FakeHost fake;
    FakeGame game;
    CHECK(game.setup(fake));
    if (!game.ok()) return;
    pengvin_host_api_t host = make_host(fake);
    host.title_base = reinterpret_cast<uintptr_t>(game.image);
    host.title_image_size = static_cast<uint32_t>(game.image_size);
    g_now = 100000;
    g_fake_host = &fake;

    CHECK(game_notify_init(&host));
    game_notify::set_clock_for_tests(&fake_clock);
    game_notify_tick(false);
    CHECK(game_notify_available());
    CHECK(fake.warnings == 0);
    CHECK(fake.logs.empty());

    // Empty body after cleaning is refused (caller falls back to toast).
    CHECK(!game_notify_push(kKindSms, "Alex", "   ", 4000, std::string(), 0u));
    CHECK(game.list_count() == 0);

    // Sanitizing + 255-byte UTF-8-safe clamp, verified through the stored text hashes.
    {
        std::string long_body;
        for (int i = 0; i < 100; ++i) long_body += "\xE2\x9C\x93";  // 3-byte check marks = 300 bytes
        CHECK(game_notify_push(kKindSms, "  Alex \n", long_body, 4000, std::string(), 0u));
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        const uint64_t storage = game.list_storage();
        const uint64_t outer = fake.rd<uint64_t>(storage + 0x28u);
        const uint64_t msg = fake.rd<uint64_t>(outer + 8u);
        const uint32_t header_hash = fake.rd<uint32_t>(msg + 0x14u);
        const uint64_t child = fake.rd<uint64_t>(msg + 0x28u);
        const uint64_t cstorage = fake.rd<uint64_t>(child + 8u);
        const uint64_t inner = fake.rd<uint64_t>(cstorage + 0x28u);
        const uint64_t body = fake.rd<uint64_t>(inner + 8u);
        const uint32_t body_hash = fake.rd<uint32_t>(body + 0x14u);
        const std::string htext = entry_text(header_hash);
        const std::string btext = entry_text(body_hash);
        CHECK(htext == "Alex");
        CHECK(btext.size() == 255);  // 85 * 3 bytes, no split codepoint
        CHECK(btext.size() % 3u == 0u);
        for (const unsigned char c : btext) CHECK(c < 0x80u || c == 0xE2 || c == 0x9C || c == 0x93);
        g_now += 4000;
        game_notify_tick(false);
        CHECK(game.list_count() == 0);
        game_notify_shutdown();
        game_notify::set_clock_for_tests(nullptr);
        game_notify_init(&host);
        game_notify_tick(false);
        CHECK(game_notify_available());
    }

    // Note: text_pool slots from the previous push remain valid/immutable; reset the pool
    // only for clean hash expectations in the rest of this test.
    game_notify_shutdown();
    reset_text_pool_for_tests();

    // Fresh fake game for the SMS + call row shape assertions.
    game.destroy();
    FakeHost fake2;
    FakeGame g2;
    CHECK(g2.setup(fake2));
    if (!g2.ok()) return;
    pengvin_host_api_t host2 = make_host(fake2);
    host2.title_base = reinterpret_cast<uintptr_t>(g2.image);
    host2.title_image_size = static_cast<uint32_t>(g2.image_size);
    g_fake_host = &fake2;
    g_now = 200000;
    CHECK(game_notify_init(&host2));
    game_notify::set_clock_for_tests(&fake_clock);
    game_notify_tick(false);
    CHECK(game_notify_available());

    // --- SMS (DM/mention) row: Message_Incoming + BodyText, no badge ---------------------
    CHECK(game_notify_push(kKindSms, "Alex", "are you on tonight?", 4500, std::string(), 0u));
    CHECK(g2.list_count() == 0);  // queued, not yet published
    game_notify_tick(false);
    CHECK(g2.list_count() == 1);
    CHECK(g2.new_array_calls == 2);  // first append grows the list (0->8) + inner 1-slot array
    CHECK(g2.lock_calls == g2.unlock_calls);
    CHECK(!g2.appended_calls.empty());
    CHECK(g2.appended_calls.back() == g2.provider + 0x28u);
    CHECK(!g2.field_calls.empty());
    CHECK(g2.field_calls.back() == g2.provider + 0x22u);
    CHECK(fake2.rd<uint8_t>(g2.provider + 0x22u) == 1);
    CHECK(g2.list_storage() != g2.storage0);
    CHECK(fake2.rd<uint32_t>(g2.list_storage() + 8u) == 1);
    CHECK(fake2.rd<uint32_t>(g2.list_storage() + 0xCu) == 8);
    CHECK(fake2.rd<uint64_t>(g2.list_storage() + 0x20u) == g2.wrapper_class);
    CHECK(fake2.rd<uint32_t>(g2.list_obj + 0x10u) == 1);
    CHECK(fake2.rd<uint32_t>(g2.list_obj + 0x14u) == 1);

    const uint64_t sms_outer = g2.element(0);
    CHECK(sms_outer != 0);
    CHECK(fake2.rd<uint64_t>(sms_outer) == g2.wrapper_class);
    CHECK(fake2.rd<uint32_t>(sms_outer + 0x10u) == kIncomingMessage);
    CHECK(fake2.rd<uint64_t>(sms_outer + 0x10u) == kIncomingMessage);
    const uint64_t sms_msg = fake2.rd<uint64_t>(sms_outer + 8u);
    CHECK(sms_msg != 0);
    CHECK(fake2.rd<uint64_t>(sms_msg) == g2.msg_class);
    const uint32_t sms_uid = fake2.rd<uint32_t>(sms_msg + 8u);
    CHECK(sms_uid == kUidFirst);
    CHECK(fake2.rd<uint32_t>(sms_msg + 0x14u) == kTextHashFirst);
    CHECK(fake2.rd<uint8_t>(sms_msg + 0x20u) == 1);
    CHECK(fake2.rd<uint64_t>(sms_msg + 0x30u) == 0);
    CHECK(fake2.rd<uint64_t>(sms_msg + 0x38u) == kDefaultPictureKey);
    CHECK(fake2.rd<uint8_t>(sms_msg + 0x48u) == 1);
    CHECK(fake2.rd<uint64_t>(sms_msg + 0x50u) == 0);
    CHECK(fake2.rd<uint32_t>(sms_msg + 0x68u) == 0);

    const uint64_t sms_child = fake2.rd<uint64_t>(sms_msg + 0x28u);
    CHECK(sms_child != 0);
    CHECK(fake2.rd<uint64_t>(sms_child) == g2.list_class);
    CHECK(fake2.rd<uint32_t>(sms_child + 0x10u) == 1);
    CHECK(fake2.rd<uint32_t>(sms_child + 0x14u) == 1);
    const uint64_t sms_cstorage = fake2.rd<uint64_t>(sms_child + 8u);
    CHECK(sms_cstorage != 0);
    CHECK(fake2.rd<uint32_t>(sms_cstorage + 8u) == 1);
    CHECK(fake2.rd<uint32_t>(sms_cstorage + 0xCu) == 1);
    CHECK(fake2.rd<uint64_t>(sms_cstorage + 0x20u) == g2.wrapper_class);
    const uint64_t sms_inner = fake2.rd<uint64_t>(sms_cstorage + 0x28u);
    CHECK(sms_inner != 0);
    CHECK(fake2.rd<uint64_t>(sms_inner) == g2.wrapper_class);
    CHECK(fake2.rd<uint32_t>(sms_inner + 0x10u) == kBodyText);
    const uint64_t sms_body = fake2.rd<uint64_t>(sms_inner + 8u);
    CHECK(sms_body != 0);
    CHECK(fake2.rd<uint64_t>(sms_body) == g2.body_class);
    CHECK(fake2.rd<uint32_t>(sms_body + 8u) == sms_uid);
    CHECK(fake2.rd<uint32_t>(sms_body + 0x14u) == kTextHashFirst + 1u);
    CHECK(fake2.rd<uint8_t>(sms_body + 0x5Cu) == 1);

    // The game resolves our hashes through the CText::Get detour to the original strings.
    {
        const uint8_t* t1 = vicord_ctext_get(nullptr, kTextHashFirst, 0u);
        CHECK(t1 != nullptr);
        CHECK(std::strcmp(reinterpret_cast<const char*>(t1), "Alex") == 0);
        const uint8_t* t2 = vicord_ctext_get(nullptr, kTextHashFirst + 1u, 0u);
        CHECK(t2 != nullptr);
        CHECK(std::strcmp(reinterpret_cast<const char*>(t2), "are you on tonight?") == 0);
    }
    // store_phone_reference marked the old-to-young card table.
    {
        bool any_card = false;
        for (size_t i = 0; i < g2.cards_size; ++i) {
            if (g2.cards[i] != 0) {
                any_card = true;
                break;
            }
        }
        CHECK(any_card);
    }

    // Expiry removes the row exactly at 4500 ms.
    g_now += 4499;
    game_notify_tick(false);
    CHECK(g2.list_count() == 1);
    CHECK(g2.removed_calls.empty());
    g_now += 1;
    game_notify_tick(false);
    CHECK(g2.list_count() == 0);
    CHECK(g2.removed_calls.size() == 1);
    CHECK(g2.removed_calls[0].first == g2.provider + 0x28u);
    CHECK(g2.removed_calls[0].second == 0u);
    CHECK(fake2.rd<uint32_t>(g2.list_storage() + 8u) == 0);
    CHECK(fake2.rd<uint64_t>(g2.list_storage() + 0x28u) == 0);
    CHECK(fake2.rd<uint8_t>(g2.provider + 0x22u) == 0);
    CHECK(g2.field_calls.back() == g2.provider + 0x22u);
    CHECK(g2.lock_calls == g2.unlock_calls);
    CHECK(game_notify_available());

    // --- Call row: CondensedMessage + NOTIFICATION_PHONE_ACCEPT badge --------------------
    const uint32_t new_arrays_before = static_cast<uint32_t>(g2.new_array_calls);
    CHECK(game_notify_push(kKindCall, "Alex is calling you", "Incoming voice call", 6000, std::string(), 0u));
    game_notify_tick(false);
    CHECK(g2.list_count() == 1);
    CHECK(static_cast<uint32_t>(g2.new_array_calls) == new_arrays_before + 1u);

    const uint64_t call_outer = g2.element(0);
    CHECK(call_outer != 0);
    CHECK(call_outer != sms_outer);
    CHECK(fake2.rd<uint64_t>(call_outer) == g2.wrapper_class);
    CHECK(fake2.rd<uint32_t>(call_outer + 0x10u) == kCondensedMessage);
    const uint64_t call_msg = fake2.rd<uint64_t>(call_outer + 8u);
    CHECK(call_msg != 0);
    const uint32_t call_uid = fake2.rd<uint32_t>(call_msg + 8u);
    CHECK(call_uid == kUidFirst + 1u);
    CHECK(fake2.rd<uint32_t>(call_msg + 0x14u) == kTextHashFirst + 2u);
    CHECK(fake2.rd<uint8_t>(call_msg + 0x20u) == 0);
    CHECK(fake2.rd<uint64_t>(call_msg + 0x30u) == kAcceptBadgeKey);
    CHECK(fake2.rd<uint64_t>(call_msg + 0x38u) == kDefaultPictureKey);
    CHECK(fake2.rd<uint8_t>(call_msg + 0x48u) == 0);
    CHECK(fake2.rd<uint64_t>(call_msg + 0x50u) == 0);
    CHECK(fake2.rd<uint32_t>(call_msg + 0x68u) == 0);
    const uint64_t call_child = fake2.rd<uint64_t>(call_msg + 0x28u);
    CHECK(call_child != 0);
    CHECK(fake2.rd<uint64_t>(call_child) == g2.list_class);
    const uint64_t call_cstorage = fake2.rd<uint64_t>(call_child + 8u);
    const uint64_t call_inner = fake2.rd<uint64_t>(call_cstorage + 0x28u);
    CHECK(call_inner != 0);
    CHECK(fake2.rd<uint64_t>(call_inner) == g2.wrapper_class);
    CHECK(fake2.rd<uint32_t>(call_inner + 0x10u) == 0u);
    const uint64_t call_body = fake2.rd<uint64_t>(call_inner + 8u);
    CHECK(call_body != 0);
    CHECK(fake2.rd<uint32_t>(call_body + 0x14u) == kTextHashFirst + 3u);
    CHECK(fake2.rd<uint8_t>(call_body + 0x5Cu) == 0);
    CHECK(entry_text(kTextHashFirst + 2u) == "Alex is calling you");
    CHECK(entry_text(kTextHashFirst + 3u) == "Incoming voice call");

    // Second call while the first is live goes into slot 1 (list already has room 8).
    CHECK(game_notify_push(kKindCall, "Sam is calling you", "Incoming voice call", 6000, std::string(), 0u));
    game_notify_tick(false);
    CHECK(g2.list_count() == 2);
    CHECK(static_cast<uint32_t>(g2.new_array_calls) == new_arrays_before + 2u);
    CHECK(g2.element(1) != 0);
    CHECK(g2.element(1) != g2.element(0));
    CHECK(fake2.rd<uint32_t>(g2.element(1) + 0x10u) == kCondensedMessage);

    // Duplicate while live does not append another row.
    CHECK(game_notify_push(kKindCall, "Sam is calling you", "Incoming voice call", 6000, std::string(), 0u));
    game_notify_tick(false);
    CHECK(g2.list_count() == 2);

    // Both expire together; both rows are removed.
    const size_t removed_before = g2.removed_calls.size();
    g_now += 6000;
    game_notify_tick(false);
    CHECK(g2.list_count() == 0);
    CHECK(g2.removed_calls.size() == removed_before + 2u);
    CHECK(fake2.rd<uint8_t>(g2.provider + 0x22u) == 0);
    CHECK(g2.lock_calls == g2.unlock_calls);
    CHECK(game_notify_available());

    // --- Shutdown removes a live row and disarms the hook -------------------------------
    CHECK(game_notify_push(kKindSms, "", "hello", 4000, std::string(), 0u));
    game_notify_tick(false);
    CHECK(g2.list_count() == 1);
    CHECK(entry_text(kTextHashFirst + 5u) == "Phone");  // empty header default
    game_notify_shutdown();
    CHECK(g2.list_count() == 0);
    CHECK(!game_notify_available());
    CHECK(!game_notify_push(kKindSms, "Alex", "hi", 4000, std::string(), 0u));
    CHECK(fake2.detour_disable_calls == 1);
    CHECK(fake2.detour_last_disable_handle == 0x4242u);
    CHECK(fake2.detour_last_disable_enabled == false);
    game_notify_shutdown();  // idempotent
    CHECK(fake2.detour_disable_calls == 1);
    game_notify_tick(false);
    CHECK(g2.list_count() == 0);

    g_fake_host = nullptr;
    game_notify::set_clock_for_tests(nullptr);
    g2.destroy();
    game.destroy();
}

void test_fake_game_thread_zero() {
    using namespace game_notify;
    reset_global();
    reset_text_pool_for_tests();
    FakeHost fake;
    FakeGame game;
    CHECK(game.setup(fake));
    if (!game.ok()) return;
    fake.tls_block = 0;  // no title TLS on this thread -> phone_vm_thread_id() == 0
    pengvin_host_api_t host = make_host(fake);
    host.title_base = reinterpret_cast<uintptr_t>(game.image);
    host.title_image_size = static_cast<uint32_t>(game.image_size);
    g_fake_host = &fake;
    g_now = 600000;
    CHECK(game_notify_init(&host));
    game_notify::set_clock_for_tests(&fake_clock);
    game_notify_tick(false);
    CHECK(game_notify_available());
    CHECK(game_notify_push(kKindSms, "Alex", "hello", 2000, std::string(), 0u));
    game_notify_tick(false);
    CHECK(game.list_count() == 1);  // owner check skipped when thread id is 0
    CHECK(game.new_calls > 0);
    g_now += 2000;
    game_notify_tick(false);
    CHECK(game.list_count() == 0);
    game_notify_shutdown();
    g_fake_host = nullptr;
    game_notify::set_clock_for_tests(nullptr);
    game.destroy();
}

void test_fake_game_provider_missing_and_fault() {
    using namespace game_notify;

    // --- Provider never bound: queued item expires, feed disables for future pushes -----
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake, false));
        if (!game.ok()) return;
        game.provider_missing = true;
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 300000;
        CHECK(game_notify_init(&host));
        game_notify::set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());
        CHECK(fake.warnings == 0);

        CHECK(game_notify_push(kKindSms, "Alex", "hello", 4000, std::string(), 0u));
        game_notify_tick(false);
        CHECK(game.new_calls == 0);
        CHECK(game.list_count() == 0);
        CHECK(game_notify_available());  // still retrying while the item is live

        g_now += 4000;
        game_notify_tick(false);
        CHECK(!game_notify_available());
        CHECK(fake.warnings == 1);
        CHECK(fake.logs.find("falling back") != std::string::npos);
        CHECK(!game_notify_push(kKindSms, "Alex", "hello", 4000, std::string(), 0u));
        const int lines = fake.log_lines;
        game_notify_tick(false);
        CHECK(fake.log_lines == lines);
        game_notify_shutdown();
        g_fake_host = nullptr;
        game_notify::set_clock_for_tests(nullptr);
        game.destroy();
    }

    // --- Guarded lock call faults: disable once, no crash --------------------------------
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        game.lock_faults = true;
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 400000;
        CHECK(game_notify_init(&host));
        game_notify::set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());
        CHECK(game_notify_push(kKindCall, "Alex is calling you", "Incoming voice call", 6000, std::string(), 0u));
        game_notify_tick(false);
        CHECK(!game_notify_available());
        CHECK(fake.warnings == 1);
        CHECK(fake.logs.find("faulted") != std::string::npos);
        CHECK(fake.logs.find("falling back") != std::string::npos);
        CHECK(!game_notify_push(kKindCall, "Alex is calling you", "Incoming voice call", 6000, std::string(), 0u));
        game_notify_shutdown();
        CHECK(game.list_count() == 0);
        g_fake_host = nullptr;
        game_notify::set_clock_for_tests(nullptr);
        game.destroy();
    }

    // --- Binding present but registry empty (groups == 0): graceful no-crash ------------
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake, false));
        if (!game.ok()) return;
        game.registry_empty = true;
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 500000;
        CHECK(game_notify_init(&host));
        game_notify::set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());
        CHECK(!game_notify_push(kKindSms, "Alex", "   ", 4000, std::string(), 0u));
        CHECK(game_notify_push(kKindSms, "Alex", "hello", 4000, std::string(), 0u));
        game_notify_tick(false);
        CHECK(game.new_calls == 0);
        g_now += 4000;
        game_notify_tick(false);
        CHECK(!game_notify_available());
        game_notify_shutdown();
        g_fake_host = nullptr;
        game_notify::set_clock_for_tests(nullptr);
        game.destroy();
    }
}

uint64_t feed_msg(const FakeGame& game, const FakeHost& fake, uint32_t index) {
    const uint64_t outer = game.element(index);
    if (outer == 0) return 0;
    return fake.rd<uint64_t>(outer + 8u);
}

uint64_t feed_picture(const FakeGame& game, const FakeHost& fake, uint32_t index) {
    const uint64_t msg = feed_msg(game, fake, index);
    return msg ? fake.rd<uint64_t>(msg + 0x38u) : 0;
}

uint32_t joaat_ref(std::string_view text) {
    uint32_t hash = 0u;
    for (const char ch : text) {
        unsigned char byte = static_cast<unsigned char>(ch);
        if (byte >= 'A' && byte <= 'Z') byte = static_cast<unsigned char>(byte - 'A' + 'a');
        hash += static_cast<uint32_t>(byte);
        hash += (hash << 10u);
        hash ^= (hash >> 6u);
    }
    hash += (hash << 3u);
    hash ^= (hash >> 11u);
    hash += (hash << 15u);
    return hash;
}

std::vector<uint8_t> make_rgba(uint16_t width, uint16_t height, uint8_t seed = 1) {
    std::vector<uint8_t> out(static_cast<size_t>(width) * height * 4u);
    for (size_t i = 0; i < out.size(); ++i) {
        out[i] = static_cast<uint8_t>(seed + i * 7u);
    }
    return out;
}

void check_prompt_create(const FakeHost& fake, size_t start, uint64_t handle) {
    CHECK(fake.native_calls.size() == start + 7);
    if (fake.native_calls.size() < start + 7) return;
    CHECK(fake.native_calls[start].hash == kPromptRegisterBegin);
    CHECK(fake.native_calls[start].args.empty());
    CHECK(fake.native_calls[start + 1].hash == kPromptSetType);
    CHECK(fake.native_calls[start + 1].args == (std::vector<uint64_t>{handle, 7u}));
    CHECK(fake.native_calls[start + 2].hash == kPromptSetType);
    CHECK(fake.native_calls[start + 2].args == (std::vector<uint64_t>{handle, 17u}));
    CHECK(fake.native_calls[start + 3].hash == kPromptSetControlAction);
    CHECK(fake.native_calls[start + 3].args ==
          (std::vector<uint64_t>{handle, kPromptActionPhone}));
    CHECK(fake.native_calls[start + 4].hash == kPromptSetStandardMode);
    CHECK(fake.native_calls[start + 4].args == (std::vector<uint64_t>{handle, 0u}));
    CHECK(fake.native_calls[start + 5].hash == kPromptSetAttribute);
    CHECK(fake.native_calls[start + 5].args == (std::vector<uint64_t>{handle, 68u, 1u}));
    CHECK(fake.native_calls[start + 6].hash == kPromptEndRegistration);
    CHECK(fake.native_calls[start + 6].args == (std::vector<uint64_t>{handle}));
}

void test_message_activation_and_prompt() {
    using namespace game_notify;

    // --- Basic publish, prompt create, take (deferred removal), pending take ----
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 800000;
        CHECK(game_notify_init(&host));
        set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());
        CHECK(fake.native_calls.empty());
        CHECK(!game_notify_has_message());
        std::string channel;
        CHECK(!game_notify_take_message(channel));

        // Calls with a channel do not count as message notifications or show the prompt.
        CHECK(game_notify_push(kKindCall, "Alex is calling you", "Incoming voice call", 6000,
                               "call-chan", 0u));
        CHECK(!game_notify_has_message());
        CHECK(!game_notify_take_message(channel));
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        CHECK(fake.native_calls.empty());
        g_now += 6000;
        game_notify_tick(false);
        CHECK(game.list_count() == 0);
        CHECK(fake.native_calls.empty());

        g_now = 900000;
        CHECK(game_notify_push(kKindSms, "Alex", "hello there", 4500, "chan-1", 0u));
        CHECK(game_notify_has_message());
        CHECK(fake.native_calls.empty());  // pending: prompt only for published messages
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        CHECK(game_notify_available());
        check_prompt_create(fake, 0, 0x77AA);

        // take_message: no game call from the non-script thread; removal deferred to tick.
        const size_t removed_before_take = game.removed_calls.size();
        CHECK(game_notify_take_message(channel));
        CHECK(channel == "chan-1");
        CHECK(!game_notify_has_message());
        CHECK(game.list_count() == 1);
        CHECK(game.removed_calls.size() == removed_before_take);
        CHECK(fake.native_calls.size() == 7);
        game_notify_tick(false);
        CHECK(game.list_count() == 0);
        CHECK(game.removed_calls.size() == removed_before_take + 1);
        CHECK(fake.native_calls.size() == 8);
        CHECK(fake.native_calls[7].hash == kPromptDelete);
        CHECK(fake.native_calls[7].args == (std::vector<uint64_t>{0x77AA}));
        CHECK(!game_notify_take_message(channel));

        // Pending take: dropped before it is ever published.
        CHECK(game_notify_push(kKindSms, "Sam", "pending", 4500, "chan-pending", 0u));
        CHECK(game_notify_has_message());
        CHECK(game_notify_take_message(channel));
        CHECK(channel == "chan-pending");
        CHECK(!game_notify_has_message());
        const size_t calls_before = fake.native_calls.size();
        const size_t removed_before_pending = game.removed_calls.size();
        game_notify_tick(false);
        CHECK(game.list_count() == 0);
        CHECK(game.removed_calls.size() == removed_before_pending);
        CHECK(fake.native_calls.size() == calls_before);

        // Newest by uid; prompt stays while another message is live.
        g_now = 1000000;
        CHECK(game_notify_push(kKindSms, "A", "msg A", 4000, "chA", 0u));
        CHECK(game_notify_push(kKindSms, "B", "msg B", 4000, "chB", 0u));
        const size_t before_create = fake.native_calls.size();
        game_notify_tick(false);
        CHECK(game.list_count() == 2);
        check_prompt_create(fake, before_create, 0x77AB);
        const size_t after_create = fake.native_calls.size();
        CHECK(game_notify_take_message(channel));
        CHECK(channel == "chB");
        CHECK(game_notify_has_message());
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        CHECK(fake.native_calls.size() == after_create);
        CHECK(game_notify_take_message(channel));
        CHECK(channel == "chA");
        CHECK(!game_notify_has_message());
        game_notify_tick(false);
        CHECK(game.list_count() == 0);
        CHECK(fake.native_calls.size() == after_create + 1);
        CHECK(fake.native_calls.back().hash == kPromptDelete);
        CHECK(fake.native_calls.back().args == (std::vector<uint64_t>{0x77AB}));

        // phone_up: no prompt while the phone is up; recreates when it goes away.
        g_now = 1100000;
        const size_t phone_base = fake.native_calls.size();
        CHECK(game_notify_push(kKindSms, "C", "msg C", 4000, "chC", 0u));
        game_notify_tick(true);
        CHECK(game.list_count() == 1);
        CHECK(fake.native_calls.size() == phone_base);
        game_notify_tick(false);
        CHECK(fake.native_calls.size() == phone_base + 7);
        const uint64_t handle3 = fake.next_prompt_handle - 1u;
        check_prompt_create(fake, phone_base, handle3);
        const size_t calls_with_prompt = fake.native_calls.size();
        game_notify_tick(true);
        CHECK(fake.native_calls.size() == calls_with_prompt + 1);
        CHECK(fake.native_calls.back().hash == kPromptDelete);
        CHECK(fake.native_calls.back().args == (std::vector<uint64_t>{handle3}));
        const size_t calls_after_delete = fake.native_calls.size();
        game_notify_tick(false);
        CHECK(fake.native_calls.size() == calls_after_delete + 7);
        const uint64_t handle4 = fake.next_prompt_handle - 1u;
        check_prompt_create(fake, calls_after_delete, handle4);
        CHECK(game_notify_available());

        // Shutdown deletes the prompt first and removes the feed row.
        const size_t calls_before_shutdown = fake.native_calls.size();
        game_notify_shutdown();
        CHECK(fake.native_calls.size() == calls_before_shutdown + 1);
        CHECK(fake.native_calls.back().hash == kPromptDelete);
        CHECK(fake.native_calls.back().args == (std::vector<uint64_t>{handle4}));
        CHECK(game.list_count() == 0);
        CHECK(!game_notify_available());
        CHECK(!game_notify_has_message());
        CHECK(!game_notify_push(kKindSms, "C", "msg C", 4000, "chC", 0u));
        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }

    // --- Prompt native failure (set_attribute) -> delete + warn once + disable ----
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        fake.fail_native_hash = kPromptSetAttribute;
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 900000;
        CHECK(game_notify_init(&host));
        set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());
        CHECK(game_notify_push(kKindSms, "Alex", "hi", 4000, "chanX", 0u));
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        CHECK(fake.warnings == 1);
        CHECK(fake.logs.find("prompt") != std::string::npos);
        CHECK(fake.native_calls.size() == 7);
        CHECK(fake.native_calls[5].hash == kPromptSetAttribute);
        CHECK(fake.native_calls[6].hash == kPromptDelete);
        CHECK(fake.native_calls[6].args == (std::vector<uint64_t>{0x77AA}));
        const size_t after = fake.native_calls.size();
        game_notify_tick(false);
        CHECK(fake.native_calls.size() == after);  // never retried
        CHECK(game_notify_has_message());
        std::string ch;
        CHECK(game_notify_take_message(ch));
        CHECK(ch == "chanX");
        game_notify_tick(false);
        CHECK(game.list_count() == 0);
        CHECK(fake.native_calls.size() == after);  // prompt was never live; no delete call
        game_notify_shutdown();
        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }

    // --- register_begin returns handle 0 -> warn once, stop retrying ---------------
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        fake.prompt_register_returns_zero = true;
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 910000;
        CHECK(game_notify_init(&host));
        set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());
        CHECK(game_notify_push(kKindSms, "Alex", "hi", 4000, "zero", 0u));
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        CHECK(fake.warnings == 1);
        CHECK(fake.native_calls.size() == 1);
        CHECK(fake.native_calls[0].hash == kPromptRegisterBegin);
        game_notify_tick(false);
        CHECK(fake.native_calls.size() == 1);
        CHECK(fake.warnings == 1);
        game_notify_shutdown();
        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }

    // --- prompt delete failure -> warn once, prompt disabled (no recreate) ----------
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        fake.fail_native_hash = kPromptDelete;
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 915000;
        CHECK(game_notify_init(&host));
        set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());
        CHECK(game_notify_push(kKindSms, "Alex", "hi", 4000, "dfail", 0u));
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        check_prompt_create(fake, 0, 0x77AA);
        CHECK(fake.warnings == 0);
        game_notify_tick(true);
        CHECK(game.list_count() == 1);
        CHECK(fake.native_calls.size() == 8);
        CHECK(fake.native_calls[7].hash == kPromptDelete);
        CHECK(fake.warnings == 1);
        CHECK(fake.logs.find("prompt") != std::string::npos);
        game_notify_tick(false);
        CHECK(fake.native_calls.size() == 8);  // prompt disabled: not recreated
        CHECK(game.list_count() == 1);
        game_notify_shutdown();
        CHECK(game.list_count() == 0);
        CHECK(fake.native_calls.size() == 8);
        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }

    // --- on_script_thread false and missing natives: never invoke, warn once --------
    for (const bool have_natives : {true, false}) {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        if (have_natives) {
            fake.natives_on_script_thread = false;
        } else {
            fake.include_natives = false;
        }
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 920000;
        CHECK(game_notify_init(&host));
        set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());
        CHECK(game_notify_push(kKindSms, "Alex", "hi", 4000, "quiet", 0u));
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        CHECK(fake.native_calls.empty());
        CHECK(fake.warnings == 1);
        CHECK(fake.logs.find("prompt") != std::string::npos);
        game_notify_tick(false);
        CHECK(fake.warnings == 1);
        CHECK(fake.native_calls.empty());
        game_notify_shutdown();
        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }
}

void test_avatar_picture_registration() {
    using namespace game_notify;
    CHECK(joaat_ref("on_off") == 0x471B54F1u);

    reset_global();
    reset_text_pool_for_tests();
    FakeHost fake;
    FakeGame game;
    CHECK(game.setup(fake));
    if (!game.ok()) return;
    const uint64_t image_base = reinterpret_cast<uintptr_t>(game.image);
    pengvin_host_api_t host = make_host(fake);
    host.title_base = reinterpret_cast<uintptr_t>(game.image);
    host.title_image_size = static_cast<uint32_t>(game.image_size);
    g_fake_host = &fake;
    g_now = 1200000;
    CHECK(game_notify_init(&host));
    set_clock_for_tests(&fake_clock);
    game_notify_tick(false);
    CHECK(game_notify_available());

    const int lock_before_picture = game.lock_calls;
    const std::vector<uint8_t> img = make_rgba(2, 2);
    game_notify_set_image(0, 2, 2, img);
    game_notify_set_image(5, 0, 2, std::vector<uint8_t>());
    game_notify_set_image(5, 2, 2, std::vector<uint8_t>(15, 1));
    game_notify_set_image(42, 2, 2, img);

    CHECK(game_notify_push(kKindSms, "Alex", "hello", 4000, std::string(), 42u));
    game_notify_tick(false);
    CHECK(game_notify_available());
    const uint64_t expected_key = picture_key_for_name("vicord_av_42");
    const uint32_t expected_texture_hash = joaat_ref("vicord_av_42");

    CHECK(game.key_exists_calls == 1);
    CHECK(game.last_key_exists_store == image_base + kRvaPictureStore);
    CHECK(game.last_key_exists_key == expected_key);
    CHECK(fake.run_guarded_calls == 1);
    CHECK(g_create_tex.calls == 1);
    CHECK(g_create_tex.a0 == 0u);
    const uint8_t expected_desc[16] = {2, 0, 2, 0, 1, 0, 1, 0x1C,
                                       0xFF, 0, 1, 0, 0, 0, 0, 0};
    CHECK(std::memcmp(g_create_tex.desc, expected_desc, 16) == 0);
    CHECK(g_create_tex.a2 == 0u);
    CHECK(g_create_tex.a3 == 2u);
    const void* source_pixels = nullptr;
    uint64_t source_size = 0;
    std::memcpy(&source_pixels, g_create_tex.source, 8);
    std::memcpy(&source_size, g_create_tex.source + 8, 8);
    CHECK(source_pixels != nullptr);
    CHECK(source_size == 16u);
    // The texture pixels are circular-masked (2x2: all four pixels get the same ~0.793
    // antialias coverage); RGB stays untouched and alpha is multiplied by the coverage.
    const uint8_t masked_2x2[16] = {1, 8, 15, 17, 29, 36, 43, 40,
                                    57, 64, 71, 62, 85, 92, 99, 84};
    CHECK(g_create_tex_pixels.size() == 16u &&
          std::memcmp(g_create_tex_pixels.data(), masked_2x2, sizeof(masked_2x2)) == 0);
    for (int i = 16; i < 40; ++i) CHECK(g_create_tex.source[i] == 0);
    CHECK(g_create_tex.a5 == 8u);
    CHECK(g_create_tex.a6 == 0u);
    for (int i = 0; i < 0x30; ++i) CHECK(g_create_tex.extra[i] == 0);
    CHECK(g_create_tex.a8 == 0u);
    CHECK(g_create_tex.a9 == nullptr);

    CHECK(game.allocate_calls == 1);
    CHECK(game.last_alloc_size == 0x40u);
    CHECK(game.make_dict_calls == 1);
    CHECK(game.add_texture_calls == 1);
    CHECK(game.last_add_hash == expected_texture_hash);
    CHECK(game.last_add_texture != 0u);
    CHECK(game.last_add_dict != 0u);
    CHECK(game.register_dict_calls == 1);
    CHECK(game.last_reg_store_ptr != 0u);
    CHECK(game.last_reg_slot_ptr != 0u);
    CHECK(game.last_reg_store_initial == image_base + kRvaPictureStore);
    CHECK(game.last_reg_slot_initial == 0x3FFFFFu);
    CHECK(game.last_reg_key == expected_key);
    CHECK(game.last_reg_dict == game.last_add_dict);
    CHECK(game.last_reg_slot_written == 7u);
    CHECK(game.release_texture_calls == 0);
    CHECK(fake.warnings == 0);

    CHECK(game.list_count() == 1);
    CHECK(feed_picture(game, fake, 0) == expected_key);
    CHECK(game.lock_calls == game.unlock_calls);
    CHECK(game.lock_calls > lock_before_picture);

    // Second notification with the same avatar id reuses the cached picture key.
    CHECK(game_notify_push(kKindSms, "Alex", "second", 4000, std::string(), 42u));
    game_notify_tick(false);
    CHECK(game.list_count() == 2);
    CHECK(feed_picture(game, fake, 1) == expected_key);
    CHECK(g_create_tex.calls == 1);
    CHECK(game.key_exists_calls == 1);
    CHECK(game.allocate_calls == 1);
    CHECK(game.register_dict_calls == 1);
    CHECK(fake.run_guarded_calls == 1);

    // Unknown avatar image -> waits for grace, then publishes with the stock picture.
    const uint64_t unknown_start = g_now;
    CHECK(game_notify_push(kKindSms, "Alex", "unknown", 4000, std::string(), 77u));
    game_notify_tick(false);
    CHECK(game.list_count() == 2);
    CHECK(fake.warnings == 0);
    g_now = unknown_start + 1500;
    game_notify_tick(false);
    CHECK(game.list_count() == 3);
    CHECK(feed_picture(game, fake, 2) == kDefaultPictureKey);
    CHECK(g_create_tex.calls == 1);
    CHECK(game.key_exists_calls == 1);
    CHECK(fake.warnings == 1);

    // Avatar 0 -> stock picture immediately.
    CHECK(game_notify_push(kKindSms, "Alex", "no avatar", 4000, std::string(), 0u));
    game_notify_tick(false);
    CHECK(game.list_count() == 4);
    CHECK(feed_picture(game, fake, 3) == kDefaultPictureKey);
    CHECK(g_create_tex.calls == 1);

    // key_exists true: reuse the existing game picture without creating anything.
    game_notify_set_image(55, 2, 2, img);
    const uint64_t key55 = picture_key_for_name("vicord_av_55");
    game.existing_picture_keys.insert(key55);
    CHECK(game_notify_push(kKindSms, "Sam", "already there", 4000, std::string(), 55u));
    game_notify_tick(false);
    CHECK(game.list_count() == 5);
    CHECK(feed_picture(game, fake, 4) == key55);
    CHECK(game.key_exists_calls == 2);
    CHECK(g_create_tex.calls == 1);
    CHECK(game.allocate_calls == 1);
    CHECK(game.register_dict_calls == 1);
    CHECK(fake.warnings == 1);

    // Shutdown releases the inserted picture (slot_holders/remove_slot/dict dtor).
    game_notify_shutdown();
    CHECK(game.list_count() == 0);
    CHECK(game.slot_holders_calls == 1);
    CHECK(game.last_slot_holders_store == image_base + kRvaPictureStore);
    CHECK(game.last_slot_holders_slot == 7u);
    CHECK(game.dict_dtor_calls == 1);
    CHECK(game.last_dtor_dict == game.last_reg_dict);
    CHECK(game.last_dtor_arg == 1);
    CHECK(game.remove_slot_calls == 1);
    CHECK(game.last_remove_store_value == image_base + kRvaPictureStore);
    CHECK(game.last_remove_slot == 7u);
    CHECK(game.lock_calls == game.unlock_calls);

    g_fake_host = nullptr;
    set_clock_for_tests(nullptr);
    game.destroy();
}

void test_avatar_picture_fallbacks_and_lru() {
    using namespace game_notify;
    const std::vector<uint8_t> img = make_rgba(2, 2);

    // --- Store vtable mismatch: warn once, fall back to stock picture ----------------
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        const uint64_t image_base = reinterpret_cast<uintptr_t>(game.image);
        fake.wr<uint64_t>(image_base + kRvaPictureStore, 0ull);
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 1300000;
        CHECK(game_notify_init(&host));
        set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());
        game_notify_set_image(10, 2, 2, img);
        CHECK(game_notify_push(kKindSms, "Alex", "hello", 4000, std::string(), 10u));
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        CHECK(feed_picture(game, fake, 0) == kDefaultPictureKey);
        CHECK(fake.warnings == 1);
        CHECK(fake.logs.find("picture") != std::string::npos);
        CHECK(g_create_tex.calls == 0);
        CHECK(game.key_exists_calls == 0);
        game_notify_set_image(11, 2, 2, make_rgba(2, 2, 2));
        CHECK(game_notify_push(kKindSms, "Alex", "hello2", 4000, std::string(), 11u));
        game_notify_tick(false);
        CHECK(game.list_count() == 2);
        CHECK(feed_picture(game, fake, 1) == kDefaultPictureKey);
        CHECK(fake.warnings == 1);
        CHECK(g_create_tex.calls == 0);
        game_notify_shutdown();
        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }

    // --- Missing picture symbol prologue: fall back to stock picture ----------------
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        std::memset(game.image + kRvaPictureKeyExists, 0, 4);
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 1310000;
        CHECK(game_notify_init(&host));
        set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());
        game_notify_set_image(12, 2, 2, img);
        CHECK(game_notify_push(kKindSms, "Alex", "hello", 4000, std::string(), 12u));
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        CHECK(feed_picture(game, fake, 0) == kDefaultPictureKey);
        CHECK(fake.warnings == 1);
        CHECK(fake.logs.find("picture") != std::string::npos);
        CHECK(g_create_tex.calls == 0);
        game_notify_shutdown();
        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }

    // --- Missing memory_ext.run_guarded: fall back to stock picture ------------------
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        fake.include_memory_ext = false;
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 1320000;
        CHECK(game_notify_init(&host));
        set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());
        game_notify_set_image(13, 2, 2, img);
        CHECK(game_notify_push(kKindSms, "Alex", "hello", 4000, std::string(), 13u));
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        CHECK(feed_picture(game, fake, 0) == kDefaultPictureKey);
        CHECK(fake.warnings == 1);
        CHECK(fake.logs.find("picture") != std::string::npos);
        CHECK(g_create_tex.calls == 0);
        game_notify_shutdown();
        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }

    // --- create_texture returns null: warn once, no retry for that image -------------
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        g_create_texture_null_result = true;
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 1330000;
        CHECK(game_notify_init(&host));
        set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());
        game_notify_set_image(20, 2, 2, img);
        CHECK(game_notify_push(kKindSms, "Alex", "hello", 4000, std::string(), 20u));
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        CHECK(feed_picture(game, fake, 0) == kDefaultPictureKey);
        CHECK(fake.warnings == 1);
        CHECK(g_create_tex.calls == 1);
        CHECK(game.allocate_calls == 0);
        CHECK(game.release_texture_calls == 0);
        CHECK(game_notify_push(kKindSms, "Alex", "hello2", 4000, std::string(), 20u));
        game_notify_tick(false);
        CHECK(game.list_count() == 2);
        CHECK(feed_picture(game, fake, 1) == kDefaultPictureKey);
        CHECK(g_create_tex.calls == 1);  // failed image is not retried
        CHECK(fake.warnings == 1);
        game_notify_shutdown();
        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }

    // --- allocate returns null: release texture, fall back ---------------------------
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        game.allocate_returns_null = true;
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 1340000;
        CHECK(game_notify_init(&host));
        set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());
        game_notify_set_image(21, 2, 2, img);
        CHECK(game_notify_push(kKindSms, "Alex", "hello", 4000, std::string(), 21u));
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        CHECK(feed_picture(game, fake, 0) == kDefaultPictureKey);
        CHECK(fake.warnings == 1);
        CHECK(g_create_tex.calls == 1);
        CHECK(game.allocate_calls == 1);
        CHECK(game.release_texture_calls == 1);
        CHECK(game.last_release_texture != 0);
        CHECK(game.add_texture_calls == 0);
        game_notify_shutdown();
        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }

    // --- add_texture refuses: drop dictionary + release texture ----------------------
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        game.add_texture_result = false;
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 1350000;
        CHECK(game_notify_init(&host));
        set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());
        game_notify_set_image(22, 2, 2, img);
        CHECK(game_notify_push(kKindSms, "Alex", "hello", 4000, std::string(), 22u));
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        CHECK(feed_picture(game, fake, 0) == kDefaultPictureKey);
        CHECK(fake.warnings == 1);
        CHECK(g_create_tex.calls == 1);
        CHECK(game.allocate_calls == 1);
        CHECK(game.make_dict_calls == 1);
        CHECK(game.add_texture_calls == 1);
        CHECK(game.dict_dtor_calls == 1);
        CHECK(game.last_dtor_dict == game.last_add_dict);
        CHECK(game.release_texture_calls == 1);
        game_notify_shutdown();
        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }

    // --- register_dictionary refuses (slot unchanged): drop dictionary ---------------
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        game.register_dictionary_fails = true;
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 1360000;
        CHECK(game_notify_init(&host));
        set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());
        game_notify_set_image(23, 2, 2, img);
        CHECK(game_notify_push(kKindSms, "Alex", "hello", 4000, std::string(), 23u));
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        CHECK(feed_picture(game, fake, 0) == kDefaultPictureKey);
        CHECK(fake.warnings == 1);
        CHECK(game.register_dict_calls == 1);
        CHECK(game.last_reg_slot_written == 0u);
        CHECK(game.dict_dtor_calls == 1);
        CHECK(game.last_dtor_dict == game.last_reg_dict);
        CHECK(game.release_texture_calls == 0);
        game_notify_shutdown();
        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }

    // --- LRU (32 images) and 4MB budget eviction, oversized inputs rejected ----------
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 1370000;
        CHECK(game_notify_init(&host));
        set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());

        const auto small = make_rgba(2, 2, 3);
        for (uint32_t id = 1000; id <= 1032; ++id) {
            game_notify_set_image(id, 2, 2, small);
        }
        CHECK(game_notify_push(kKindSms, "A", "evicted", 30000, std::string(), 1000u));
        game_notify_tick(false);
        CHECK(game.list_count() == 0);  // evicted image: wait for grace
        g_now += 1500;
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        CHECK(feed_picture(game, fake, 0) == kDefaultPictureKey);
        CHECK(g_create_tex.calls == 0);
        CHECK(fake.warnings == 1);

        CHECK(game_notify_push(kKindSms, "A", "kept", 30000, std::string(), 1032u));
        game_notify_tick(false);
        CHECK(game.list_count() == 2);
        CHECK(feed_picture(game, fake, 1) == picture_key_for_name("vicord_av_1032"));
        CHECK(g_create_tex.calls == 1);

        const std::vector<uint8_t> big(1024u * 1024u * 4u, 7);
        game_notify_set_image(2000, 1024, 1024, big);
        game_notify_set_image(2001, 2, 2, small);
        CHECK(game_notify_push(kKindSms, "B", "big evicted", 30000, std::string(), 2000u));
        game_notify_tick(false);
        CHECK(game.list_count() == 2);
        g_now += 1500;
        game_notify_tick(false);
        CHECK(game.list_count() == 3);
        CHECK(feed_picture(game, fake, 2) == kDefaultPictureKey);
        CHECK(g_create_tex.calls == 1);
        CHECK(game_notify_push(kKindSms, "C", "small kept", 30000, std::string(), 2001u));
        game_notify_tick(false);
        CHECK(game.list_count() == 4);
        CHECK(feed_picture(game, fake, 3) == picture_key_for_name("vicord_av_2001"));
        CHECK(g_create_tex.calls == 2);

        const std::vector<uint8_t> huge(2048u * 2048u * 4u, 9);
        game_notify_set_image(2002, 2048, 2048, huge);
        game_notify_set_image(2003, 2, 2, std::vector<uint8_t>(15, 1));
        game_notify_set_image(2004, 5000, 1, std::vector<uint8_t>(5000u * 4u, 1));
        CHECK(game_notify_push(kKindSms, "D", "oversize", 30000, std::string(), 2002u));
        game_notify_tick(false);
        CHECK(game.list_count() == 4);
        g_now += 1500;
        game_notify_tick(false);
        CHECK(game.list_count() == 5);
        CHECK(feed_picture(game, fake, 4) == kDefaultPictureKey);
        CHECK(game_notify_push(kKindSms, "E", "badsize", 30000, std::string(), 2003u));
        game_notify_tick(false);
        CHECK(game.list_count() == 5);
        g_now += 1500;
        game_notify_tick(false);
        CHECK(game.list_count() == 6);
        CHECK(feed_picture(game, fake, 5) == kDefaultPictureKey);
        CHECK(game_notify_push(kKindSms, "F", "wide", 30000, std::string(), 2004u));
        game_notify_tick(false);
        CHECK(game.list_count() == 6);
        g_now += 1500;
        game_notify_tick(false);
        CHECK(game.list_count() == 7);
        CHECK(feed_picture(game, fake, 6) == kDefaultPictureKey);
        CHECK(g_create_tex.calls == 2);
        CHECK(fake.warnings == 1);  // timeout warning logged once

        game_notify_shutdown();
        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }
}

int count_substr(const std::string& haystack, const std::string& needle) {
    if (needle.empty()) return 0;
    int count = 0;
    size_t pos = 0;
    while ((pos = haystack.find(needle, pos)) != std::string::npos) {
        ++count;
        pos += needle.size();
    }
    return count;
}

void test_avatar_publish_grace_and_diagnostics() {
    using namespace game_notify;
    constexpr uint64_t kGrace = 1500u;

    // --- (a) image arrives 200 ms later: pending until then, publishes with key ---------
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 1400000;
        CHECK(game_notify_init(&host));
        set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());

        CHECK(game_notify_push(kKindSms, "Alex", "hello", 1000, std::string(), 77u));
        game_notify_tick(false);
        CHECK(game.list_count() == 0);  // image not stored yet: stays pending
        CHECK(g_create_tex.calls == 0);
        CHECK(game.key_exists_calls == 0);
        CHECK(fake.warnings == 0);

        g_now += 100;
        game_notify_tick(false);
        CHECK(game.list_count() == 0);

        g_now += 100;  // t = enqueue + 200
        game_notify_set_image(77, 2, 2, make_rgba(2, 2));
        CHECK(count_substr(fake.logs, "avatar image stored 2x2") == 1);
        game_notify_tick(false);
        const uint64_t publish_time = g_now;
        CHECK(game.list_count() == 1);
        const uint64_t key77 = picture_key_for_name("vicord_av_77");
        CHECK(feed_picture(game, fake, 0) == key77);
        CHECK(g_create_tex.calls == 1);
        CHECK(fake.warnings == 0);
        CHECK(fake.log_lines == 2);  // two INFO diagnostics, no warnings
        CHECK(fake.logs.find("native notification picture: avatar image stored 2x2") !=
              std::string::npos);
        CHECK(fake.logs.find(
                  "native notification picture: avatar picture registered (key 0x") !=
              std::string::npos);
        char key_buf[32];
        std::snprintf(key_buf, sizeof(key_buf), "%016llX",
                      static_cast<unsigned long long>(key77));
        CHECK(fake.logs.find(key_buf) != std::string::npos);

        // Expiry starts at publish (t + duration 1000), not at enqueue.
        g_now = publish_time + 999;
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        g_now = publish_time + 1000;
        game_notify_tick(false);
        CHECK(game.list_count() == 0);

        // INFO diagnostics are one-time: a second image and registration do not log again.
        g_now = publish_time + 5000;
        game_notify_set_image(78, 2, 2, make_rgba(2, 2, 4));
        CHECK(count_substr(fake.logs, "avatar image stored") == 1);
        CHECK(game_notify_push(kKindSms, "Sam", "second", 2000, std::string(), 77u));
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        CHECK(feed_picture(game, fake, 0) == key77);
        CHECK(game_notify_push(kKindSms, "Sam", "third", 2000, std::string(), 78u));
        game_notify_tick(false);
        CHECK(game.list_count() == 2);
        CHECK(feed_picture(game, fake, 1) == picture_key_for_name("vicord_av_78"));
        CHECK(count_substr(fake.logs, "avatar image stored") == 1);
        CHECK(count_substr(fake.logs, "avatar picture registered") == 1);
        CHECK(fake.warnings == 0);
        game_notify_shutdown();
        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }

    // --- (b) image never arrives: pending until grace, then stock picture + 1 warning ---
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 1500000;
        CHECK(game_notify_init(&host));
        set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());

        CHECK(game_notify_push(kKindSms, "Alex", "waiting", 1000, std::string(), 88u));
        const uint64_t enqueue_time = g_now;
        game_notify_tick(false);
        CHECK(game.list_count() == 0);
        CHECK(fake.warnings == 0);

        // Ticks keep running while waiting (tick_needed stays true; no set_image wake).
        g_now = enqueue_time + 1000;
        game_notify_tick(false);
        CHECK(game.list_count() == 0);
        g_now = enqueue_time + kGrace - 1;
        game_notify_tick(false);
        CHECK(game.list_count() == 0);
        CHECK(fake.warnings == 0);

        g_now = enqueue_time + kGrace;
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        CHECK(feed_picture(game, fake, 0) == kDefaultPictureKey);
        CHECK(g_create_tex.calls == 0);
        CHECK(game.key_exists_calls == 0);
        CHECK(fake.warnings == 1);
        CHECK(fake.logs.find("avatar picture not available after wait; using default picture") !=
              std::string::npos);

        // Expiry starts at publish (grace deadline + duration 1000).
        const uint64_t publish_time = g_now;
        g_now = publish_time + 999;
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        g_now = publish_time + 1000;
        game_notify_tick(false);
        CHECK(game.list_count() == 0);

        // A second timed-out image logs no second timeout warning.
        g_now = publish_time + 5000;
        CHECK(game_notify_push(kKindSms, "Sam", "waiting2", 1000, std::string(), 89u));
        const uint64_t second_enqueue = g_now;
        game_notify_tick(false);
        CHECK(game.list_count() == 0);
        g_now = second_enqueue + kGrace;
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        CHECK(feed_picture(game, fake, 0) == kDefaultPictureKey);
        CHECK(fake.warnings == 1);
        game_notify_shutdown();
        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }

    // --- (c) avatar id 0 publishes immediately -----------------------------------------
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 1700000;
        CHECK(game_notify_init(&host));
        set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());
        CHECK(game_notify_push(kKindSms, "Alex", "plain", 1000, std::string(), 0u));
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        CHECK(feed_picture(game, fake, 0) == kDefaultPictureKey);
        CHECK(fake.warnings == 0);
        CHECK(g_create_tex.calls == 0);
        g_now += 999;
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        g_now += 1;
        game_notify_tick(false);
        CHECK(game.list_count() == 0);
        game_notify_shutdown();
        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }

    // --- (d) waiting longer than duration does not expire; expiry starts at publish ----
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 1800000;
        CHECK(game_notify_init(&host));
        set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());

        CHECK(game_notify_push(kKindSms, "Alex", "slow image", 1000, std::string(), 90u));
        const uint64_t enqueue_time = g_now;
        game_notify_tick(false);
        CHECK(game.list_count() == 0);
        g_now = enqueue_time + 1200;  // past duration 1000, still before grace 1500
        game_notify_tick(false);
        CHECK(game.list_count() == 0);  // must not expire while waiting for the avatar
        CHECK(fake.warnings == 0);

        game_notify_set_image(90, 2, 2, make_rgba(2, 2));
        game_notify_tick(false);
        const uint64_t publish_time = g_now;
        CHECK(game.list_count() == 1);
        CHECK(feed_picture(game, fake, 0) == picture_key_for_name("vicord_av_90"));
        CHECK(fake.warnings == 0);

        g_now = publish_time + 999;
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        g_now = publish_time + 1000;
        game_notify_tick(false);
        CHECK(game.list_count() == 0);
        game_notify_shutdown();
        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }
}

void test_picture_override_hooks() {
    using namespace game_notify;
    auto detour_ptr = [](auto fn) {
        uintptr_t addr = 0;
        std::memcpy(&addr, &fn, sizeof(addr));
        return addr;
    };
    auto find_detour = [](const FakeHost& f, uintptr_t target)
        -> const FakeHost::DetourInstallRec* {
        for (const auto& rec : f.detour_installs) {
            if (rec.desc.target == target) return &rec;
        }
        return nullptr;
    };

    // --- Installed on first picture resolve; hooks serve our keys and forward others ---
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        const uint64_t image_base = reinterpret_cast<uintptr_t>(game.image);
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 1900000;
        CHECK(game_notify_init(&host));
        set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());
        CHECK(fake.detour_installs.size() == 1);  // CText detour only so far
        CHECK(fake.detour_installs[0].desc.target == image_base + kCtextGetRva);

        game_notify_set_image(42, 2, 2, make_rgba(2, 2));
        CHECK(game_notify_push(kKindSms, "Alex", "hello", 4000, std::string(), 42u));
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        const uint64_t key42 = picture_key_for_name("vicord_av_42");
        CHECK(feed_picture(game, fake, 0) == key42);
        CHECK(fake.warnings == 0);
        CHECK(fake.detour_installs.size() == 4);
        const auto* asset = find_detour(fake, image_base + kRvaAssetOverride);
        const auto* ready = find_detour(fake, image_base + kRvaPictureReady);
        const auto* size = find_detour(fake, image_base + kRvaPictureSize);
        CHECK(asset != nullptr);
        CHECK(ready != nullptr);
        CHECK(size != nullptr);
        if (!asset || !ready || !size) return;
        CHECK(asset->result == PENGVIN_HOOK_OK);
        CHECK(ready->result == PENGVIN_HOOK_OK);
        CHECK(size->result == PENGVIN_HOOK_OK);
        CHECK(asset->desc.size == sizeof(pengvin_detour_desc_t));
        CHECK(asset->desc.flags == 0u);
        CHECK(asset->desc.expected == nullptr);
        CHECK(asset->desc.expected_len == 0u);
        CHECK(asset->desc.detour == detour_ptr(&vicord_asset_override));
        CHECK(ready->desc.size == sizeof(pengvin_detour_desc_t));
        CHECK(ready->desc.flags == 0u);
        CHECK(ready->desc.expected == nullptr);
        CHECK(ready->desc.expected_len == 0u);
        CHECK(ready->desc.detour == detour_ptr(&vicord_picture_ready));
        CHECK(size->desc.size == sizeof(pengvin_detour_desc_t));
        CHECK(size->desc.flags == 0u);
        CHECK(size->desc.expected == nullptr);
        CHECK(size->desc.expected_len == 0u);
        CHECK(size->desc.detour == detour_ptr(&vicord_picture_size));
        CHECK(asset->desc.target == image_base + kRvaAssetOverride);
        CHECK(ready->desc.target == image_base + kRvaPictureReady);
        CHECK(size->desc.target == image_base + kRvaPictureSize);
        CHECK(asset->desc.out_original != nullptr);
        CHECK(ready->desc.out_original != nullptr);
        CHECK(size->desc.out_original != nullptr);
        CHECK(asset->handle == 0x4243u);
        CHECK(ready->handle == 0x4244u);
        CHECK(size->handle == 0x4245u);
        CHECK(*reinterpret_cast<uintptr_t*>(asset->desc.out_original) ==
              reinterpret_cast<uintptr_t>(&fake_asset_override_original));
        CHECK(*reinterpret_cast<uintptr_t*>(ready->desc.out_original) ==
              reinterpret_cast<uintptr_t>(&fake_picture_ready_original));
        CHECK(*reinterpret_cast<uintptr_t*>(size->desc.out_original) ==
              reinterpret_cast<uintptr_t>(&fake_picture_size_original));

        // Asset override with our key: copies renderer/flags/rect and calls store lookup.
        const uint32_t expected_hash = joaat_ref("vicord_av_42");
        alignas(16) uint8_t context[0x40] = {};
        void* renderer = reinterpret_cast<void*>(static_cast<uintptr_t>(0xCAFE1234ull));
        std::memcpy(context + 0x18u, &renderer, sizeof(renderer));
        alignas(16) uint8_t data[0x20] = {};
        const uint32_t flags = 5u;
        std::memcpy(data + 0x10u, &flags, sizeof(flags));
        alignas(16) float place[4] = {1.0f, 2.0f, 3.0f, 4.0f};
        uint8_t rect_bytes[16];
        std::memcpy(rect_bytes, place, 16);
        game.store_lookup_result =
            reinterpret_cast<void*>(static_cast<uintptr_t>(0x5555ull));
        const int guard_before = fake.run_guarded_calls;
        void* got = vicord_asset_override(context, data, key42, place);
        CHECK(got == reinterpret_cast<void*>(static_cast<uintptr_t>(0x5555ull)));
        CHECK(fake.run_guarded_calls == guard_before + 1);
        CHECK(game.store_lookup_calls == 1);
        CHECK(game.last_store_renderer == renderer);
        CHECK(game.last_store_flags == flags);
        CHECK(game.last_store_key == key42);
        CHECK(game.last_store_hash == expected_hash);
        CHECK(std::memcmp(game.last_store_rect, rect_bytes, 16) == 0);
        CHECK(g_override_orig.asset_calls == 0);

        // Non-our key and null store result both fall through to the chained original.
        void* orig_result = vicord_asset_override(context, data, 0x50651234u, place);
        CHECK(orig_result == reinterpret_cast<void*>(static_cast<uintptr_t>(0x7777ull)));
        CHECK(game.store_lookup_calls == 1);
        CHECK(g_override_orig.asset_calls == 1);
        CHECK(g_override_orig.last_asset_context == context);
        CHECK(g_override_orig.last_asset_data == data);
        CHECK(g_override_orig.last_asset_key == 0x50651234u);
        CHECK(g_override_orig.last_asset_place == place);

        game.store_lookup_result = nullptr;
        void* fall_result = vicord_asset_override(context, data, key42, place);
        CHECK(game.store_lookup_calls == 2);
        CHECK(fall_result == reinterpret_cast<void*>(static_cast<uintptr_t>(0x7777ull)));
        CHECK(g_override_orig.asset_calls == 2);
        CHECK(g_override_orig.last_asset_key == key42);

        // Ready hook: our key -> 1; other keys -> original result.
        alignas(16) uint8_t refbuf[16] = {};
        fake.add_region(reinterpret_cast<uintptr_t>(refbuf), sizeof(refbuf));
        std::memcpy(refbuf + 8u, &key42, sizeof(key42));
        CHECK(vicord_picture_ready(refbuf) == 1u);
        CHECK(g_override_orig.ready_calls == 0);
        uint64_t other_key = 0x50651234u;
        std::memcpy(refbuf + 8u, &other_key, sizeof(other_key));
        CHECK(vicord_picture_ready(refbuf) == 7u);
        CHECK(g_override_orig.ready_calls == 1);
        CHECK(g_override_orig.last_ready_reference == refbuf);
        CHECK(vicord_picture_ready(nullptr) == 7u);
        CHECK(g_override_orig.ready_calls == 2);

        // Ready hook guarded key-read fallback via run_guarded when memory.read is absent.
        host.memory.read = nullptr;
        const int guard_before_ready = fake.run_guarded_calls;
        std::memcpy(refbuf + 8u, &key42, sizeof(key42));
        CHECK(vicord_picture_ready(refbuf) == 1u);
        CHECK(fake.run_guarded_calls == guard_before_ready + 1);
        host.memory.read = &f_mem_read;

        // Size hook: our key -> width/height floats; other keys -> original.
        float dimension[2] = {0.0f, 0.0f};
        vicord_picture_size(dimension, key42);
        CHECK(dimension[0] == 2.0f);
        CHECK(dimension[1] == 2.0f);
        CHECK(g_override_orig.size_calls == 0);
        vicord_picture_size(dimension, 0x50651234u);
        CHECK(dimension[0] == 9.0f);
        CHECK(dimension[1] == 8.0f);
        CHECK(g_override_orig.size_calls == 1);
        CHECK(g_override_orig.last_size_key == 0x50651234u);

        // >2048-side picture is registered for the feed but excluded from the gate hooks.
        game_notify_set_image(43, 3000, 2, make_rgba(3000, 2));
        CHECK(game_notify_push(kKindSms, "Big", "wide", 4000, std::string(), 43u));
        game_notify_tick(false);
        CHECK(fake.detour_installs.size() == 4);  // hooks installed once only
        const uint64_t key43 = picture_key_for_name("vicord_av_43");
        CHECK(feed_picture(game, fake, 1) == key43);
        std::memcpy(refbuf + 8u, &key43, sizeof(key43));
        CHECK(vicord_picture_ready(refbuf) == 7u);
        CHECK(g_override_orig.ready_calls == 3);
        vicord_picture_size(dimension, key43);
        CHECK(dimension[0] == 9.0f);
        CHECK(dimension[1] == 8.0f);
        CHECK(g_override_orig.size_calls == 2);
        const int lookups_before = game.store_lookup_calls;
        const int asset_calls_before = g_override_orig.asset_calls;
        void* big_result = vicord_asset_override(context, data, key43, place);
        CHECK(big_result == reinterpret_cast<void*>(static_cast<uintptr_t>(0x7777ull)));
        CHECK(game.store_lookup_calls == lookups_before);
        CHECK(g_override_orig.asset_calls == asset_calls_before + 1);

        // Stock wallpaper keys are excluded even if a table entry exists for them.
        testing::publish_picture_for_tests(kStockWallpaperKey, 0x1234u, 64u, 64u);
        testing::publish_picture_for_tests(kStockBlurredWallpaperKey, 0x5678u, 64u, 64u);
        uint64_t wallpaper = kStockWallpaperKey;
        std::memcpy(refbuf + 8u, &wallpaper, sizeof(wallpaper));
        const int ready_before_wp = g_override_orig.ready_calls;
        CHECK(vicord_picture_ready(refbuf) == 7u);
        CHECK(g_override_orig.ready_calls == ready_before_wp + 1);
        vicord_picture_size(dimension, kStockWallpaperKey);
        CHECK(dimension[0] == 9.0f);
        CHECK(dimension[1] == 8.0f);
        void* wp_result = vicord_asset_override(context, data, kStockWallpaperKey, place);
        CHECK(wp_result == reinterpret_cast<void*>(static_cast<uintptr_t>(0x7777ull)));
        CHECK(game.store_lookup_calls == lookups_before);
        uint64_t blurred = kStockBlurredWallpaperKey;
        std::memcpy(refbuf + 8u, &blurred, sizeof(blurred));
        CHECK(vicord_picture_ready(refbuf) == 7u);

        // Shutdown disables CText + all three override handles and clears the table.
        const size_t installs_before_shutdown = fake.detour_installs.size();
        game_notify_shutdown();
        CHECK(fake.detour_remove_calls == 0);
        CHECK(fake.detour_disable_calls == 4);
        CHECK(fake.detour_disabled_handles.size() == 4);
        auto disabled = [&](uint64_t handle) {
            return std::find(fake.detour_disabled_handles.begin(),
                             fake.detour_disabled_handles.end(),
                             handle) != fake.detour_disabled_handles.end();
        };
        CHECK(disabled(0x4242u));
        CHECK(disabled(0x4243u));
        CHECK(disabled(0x4244u));
        CHECK(disabled(0x4245u));
        CHECK(fake.detour_installs.size() == installs_before_shutdown);
        std::memcpy(refbuf + 8u, &key42, sizeof(key42));
        CHECK(vicord_picture_ready(refbuf) == 7u);  // table cleared -> original
        float dim_after[2] = {0.0f, 0.0f};
        vicord_picture_size(dim_after, key42);
        CHECK(dim_after[0] == 9.0f);
        CHECK(dim_after[1] == 8.0f);

        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }

    // --- Override hook install failure -> fallback to stock picture, one warning -------
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        const uint64_t image_base = reinterpret_cast<uintptr_t>(game.image);
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 2000000;
        CHECK(game_notify_init(&host));
        set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());
        CHECK(fake.detour_installs.size() == 1);
        fake.fail_detour_target = image_base + kRvaPictureReady;

        game_notify_set_image(50, 2, 2, make_rgba(2, 2));
        CHECK(game_notify_push(kKindSms, "Alex", "hello", 4000, std::string(), 50u));
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        CHECK(feed_picture(game, fake, 0) == kDefaultPictureKey);
        CHECK(g_create_tex.calls == 0);
        CHECK(game.key_exists_calls == 0);
        CHECK(fake.warnings == 1);
        CHECK(fake.logs.find("picture override hooks unavailable") != std::string::npos);
        CHECK(fake.detour_installs.size() == 3);  // CText + asset + failed ready attempt
        CHECK(fake.detour_installs[1].desc.target == image_base + kRvaAssetOverride);
        CHECK(fake.detour_installs[1].result == PENGVIN_HOOK_OK);
        CHECK(fake.detour_installs[2].desc.target == image_base + kRvaPictureReady);
        CHECK(fake.detour_installs[2].result == PENGVIN_HOOK_TAKEN);
        CHECK(fake.detour_disable_calls == 1);  // partial asset link disabled again
        CHECK(fake.detour_disabled_handles.size() == 1);
        CHECK(fake.detour_disabled_handles[0] == 0x4243u);

        game_notify_set_image(51, 2, 2, make_rgba(2, 2));
        CHECK(game_notify_push(kKindSms, "Sam", "hello2", 4000, std::string(), 51u));
        game_notify_tick(false);
        CHECK(game.list_count() == 2);
        CHECK(feed_picture(game, fake, 1) == kDefaultPictureKey);
        CHECK(fake.detour_installs.size() == 3);
        CHECK(fake.warnings == 1);

        const size_t disables_before_shutdown = fake.detour_disabled_handles.size();
        game_notify_shutdown();
        CHECK(game.list_count() == 0);
        CHECK(fake.detour_disabled_handles.size() == disables_before_shutdown + 1);
        CHECK(fake.detour_disabled_handles.back() == 0x4242u);
        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }

    // --- Missing detours.install when pictures are first needed -> fallback -----------
    {
        reset_global();
        reset_text_pool_for_tests();
        FakeHost fake;
        FakeGame game;
        CHECK(game.setup(fake));
        if (!game.ok()) return;
        pengvin_host_api_t host = make_host(fake);
        host.title_base = reinterpret_cast<uintptr_t>(game.image);
        host.title_image_size = static_cast<uint32_t>(game.image_size);
        g_fake_host = &fake;
        g_now = 2100000;
        CHECK(game_notify_init(&host));
        set_clock_for_tests(&fake_clock);
        game_notify_tick(false);
        CHECK(game_notify_available());
        host.detours.install = nullptr;

        game_notify_set_image(60, 2, 2, make_rgba(2, 2));
        CHECK(game_notify_push(kKindSms, "Alex", "hello", 4000, std::string(), 60u));
        game_notify_tick(false);
        CHECK(game.list_count() == 1);
        CHECK(feed_picture(game, fake, 0) == kDefaultPictureKey);
        CHECK(g_create_tex.calls == 0);
        CHECK(fake.warnings == 1);
        CHECK(fake.logs.find("picture override hooks unavailable") != std::string::npos);
        CHECK(fake.logs.find("detour chains") != std::string::npos);
        CHECK(fake.detour_installs.size() == 1);
        game_notify_shutdown();
        CHECK(fake.detour_disable_calls == 1);  // CText detour only
        g_fake_host = nullptr;
        set_clock_for_tests(nullptr);
        game.destroy();
    }
}

}  // namespace

void test_game_prompt_module() {
    using namespace game_notify;
    reset_global();
    game_prompt_reset_for_tests();
    reset_text_pool_for_tests();
    FakeHost fake;
    FakeGame game;
    CHECK(game.setup(fake));
    if (!game.ok()) return;
    pengvin_host_api_t host = make_host(fake);
    host.title_base = reinterpret_cast<uintptr_t>(game.image);
    host.title_image_size = static_cast<uint32_t>(game.image_size);
    g_fake_host = &fake;
    g_now = 900000;
    CHECK(game_prompt_init(&host));
    CHECK(!game_prompt_visible());
    game_prompt_tick(true);
    CHECK(game_prompt_visible());
    const uint32_t handle = game_prompt_handle_for_tests();
    CHECK(handle != 0);

    constexpr uint64_t kBegin = 0xA5AE6BE6FB06821Bull;
    constexpr uint64_t kSetType = 0x6406DC4E0B5A3BAFull;
    constexpr uint64_t kSetControl = 0x6B5F7DA74ACAD48Bull;
    constexpr uint64_t kSetMode = 0x66888BE43399A986ull;
    constexpr uint64_t kEnd = 0x5DD527460855D969ull;
    constexpr uint64_t kDelete = 0xB2EC30A6FF121772ull;
    constexpr uint64_t kValid = 0x22EA7656CB8B9604ull;
    bool saw_begin = false, saw_type7 = false, saw_type17 = false;
    bool saw_control = false, saw_mode = false, saw_end = false;
    for (const auto& rec : fake.native_calls) {
        if (rec.hash == kBegin) {
            saw_begin = true;
            CHECK(rec.args.empty());
        } else if (rec.hash == kSetType && rec.args.size() == 2) {
            if (rec.args[0] == handle && rec.args[1] == 7u) saw_type7 = true;
            if (rec.args[0] == handle && rec.args[1] == 17u) saw_type17 = true;
        } else if (rec.hash == kSetControl && rec.args.size() == 2) {
            if (rec.args[0] == handle && rec.args[1] == 0x7C0162C0ull) saw_control = true;
        } else if (rec.hash == kSetMode && rec.args.size() == 2) {
            if (rec.args[0] == handle && rec.args[1] == 0u) saw_mode = true;
        } else if (rec.hash == kEnd && rec.args.size() == 1) {
            if (rec.args[0] == handle) saw_end = true;
        }
    }
    CHECK(saw_begin && saw_type7 && saw_type17 && saw_control && saw_mode && saw_end);
    CHECK(game.lock_calls == 1 && game.unlock_calls == 1);
    CHECK(game.prompt_lookup_calls == 1 && game.prompt_set_text_calls == 1);
    CHECK(game.last_prompt_text == "Handsfree");

    // Next wanted tick polls validity; no duplicate registration; label is set once.
    const size_t calls_before = fake.native_calls.size();
    game_prompt_tick(true);
    CHECK(game_prompt_visible());
    CHECK(game_prompt_handle_for_tests() == handle);
    CHECK(fake.native_calls.size() == calls_before + 1);
    CHECK(fake.native_calls.back().hash == kValid);
    CHECK(fake.native_calls.back().args.size() == 1);
    CHECK(fake.native_calls.back().args[0] == handle);
    CHECK(game.prompt_lookup_calls == 1 && game.prompt_set_text_calls == 1);

    // Title dropped the prompt (validity 0): recreate with a new handle and label.
    fake.prompt_valid = false;
    game_prompt_tick(true);
    CHECK(game_prompt_visible());
    const uint32_t recreated = game_prompt_handle_for_tests();
    CHECK(recreated != 0 && recreated != handle);
    CHECK(game.prompt_lookup_calls == 2 && game.prompt_set_text_calls == 2);
    fake.prompt_valid = true;

    // wanted=false deletes exactly that handle.
    game_prompt_tick(false);
    CHECK(!game_prompt_visible());
    CHECK(game_prompt_handle_for_tests() == 0);
    CHECK(!fake.native_calls.empty());
    CHECK(fake.native_calls.back().hash == kDelete);
    CHECK(fake.native_calls.back().args.size() == 1);
    CHECK(fake.native_calls.back().args[0] == recreated);

    // Shutdown also removes a live prompt.
    game_prompt_tick(true);
    CHECK(game_prompt_visible());
    const uint32_t last = game_prompt_handle_for_tests();
    game_prompt_shutdown();
    CHECK(!game_prompt_visible());
    CHECK(!fake.native_calls.empty());
    CHECK(fake.native_calls.back().hash == kDelete);
    CHECK(fake.native_calls.back().args[0] == last);
    game_prompt_reset_for_tests();
    g_fake_host = nullptr;
    game.destroy();
}

void test_real_feed_suppresses_call_ended_row() {
    using namespace game_notify;
    reset_global();
    reset_text_pool_for_tests();
    reset_call_ended_for_tests();
    FakeHost fake;
    FakeGame game;
    CHECK(game.setup(fake));
    if (!game.ok()) return;
    fake.fake_original = reinterpret_cast<uintptr_t>(&fake_ctext_original);
    pengvin_host_api_t host = make_host(fake);
    host.title_base = reinterpret_cast<uintptr_t>(game.image);
    host.title_image_size = static_cast<uint32_t>(game.image_size);
    g_fake_host = &fake;
    g_now = 800000;
    g_original_text = "Call ended";
    CHECK(game_notify_init(&host));
    set_clock_for_tests(&fake_clock);
    game_notify_tick(false);
    CHECK(game_notify_available());

    // Publish one real CondensedMessage row, then turn it into a title-owned ended-call banner:
    // uid outside Vicord's range, header hash resolving to the title's "Call ended" text.
    CHECK(game_notify_push(kKindCall, "Alex", "In call with Alex", 30000, std::string(), 0u));
    game_notify_tick(false);
    CHECK(game.list_count() == 1);
    const uint64_t outer = game.element(0);
    const uint64_t msg = fake.rd<uint64_t>(outer + 8u);
    CHECK(msg != 0);
    const uint32_t ended_hash = 0x76540001u;
    fake.wr<uint32_t>(msg + 8u, 0x76543210u);
    // Title call banner detection for the native prompt timing: header in PengVIn's call-label
    // range 0x5065xxxx and uid outside Vicord's range.
    fake.wr<uint32_t>(msg + 0x14u, 0x50650005u);
    game_notify_watch_title_call_banner(true);
    game_notify_tick(false);
    CHECK(game_notify_title_call_banner_present());
    fake.wr<uint32_t>(msg + 0x14u, ended_hash);
    game_notify_tick(false);
    CHECK(!game_notify_title_call_banner_present());
    game_notify_watch_title_call_banner(false);
    CHECK(!game_notify_title_call_banner_present());

    game_notify_set_call_ended_suppression(true);
    CHECK(game_notify_call_ended_suppression_active());
    const uint8_t* replaced = vicord_ctext_get(nullptr, ended_hash, 0u);
    CHECK(replaced != nullptr);
    CHECK(std::strcmp(reinterpret_cast<const char*>(replaced), kHandsfreeContinueText) == 0);
    CHECK(call_ended_hash_known_for_tests(ended_hash));

    const size_t removed_before = game.removed_calls.size();
    game_notify_tick(false);
    CHECK(game.list_count() == 0);
    CHECK(game.removed_calls.size() > removed_before);

    game_notify_set_call_ended_suppression(false);
    game_notify_tick(false);
    game_notify_shutdown();
    g_fake_host = nullptr;
    set_clock_for_tests(nullptr);
    g_original_text = "original-text";
    reset_call_ended_for_tests();
    game.destroy();
}

void test_avatar_circular_mask() {
    using namespace game_notify;
    reset_global();
    reset_text_pool_for_tests();
    FakeHost fake;
    FakeGame game;
    CHECK(game.setup(fake));
    if (!game.ok()) return;
    pengvin_host_api_t host = make_host(fake);
    host.title_base = reinterpret_cast<uintptr_t>(game.image);
    host.title_image_size = static_cast<uint32_t>(game.image_size);
    g_fake_host = &fake;
    g_now = 1250000;
    CHECK(game_notify_init(&host));
    set_clock_for_tests(&fake_clock);
    game_notify_tick(false);
    CHECK(game_notify_available());

    const uint16_t w = 48, h = 48;
    std::vector<uint8_t> opaque(static_cast<size_t>(w) * h * 4u);
    for (size_t i = 0; i < opaque.size(); i += 4) {
        opaque[i] = 200;
        opaque[i + 1] = 100;
        opaque[i + 2] = 50;
        opaque[i + 3] = 255;
    }
    game_notify_set_image(77, w, h, opaque);
    CHECK(game_notify_push(kKindSms, "Alex", "circle test", 4000, std::string(), 77u));
    game_notify_tick(false);
    CHECK(g_create_tex.calls == 1);
    CHECK(g_create_tex_pixels.size() == opaque.size());
    if (g_create_tex_pixels.size() == opaque.size()) {
        auto px = [&](int x, int y) { return &g_create_tex_pixels[(static_cast<size_t>(y) * w + x) * 4u]; };
        // Corners transparent, centre fully opaque, colours preserved.
        CHECK(px(0, 0)[3] == 0);
        CHECK(px(47, 0)[3] == 0);
        CHECK(px(0, 47)[3] == 0);
        CHECK(px(47, 47)[3] == 0);
        CHECK(px(1, 1)[3] == 0);
        CHECK(px(24, 24)[3] == 255);
        CHECK(px(24, 24)[0] == 200 && px(24, 24)[1] == 100 && px(24, 24)[2] == 50);
        // Antialiased edge: partial alpha between transparent corner and opaque centre.
        const uint8_t edge_a = px(41, 40)[3];
        CHECK(edge_a > 1 && edge_a < 254);
        // Top-centre edge pixel is nearly opaque.
        CHECK(px(24, 0)[3] > 240);
        // RGB bytes are preserved everywhere in the masked texture.
        bool rgb_preserved = true;
        for (size_t i = 0; i < g_create_tex_pixels.size(); i += 4) {
            if (g_create_tex_pixels[i] != 200 || g_create_tex_pixels[i + 1] != 100 ||
                g_create_tex_pixels[i + 2] != 50)
                rgb_preserved = false;
        }
        CHECK(rgb_preserved);
        size_t transparent = 0;
        for (size_t i = 3; i < g_create_tex_pixels.size(); i += 4)
            if (g_create_tex_pixels[i] == 0) ++transparent;
        CHECK(transparent > 400);
    }
    // Stored picture key still resolves and the source cache kept the original square alpha.
    CHECK(feed_picture(game, fake, 0) == picture_key_for_name("vicord_av_77"));
    game.destroy();
}

int main() {
    test_picture_key();
    test_text_pool();
    test_ctext_detour_callback();
    test_call_ended_suppression_detour_and_engine();
    test_ctext_detour_install_paths();
    test_engine_basic_publish_and_expiry();
    test_engine_duration_clamp();
    test_engine_dedup();
    test_engine_capacity();
    test_engine_failures_and_provider_state();
    test_engine_shutdown_and_validation();
    test_engine_threaded_enqueue();
    test_global_init_failure_paths();
    test_fake_game_sms_and_call_flow();
    test_fake_game_thread_zero();
    test_fake_game_provider_missing_and_fault();
    test_message_activation_and_prompt();
    test_avatar_picture_registration();
    test_avatar_picture_fallbacks_and_lru();
    test_avatar_publish_grace_and_diagnostics();
    test_picture_override_hooks();
    test_game_prompt_module();
    test_real_feed_suppresses_call_ended_row();
    test_avatar_circular_mask();

    std::printf("game_notify_tests: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
