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
#include "pengvin_mod.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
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
    uintptr_t fake_original = 0;
    uintptr_t tls_block = 0;
    std::function<bool(uintptr_t, const uint64_t*, size_t, uint64_t*, uint32_t*)> call_stub;
    int call_total = 0;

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
    if (f->detour_result != PENGVIN_HOOK_OK) return f->detour_result;
    if (desc->out_original && f->fake_original != 0)
        *reinterpret_cast<uintptr_t*>(desc->out_original) = f->fake_original;
    if (out_handle) *out_handle = f->detour_next_handle++;
    return PENGVIN_HOOK_OK;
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
    return PENGVIN_HOOK_OK;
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
    return host;
}

struct OriginalRecorder {
    int calls = 0;
    void* last_ctx = nullptr;
    uint32_t last_hash = 0;
    uint32_t last_flag = 0;
};
OriginalRecorder g_original;

extern "C" VICORD_MS_ABI const uint8_t* fake_ctext_original(void* ctx, uint32_t hash,
                                                            uint32_t flag) {
    ++g_original.calls;
    g_original.last_ctx = ctx;
    g_original.last_hash = hash;
    g_original.last_flag = flag;
    return reinterpret_cast<const uint8_t*>("original-text");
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
    void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
}

struct Pat {
    uint32_t rva;
    const char* pattern;
};

const Pat kPats[] = {
    {0x4B40u, "41 57 41 56 56 57 55 53 48 83 EC 28 8B 69 1C"},
    {0x4D9DAB0u, "48 8B 01 FF 49 10 75 2A 49 B8 00 00 00 00 FF FF"},
    {0x1517F10u, "56 57 53 48 83 EC 30 48 89 CE E8"},
    {0x44D1310u, "56 57 53 48 83 EC 60 48 8D 54 24 20 48 C7 02 00 00 00 00 E8"},
    {0x5E526E0u,
     "41 56 56 57 53 48 83 EC 68 89 D6 48 8D 54 24 28 48 C7 02 00 00 00 00"},
    {0x7CD470u, "56 57 53 48 83 EC 30 48 8D 5C 24 28 48 89 CE 48 89 D7"},
    {0x3DFDBB0u, "4C 8B 49 20 48 89 C8 45 8B 51 6C 41 F6 C2 1C 74 50"},
    {0xAEB590u, "56 48 83 EC 20 85 D2 89 CE 0F 44 D1 4C 89 C1 E8"},
    {0x1540FD0u, "56 48 83 EC 30 85 C9 0F 84 8D 00 00 00 89 CE"},
    {0x1A1B1D8u, "8B 05 6A 97 40 08 4C 8B 35 6B 97 40 08"},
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
    int new_calls = 0;
    int array_store_calls = 0;
    int new_array_calls = 0;
    int resolve_calls = 0;
    int unknown_calls = 0;
    std::vector<uint64_t> field_calls;
    std::vector<uint64_t> appended_calls;
    std::vector<std::pair<uint64_t, uint32_t>> removed_calls;

    bool ok() const { return image && heap && cards; }

    void destroy() {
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
        fh.fake_original = 0;

        image = mmap_anon(image_size);
        heap = mmap_anon(heap_size);
        cards = mmap_anon(cards_size);
        if (!ok()) return false;
        fh.add_region(reinterpret_cast<uintptr_t>(image), image_size);
        fh.add_region(reinterpret_cast<uintptr_t>(heap), heap_size);
        fh.add_region(reinterpret_cast<uintptr_t>(cards), cards_size);
        heap_next = reinterpret_cast<uintptr_t>(heap) + 0x3B0000u;
        const uint64_t image_base = reinterpret_cast<uintptr_t>(image);
        const uint64_t heap_base = reinterpret_cast<uintptr_t>(heap);

        for (const auto& pat : kPats) write_pattern(image, pat.rva, pat.pattern);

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
        CHECK(!game_notify_push(kKindSms, "Alex", "hi", 4000));
        game_notify_tick();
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
        CHECK(game_notify_push(kKindSms, "Alex", "hi there", 4000));
        game_notify_tick();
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
        CHECK(!game_notify_push(kKindSms, "Alex", "hi", 4000));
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
        game_notify_tick();
        CHECK(!game_notify_available());
        CHECK(fake.detour_install_calls == 1);
        CHECK(fake.warnings == 1);
        CHECK(fake.logs.find("unavailable") != std::string::npos);
        CHECK(fake.logs.find("falling back") != std::string::npos);
        CHECK(!game_notify_push(kKindSms, "Alex", "hi", 4000));
        const int lines = fake.log_lines;
        game_notify_tick();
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
        game_notify_tick();
        CHECK(!game_notify_available());
        CHECK(fake.warnings == 1);
        CHECK(fake.logs.find("detour chains") != std::string::npos);
        CHECK(fake.logs.find("falling back") != std::string::npos);
        CHECK(!game_notify_push(kKindSms, "Alex", "hi", 4000));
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
    CHECK(!game_notify_push(kKindSms, "Alex", "hi", 4000));
    game_notify_tick();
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
        CHECK(!game_notify_push(kKindSms, "Alex", "hi", 4000));
        game_notify_tick();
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
        game_notify_tick();
        CHECK(!game_notify_available());
        CHECK(fake.warnings == 1);
        CHECK(fake.logs.find("unavailable") != std::string::npos);
        CHECK(fake.detour_install_calls == 0);
        CHECK(!game_notify_push(kKindSms, "Alex", "hi", 4000));
        const int lines = fake.log_lines;
        game_notify_tick();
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
    game_notify_tick();
    CHECK(game_notify_available());
    CHECK(fake.warnings == 0);
    CHECK(fake.logs.empty());

    // Empty body after cleaning is refused (caller falls back to toast).
    CHECK(!game_notify_push(kKindSms, "Alex", "   ", 4000));
    CHECK(game.list_count() == 0);

    // Sanitizing + 255-byte UTF-8-safe clamp, verified through the stored text hashes.
    {
        std::string long_body;
        for (int i = 0; i < 100; ++i) long_body += "\xE2\x9C\x93";  // 3-byte check marks = 300 bytes
        CHECK(game_notify_push(kKindSms, "  Alex \n", long_body, 4000));
        game_notify_tick();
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
        game_notify_tick();
        CHECK(game.list_count() == 0);
        game_notify_shutdown();
        game_notify::set_clock_for_tests(nullptr);
        game_notify_init(&host);
        game_notify_tick();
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
    game_notify_tick();
    CHECK(game_notify_available());

    // --- SMS (DM/mention) row: Message_Incoming + BodyText, no badge ---------------------
    CHECK(game_notify_push(kKindSms, "Alex", "are you on tonight?", 4500));
    CHECK(g2.list_count() == 0);  // queued, not yet published
    game_notify_tick();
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
    game_notify_tick();
    CHECK(g2.list_count() == 1);
    CHECK(g2.removed_calls.empty());
    g_now += 1;
    game_notify_tick();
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
    CHECK(game_notify_push(kKindCall, "Alex is calling you", "Incoming voice call", 6000));
    game_notify_tick();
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
    CHECK(game_notify_push(kKindCall, "Sam is calling you", "Incoming voice call", 6000));
    game_notify_tick();
    CHECK(g2.list_count() == 2);
    CHECK(static_cast<uint32_t>(g2.new_array_calls) == new_arrays_before + 2u);
    CHECK(g2.element(1) != 0);
    CHECK(g2.element(1) != g2.element(0));
    CHECK(fake2.rd<uint32_t>(g2.element(1) + 0x10u) == kCondensedMessage);

    // Duplicate while live does not append another row.
    CHECK(game_notify_push(kKindCall, "Sam is calling you", "Incoming voice call", 6000));
    game_notify_tick();
    CHECK(g2.list_count() == 2);

    // Both expire together; both rows are removed.
    const size_t removed_before = g2.removed_calls.size();
    g_now += 6000;
    game_notify_tick();
    CHECK(g2.list_count() == 0);
    CHECK(g2.removed_calls.size() == removed_before + 2u);
    CHECK(fake2.rd<uint8_t>(g2.provider + 0x22u) == 0);
    CHECK(g2.lock_calls == g2.unlock_calls);
    CHECK(game_notify_available());

    // --- Shutdown removes a live row and disarms the hook -------------------------------
    CHECK(game_notify_push(kKindSms, "", "hello", 4000));
    game_notify_tick();
    CHECK(g2.list_count() == 1);
    CHECK(entry_text(kTextHashFirst + 5u) == "Phone");  // empty header default
    game_notify_shutdown();
    CHECK(g2.list_count() == 0);
    CHECK(!game_notify_available());
    CHECK(!game_notify_push(kKindSms, "Alex", "hi", 4000));
    CHECK(fake2.detour_disable_calls == 1);
    CHECK(fake2.detour_last_disable_handle == 0x4242u);
    CHECK(fake2.detour_last_disable_enabled == false);
    game_notify_shutdown();  // idempotent
    CHECK(fake2.detour_disable_calls == 1);
    game_notify_tick();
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
    game_notify_tick();
    CHECK(game_notify_available());
    CHECK(game_notify_push(kKindSms, "Alex", "hello", 2000));
    game_notify_tick();
    CHECK(game.list_count() == 1);  // owner check skipped when thread id is 0
    CHECK(game.new_calls > 0);
    g_now += 2000;
    game_notify_tick();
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
        game_notify_tick();
        CHECK(game_notify_available());
        CHECK(fake.warnings == 0);

        CHECK(game_notify_push(kKindSms, "Alex", "hello", 4000));
        game_notify_tick();
        CHECK(game.new_calls == 0);
        CHECK(game.list_count() == 0);
        CHECK(game_notify_available());  // still retrying while the item is live

        g_now += 4000;
        game_notify_tick();
        CHECK(!game_notify_available());
        CHECK(fake.warnings == 1);
        CHECK(fake.logs.find("falling back") != std::string::npos);
        CHECK(!game_notify_push(kKindSms, "Alex", "hello", 4000));
        const int lines = fake.log_lines;
        game_notify_tick();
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
        game_notify_tick();
        CHECK(game_notify_available());
        CHECK(game_notify_push(kKindCall, "Alex is calling you", "Incoming voice call", 6000));
        game_notify_tick();
        CHECK(!game_notify_available());
        CHECK(fake.warnings == 1);
        CHECK(fake.logs.find("faulted") != std::string::npos);
        CHECK(fake.logs.find("falling back") != std::string::npos);
        CHECK(!game_notify_push(kKindCall, "Alex is calling you", "Incoming voice call", 6000));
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
        game_notify_tick();
        CHECK(game_notify_available());
        CHECK(!game_notify_push(kKindSms, "Alex", "   ", 4000));
        CHECK(game_notify_push(kKindSms, "Alex", "hello", 4000));
        game_notify_tick();
        CHECK(game.new_calls == 0);
        g_now += 4000;
        game_notify_tick();
        CHECK(!game_notify_available());
        game_notify_shutdown();
        g_fake_host = nullptr;
        game_notify::set_clock_for_tests(nullptr);
        game.destroy();
    }
}

}  // namespace

int main() {
    test_picture_key();
    test_text_pool();
    test_ctext_detour_callback();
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

    std::printf("game_notify_tests: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
