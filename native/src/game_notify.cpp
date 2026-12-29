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

#include "game_notify.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

// ---------------------------------------------------------------------------
// Constants shared by the module
// ---------------------------------------------------------------------------

namespace game_notify {
namespace {

// --- Game build 1.0.2.1 address table (same RVAs as VISE) -------------------

// CText::Get prologue is 7 bytes; used only for the title image bounds check.
constexpr uint32_t kCtextGetMinBytes = 7u;

constexpr uint32_t kHudLockRva = 0x4B40u;
constexpr uint32_t kHudUnlockRva = 0x4D9DAB0u;
constexpr uint32_t kHudLockObjectRva = 0xAAD44E0u;
constexpr uint32_t kPhoneBindingTableRva = 0x9E24948u;
constexpr uint32_t kPhoneResolveBindingRva = 0x1540FD0u;
constexpr uint32_t kPhoneYoungBaseRva = 0xABCE178u;
constexpr uint32_t kPhoneOldBaseRva = 0xABCE1E8u;
constexpr uint32_t kPhoneCardsRva = 0xABCE1F8u;
constexpr uint32_t kPhoneNotifyFieldRva = 0x1517F10u;
constexpr uint32_t kPhoneNotifyAppendedRva = 0x44D1310u;
constexpr uint32_t kPhoneNotifyRemovedRva = 0x5E526E0u;
constexpr uint32_t kPhoneNewRva = 0x7CD470u;
constexpr uint32_t kPhoneArrayStoreRva = 0x3DFDBB0u;
constexpr uint32_t kPhoneNewArrayRva = 0xAEB590u;

// Notification provider / class hashes and offsets from VISE (1.0.2.1).
constexpr uint32_t kNotificationProviderName = 0x82EA56E5u;
constexpr uint32_t kNotificationClass = 0x16978FA7u;
constexpr uint32_t kCondensedMessage = 0xE6C53148u;  // joaat("CondensedMessage")
constexpr uint32_t kIncomingMessage = 0xA71D97B9u;   // joaat("Message_Incoming")
constexpr uint32_t kBodyTextKind = 0xEE5CC3BDu;      // joaat("BodyText")
constexpr uint32_t kPhoneClassWrapper = 0x3300F2B0u;
constexpr uint32_t kListClassType = 0x847B8FC4u;
constexpr uint32_t kMsgClassType = 0x4C7E4923u;
constexpr uint32_t kBodyClassType = 0xCC2E90B3u;

// Growable list / array layout, absolute from the object start (class pointer first).
constexpr uint64_t kListStorageOff = 0x8u;
constexpr uint64_t kListCountOff = 0x10u;
constexpr uint64_t kListChangesOff = 0x14u;
constexpr uint64_t kArrayRoomOff = 0xCu;
constexpr uint64_t kArrayLengthOff = 0x8u;
constexpr uint64_t kArrayElementsOff = 0x28u;
constexpr uint64_t kWrapperItemOff = 0x8u;
constexpr uint64_t kWrapperWordOff = 0x10u;
constexpr uint64_t kProviderListField = 0x28u;
constexpr uint64_t kProviderHasNotificationsOff = 0x22u;
constexpr uint32_t kMaxListRows = 512u;
constexpr uint64_t kProgramMsgClassOff = 0x385498u;
constexpr uint64_t kProgramBodyClassOff = 0x36DD88u;
constexpr uint64_t kProgramProviderClassOff = 0x3A0260u;

// --- Text pool (immutable strings served through CText::Get) ----------------

// Zero-initialized once; a buffer is written before its hash is published with release and
// never changes afterwards, so lock-free readers only ever see complete NUL-terminated text.
std::array<std::atomic<uint32_t>, kTextSlots> g_text_hashes{};
std::array<std::array<char, kTextBufferSize>, kTextSlots> g_text_buffers{};
std::mutex g_text_mu;

// --- Host / global state ----------------------------------------------------

std::atomic<const pengvin_host_api_t*> g_host{nullptr};
// Chained original for our CText::Get detour; written by host->detours.install before the
// link goes live, read lock-free by the detour.
alignas(8) uintptr_t g_ctext_original = 0;
std::atomic<bool> g_detour_installed{false};
std::atomic<uint64_t> g_detour_handle{0};
std::atomic<uint32_t> g_tick_needed{0};
std::atomic<bool> g_detour_warned{false};
std::atomic<bool> g_verify_warned{false};
std::atomic<bool> g_fault_warned{false};
std::atomic<bool> g_pool_warned{false};

uint64_t steady_now_ms() noexcept {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

void log_line_cstr(const pengvin_host_api_t* host, pengvin_log_level_t level,
                   const char* msg) noexcept {
    if (!host || !host->log) return;
    char buf[512];
    std::size_t n = 0;
    const char* prefix = "Vicord: ";
    for (const char* p = prefix; *p && n < sizeof(buf); ++p) buf[n++] = *p;
    if (msg) {
        for (const char* p = msg; *p && n < sizeof(buf); ++p) buf[n++] = *p;
    }
    pengvin_utf8_t view{reinterpret_cast<const uint8_t*>(buf), n};
    host->log(host->ctx, level, view);
}

void log_line(const pengvin_host_api_t* host, pengvin_log_level_t level,
              const std::string& msg) noexcept {
    if (!host || !host->log) return;
    try {
        std::string line = "Vicord: ";
        line += msg;
        pengvin_utf8_t view{reinterpret_cast<const uint8_t*>(line.data()), line.size()};
        host->log(host->ctx, level, view);
    } catch (...) {
    }
}

bool log_once_cstr(std::atomic<bool>& flag, const pengvin_host_api_t* host,
                   pengvin_log_level_t level, const char* msg) noexcept {
    bool expected = false;
    if (!flag.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return false;
    log_line_cstr(host, level, msg);
    return true;
}

bool log_once(std::atomic<bool>& flag, const pengvin_host_api_t* host,
              pengvin_log_level_t level, const std::string& msg) noexcept {
    bool expected = false;
    if (!flag.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return false;
    log_line(host, level, msg);
    return true;
}

// --- Game build symbol verification ----------------------------------------

struct SymbolSpec {
    const char* name;
    uint32_t rva;
    const char* pattern;
};

// Every function we call is checked against the running 1.0.2.1 image before first use,
// mirroring VISE's symbol table ("??" matches any byte).
const SymbolSpec kSymbols[] = {
    {"phone.lock", kHudLockRva, "41 57 41 56 56 57 55 53 48 83 EC 28 8B 69 1C"},
    {"phone.unlock", kHudUnlockRva, "48 8B 01 FF 49 10 75 2A 49 B8 00 00 00 00 FF FF"},
    {"phone.notify_field", kPhoneNotifyFieldRva, "56 57 53 48 83 EC 30 48 89 CE E8"},
    {"phone.notify_appended", kPhoneNotifyAppendedRva,
     "56 57 53 48 83 EC 60 48 8D 54 24 20 48 C7 02 00 00 00 00 E8"},
    {"phone.notify_removed", kPhoneNotifyRemovedRva,
     "41 56 56 57 53 48 83 EC 68 89 D6 48 8D 54 24 28 48 C7 02 00 00 00 00"},
    {"phone.new", kPhoneNewRva, "56 57 53 48 83 EC 30 48 8D 5C 24 28 48 89 CE 48 89 D7"},
    {"phone.array_store", kPhoneArrayStoreRva,
     "4C 8B 49 20 48 89 C8 45 8B 51 6C 41 F6 C2 1C 74 50"},
    {"phone.new_array", kPhoneNewArrayRva,
     "56 48 83 EC 20 85 D2 89 CE 0F 44 D1 4C 89 C1 E8"},
    {"phone.resolve_binding", kPhoneResolveBindingRva,
     "56 48 83 EC 30 85 C9 0F 84 8D 00 00 00 89 CE"},
    {"phone.binding_table_ref", 0x1A1B1D8u,
     "8B 05 6A 97 40 08 4C 8B 35 6B 97 40 08"},
};

struct DataRange {
    const char* name;
    uint32_t rva;
    uint32_t size;
};

const DataRange kDataRanges[] = {
    {"phone.binding_table", kPhoneBindingTableRva, 16u},
    {"phone.lock_object", kHudLockObjectRva, 16u},
    {"phone.young_base", kPhoneYoungBaseRva, 8u},
    {"phone.old_base", kPhoneOldBaseRva, 8u},
    {"phone.cards", kPhoneCardsRva, 8u},
};

int hex_digit(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::size_t parse_pattern(const char* pattern, uint8_t* bytes, uint8_t* mask,
                          std::size_t cap) noexcept {
    std::size_t n = 0;
    const char* p = pattern;
    while (p && *p) {
        while (*p == ' ') ++p;
        if (!*p) break;
        if (n >= cap) return 0;
        if (p[0] == '?' && p[1] == '?') {
            bytes[n] = 0;
            mask[n] = 0;
            ++n;
            p += 2;
        } else {
            const int hi = hex_digit(p[0]);
            const int lo = hex_digit(p[1]);
            if (hi < 0 || lo < 0) return 0;
            bytes[n] = static_cast<uint8_t>((hi << 4) | lo);
            mask[n] = 1;
            ++n;
            p += 2;
        }
    }
    return n;
}

// --- Real game feed backend (VISE NotificationList port) --------------------

class GameFeedBackend final : public FeedBackend {
public:
    void reset() noexcept {
        host_ = nullptr;
        image_base_ = 0;
        image_size_ = 0;
        verified_ = false;
        faulted_ = false;
        bound_ever_ = false;
        append_failures_ = 0;
        lock_fn_ = 0;
        unlock_fn_ = 0;
        lock_obj_ = 0;
        notify_field_fn_ = 0;
        notify_appended_fn_ = 0;
        notify_removed_fn_ = 0;
        new_fn_ = 0;
        array_store_fn_ = 0;
        new_array_fn_ = 0;
        resolve_fn_ = 0;
        binding_table_ = 0;
        young_base_ = 0;
        old_base_ = 0;
        cards_base_ = 0;
        thread_id_ = 0;
        rows_ = ListState{};
        provider_ = 0;
        program_ = 0;
        list_class_ = 0;
        try {
            error_.clear();
        } catch (...) {
        }
    }

    bool verified() const noexcept { return verified_; }

    bool verify_symbols(const pengvin_host_api_t* host, std::string& error) {
        if (!host || !host->memory.read || !host->memory.write || !host->memory.call_win64) {
            error = "host memory API is missing";
            return false;
        }
        if (!host->title_base || !host->title_image_size) {
            error = "title image is unknown";
            return false;
        }
        const uint64_t base = static_cast<uint64_t>(host->title_base);
        const uint64_t size = static_cast<uint64_t>(host->title_image_size);
        if (base > 0xFFFFFFFFFFFFFFFFull - size) {
            error = "title image range is invalid";
            return false;
        }
        for (const auto& spec : kSymbols) {
            uint8_t bytes[32] = {};
            uint8_t mask[32] = {};
            const std::size_t n = parse_pattern(spec.pattern, bytes, mask, sizeof(bytes));
            if (n == 0 || static_cast<uint64_t>(spec.rva) + n > size) {
                error = std::string("unexpected image layout at ") + spec.name;
                return false;
            }
            uint8_t actual[32] = {};
            if (!host->memory.read(static_cast<uintptr_t>(base + spec.rva), actual, n)) {
                error = std::string("cannot read ") + spec.name;
                return false;
            }
            for (std::size_t i = 0; i < n; ++i) {
                if (mask[i] && actual[i] != bytes[i]) {
                    error = std::string("game build mismatch at ") + spec.name;
                    return false;
                }
            }
        }
        for (const auto& range : kDataRanges) {
            if (static_cast<uint64_t>(range.rva) + range.size > size) {
                error = std::string("unexpected image layout at ") + range.name;
                return false;
            }
        }

        host_ = host;
        image_base_ = base;
        image_size_ = static_cast<uint32_t>(size);
        lock_fn_ = image_base_ + kHudLockRva;
        unlock_fn_ = image_base_ + kHudUnlockRva;
        lock_obj_ = image_base_ + kHudLockObjectRva;
        notify_field_fn_ = image_base_ + kPhoneNotifyFieldRva;
        notify_appended_fn_ = image_base_ + kPhoneNotifyAppendedRva;
        notify_removed_fn_ = image_base_ + kPhoneNotifyRemovedRva;
        new_fn_ = image_base_ + kPhoneNewRva;
        array_store_fn_ = image_base_ + kPhoneArrayStoreRva;
        new_array_fn_ = image_base_ + kPhoneNewArrayRva;
        resolve_fn_ = image_base_ + kPhoneResolveBindingRva;
        binding_table_ = image_base_ + kPhoneBindingTableRva;
        young_base_ = image_base_ + kPhoneYoungBaseRva;
        old_base_ = image_base_ + kPhoneOldBaseRva;
        cards_base_ = image_base_ + kPhoneCardsRva;
        verified_ = true;
        return true;
    }

    // --- FeedBackend -------------------------------------------------------

    void begin_tick() override {
        if (!verified_ || faulted_) return;
        rows_ = ListState{};
        provider_ = 0;
        program_ = 0;
        list_class_ = 0;
        thread_id_ = phone_vm_thread_id();
    }

    bool refresh() override {
        if (!verified_ || faulted_) return false;
        uint64_t provider = 0;
        if (lookup_binding(kNotificationProviderName, kNotificationClass, thread_id_, false,
                           provider) != BindResult::found)
            return false;
        provider_ = provider;
        uint64_t klass = 0, owner = 0, list_type = 0;
        if (!provider_ || !r(provider_, klass) ||
            !notification_descriptor(klass, kNotificationClass, 0x28u) ||
            !r(klass + 0x50u, owner) || !owner ||
            owner + kProgramProviderClassOff != klass || (program_ && program_ != owner) ||
            !read_vm_list(provider_, kProviderListField, rows_) ||
            !r(rows_.list, list_type) || (list_class_ && list_class_ != list_type) ||
            !notification_descriptor(list_type, kListClassType, 0x18u) ||
            !notification_descriptor(rows_.wrapper_class, kPhoneClassWrapper, 0x10u))
            return false;
        program_ = owner;
        list_class_ = list_type;
        bound_ever_ = true;
        return true;
    }

    bool append(uint32_t uid, int kind, uint32_t header_hash, uint32_t body_hash) override {
        if (!verified_ || faulted_) return false;
        if (!grow_list()) {
            if (++append_failures_ >= 3u) fail("notification feed append failed");
            return false;
        }
        const uint32_t index = rows_.count;
        if (!build(index, uid, kind, header_hash, body_hash)) {
            if (refresh() && rows_.count == index && index < rows_.room) {
                (void)store_item(rows_.storage, index, 0ull);
                (void)w<uint32_t>(rows_.storage + kArrayLengthOff, index);
            }
            if (++append_failures_ >= 3u) fail("notification feed append failed");
            return false;
        }
        (void)w<uint32_t>(rows_.list + kListCountOff, index + 1u);
        (void)w<uint32_t>(rows_.list + kListChangesOff, rows_.changes + 1u);
        (void)w<uint8_t>(provider_ + kProviderHasNotificationsOff, static_cast<uint8_t>(1));
        append_failures_ = 0;
        (void)notify_appended(rows_.field);
        (void)notify_field(provider_ + kProviderHasNotificationsOff);
        return true;
    }

    bool remove(uint32_t uid, uint32_t header_hash) override {
        if (!verified_ || faulted_) return false;
        for (uint32_t i = 0; i < rows_.count; ++i) {
            const uint64_t row = message(i);
            uint32_t row_uid = 0, header = 0;
            if (!row || !r(row + 8u, row_uid) || row_uid != uid ||
                !r(row + 0x14u, header) || header != header_hash)
                continue;
            const uint32_t count = rows_.count;
            remove_row(rows_, i);
            if (rows_.count == count) return false;
            (void)w<uint8_t>(provider_ + kProviderHasNotificationsOff,
                             static_cast<uint8_t>(rows_.count != 0 ? 1 : 0));
            return notify_field(provider_ + kProviderHasNotificationsOff);
        }
        return true;  // stock script already dismissed it
    }

    bool provider_bound_any_thread() override {
        if (!verified_ || faulted_) return true;
        uint64_t object = 0;
        const BindResult result =
            lookup_binding(kNotificationProviderName, kNotificationClass, 0u, true, object);
        if (result == BindResult::fault) return true;
        return result == BindResult::found;
    }

    bool faulted() const override { return faulted_; }
    const char* fault_reason() const override { return error_.c_str(); }

    void on_unpublished_expiry() override {
        if (!bound_ever_) fail("notification provider was not reachable");
    }

private:
    enum class BindResult { fault, not_found, found };

    struct ListState {
        uint64_t field = 0;
        uint64_t list = 0;
        uint64_t storage = 0;
        uint64_t wrapper_class = 0;
        uint32_t count = 0;
        uint32_t changes = 0;
        uint32_t room = 0;
    };

    void fail(const char* reason) noexcept {
        if (faulted_) return;
        faulted_ = true;
        try {
            error_ = reason ? reason : "game notification feed faulted";
        } catch (...) {
        }
    }

    template <typename T>
    bool r(uint64_t addr, T& value) const noexcept {
        if (!host_ || !host_->memory.read || addr < 0x10000ull) return false;
        return host_->memory.read(static_cast<uintptr_t>(addr),
                                  reinterpret_cast<uint8_t*>(&value), sizeof(T));
    }

    template <typename T>
    bool w(uint64_t addr, T value) const noexcept {
        if (!host_ || !host_->memory.write || addr < 0x10000ull) return false;
        return host_->memory.write(static_cast<uintptr_t>(addr),
                                   reinterpret_cast<const uint8_t*>(&value), sizeof(T));
    }

    bool call(uint64_t fn, const uint64_t* args, std::size_t count,
              uint64_t* out_rax = nullptr) noexcept {
        if (!host_ || !host_->memory.call_win64 || !fn) return false;
        uint64_t rax = 0;
        uint32_t signal = 0;
        if (!host_->memory.call_win64(static_cast<uintptr_t>(fn), args, count, &rax, &signal)) {
            fail("a guarded game call faulted");
            return false;
        }
        if (out_rax) *out_rax = rax;
        return true;
    }

    uint32_t phone_vm_thread_id() const noexcept {
        if (!host_ || !host_->memory.title_tls_block) return 0;
        const uintptr_t tls = host_->memory.title_tls_block();
        if (!tls) return 0;
        uint64_t context = 0, thread = 0;
        uint32_t id = 0;
        if (!r(static_cast<uint64_t>(tls) + 0x1478u, context) || !context) return 0;
        if (!r(context + 0x08u, thread) || !thread) return 0;
        if (!r(thread + 0x348u, id)) return 0;
        return id;
    }

    bool take_lock(bool take) noexcept {
        const uint64_t fn = take ? lock_fn_ : unlock_fn_;
        if (!fn || !lock_obj_) return false;
        const uint64_t args[1] = {lock_obj_};
        return call(fn, args, 1);
    }

    bool notify_one(uint64_t fn, uint64_t field) noexcept {
        if (!field || !fn) return false;
        if (!take_lock(true)) return false;
        const uint64_t args[1] = {field};
        const bool ok = call(fn, args, 1);
        const bool unlocked = take_lock(false);
        return ok && unlocked;
    }

    bool notify_field(uint64_t field) noexcept { return notify_one(notify_field_fn_, field); }

    bool notify_appended(uint64_t field) noexcept {
        return notify_one(notify_appended_fn_, field);
    }

    bool notify_removed(uint64_t field, uint32_t index) noexcept {
        if (!field || !notify_removed_fn_) return false;
        if (!take_lock(true)) return false;
        const uint64_t args[2] = {field, static_cast<uint64_t>(index)};
        const bool ok = call(notify_removed_fn_, args, 2);
        const bool unlocked = take_lock(false);
        return ok && unlocked;
    }

    bool read_vm_class(uint64_t object, uint64_t& klass) const noexcept {
        uint64_t header = 0;
        if (!r(object, header)) return false;
        klass = header & 0x00FFFFFFFFFFFFFFull;
        return klass != 0;
    }

    BindResult lookup_binding(uint32_t name, uint32_t type, uint32_t thread, bool check_only,
                              uint64_t& object) {
        object = 0;
        if (!verified_ || faulted_) return BindResult::fault;
        if (!binding_table_ || !resolve_fn_) return BindResult::fault;
        if (!take_lock(true)) return BindResult::fault;
        BindResult result = BindResult::not_found;
        bool faulted = false;
        uint32_t groups = 0;
        uint64_t storage = 0;
        if (r(binding_table_, groups) && groups != 0u && groups <= 4096u &&
            (groups & (groups - 1u)) == 0u && r(binding_table_ + 8u, storage) && storage) {
            uint32_t hash = name;
            hash = (hash ^ (hash >> 16u)) * 0x85EBCA6Bu;
            hash = (hash ^ (hash >> 13u)) * 0xC2B2AE35u;
            hash ^= hash >> 16u;
            for (uint32_t probe = 0u; probe < groups && !faulted; ++probe) {
                const uint32_t index = ((hash >> 7u) + probe) & (groups - 1u);
                const uint64_t group = storage + static_cast<uint64_t>(index) * 0x190u;
                bool has_empty = false;
                bool matched = false;
                for (uint32_t slot = 0u; slot < 16u; ++slot) {
                    uint8_t control = 0;
                    (void)r(group + slot, control);
                    has_empty = has_empty || control == 0x80u;
                    if (control != (hash & 0x7Fu)) continue;
                    const uint64_t entry = group + 0x10u + static_cast<uint64_t>(slot) * 0x18u;
                    uint32_t key = 0;
                    if (!r(entry, key) || key != name) continue;
                    matched = true;
                    uint64_t binding = 0;
                    uint32_t handle = 0, owner = 0, class_id = 0;
                    if (!r(entry + 8u, binding) || !binding ||
                        !r(binding + 0x4C0u, handle) ||
                        (handle & 0x8000000Fu) != 0x80000002u ||
                        !r(binding + 0x4C4u, owner) || (thread != 0u && owner != thread) ||
                        !r(binding + 0x4C8u, class_id) || class_id != type) {
                        break;
                    }
                    if (check_only) {
                        result = BindResult::found;
                        break;
                    }
                    const uint64_t args[1] = {static_cast<uint64_t>(handle)};
                    uint64_t obj = 0;
                    if (!call(resolve_fn_, args, 1, &obj)) {
                        faulted = true;
                        result = BindResult::fault;
                        break;
                    }
                    uint64_t klass = 0;
                    uint32_t cid = 0;
                    if (obj && read_vm_class(obj, klass) && r(klass + 0x18u, cid) &&
                        cid == type)
                        object = obj;
                    result = BindResult::found;
                    break;
                }
                if (faulted || matched) break;
                if (has_empty) break;
            }
        }
        const bool unlocked = take_lock(false);
        if (faulted || !unlocked) return BindResult::fault;
        return result;
    }

    bool notification_descriptor(uint64_t klass, uint32_t type, uint16_t size) const noexcept {
        uint32_t id = 0, flags = 0;
        uint16_t payload = 0;
        return klass != 0 && r(klass + 0x18u, id) && id == type &&
               r(klass + 0x70u, payload) && payload == size &&
               r(klass + 0x6Cu, flags) && (flags & 0x405Cu) == 0u;
    }

    bool read_vm_list(uint64_t object, uint64_t field_offset, ListState& out) const noexcept {
        out = ListState{};
        if (!object || !field_offset) return false;
        out.field = object + field_offset;
        uint32_t length = 0, wrapper_flags = 0;
        return r(out.field, out.list) && out.list &&
               r(out.list + kListStorageOff, out.storage) && out.storage &&
               r(out.list + kListCountOff, out.count) &&
               r(out.list + kListChangesOff, out.changes) &&
               r(out.storage + kArrayLengthOff, length) &&
               r(out.storage + kArrayRoomOff, out.room) &&
               out.count <= length && length <= out.room && out.room <= kMaxListRows &&
               r(out.storage + 0x20u, out.wrapper_class) && out.wrapper_class &&
               r(out.wrapper_class + 0x6Cu, wrapper_flags) && (wrapper_flags & 0x405Cu) == 0u;
    }

    bool store_phone_reference(uint64_t field, uint64_t value) const noexcept {
        if (!young_base_ || !old_base_ || !cards_base_) return false;
        uint64_t young = 0, old = 0, cards = 0;
        if (!r(young_base_, young) || !r(old_base_, old) || !r(cards_base_, cards))
            return false;
        if (!young || !old || !cards) return false;
        if (!w<uint64_t>(field, value)) return false;
        if (value >= young && value - young < 0x200000u && field >= old &&
            field - old < 0x1000000u)
            return w<uint8_t>(cards + ((field - old) >> 9u), static_cast<uint8_t>(1));
        return true;
    }

    bool new_object(uint64_t klass, uint64_t& object) noexcept {
        object = 0;
        if (!klass || !new_fn_) return false;
        uint64_t out = 0;
        const uint64_t args[2] = {
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&out)), klass};
        if (!call(new_fn_, args, 2) || !out) return false;
        object = out;
        return true;
    }

    bool store_item(uint64_t array, uint32_t index, uint64_t value) noexcept {
        if (!array || !array_store_fn_) return false;
        const uint64_t args[3] = {array, static_cast<uint64_t>(index), value};
        return call(array_store_fn_, args, 3);
    }

    bool new_array(uint32_t count, uint32_t capacity, uint64_t element_class,
                   uint64_t& storage) noexcept {
        storage = 0;
        if (!new_array_fn_) return false;
        const uint64_t args[3] = {static_cast<uint64_t>(count),
                                  static_cast<uint64_t>(capacity), element_class};
        uint64_t rax = 0;
        if (!call(new_array_fn_, args, 3, &rax) || !rax) return false;
        storage = rax;
        return true;
    }

    uint64_t wrapper(uint32_t index) const noexcept {
        uint64_t ptr = 0, klass = 0;
        if (index >= rows_.room || !rows_.storage) return 0;
        if (!r(rows_.storage + kArrayElementsOff + static_cast<uint64_t>(index) * 8u, ptr) ||
            !ptr)
            return 0;
        if (!r(ptr, klass) || klass != rows_.wrapper_class) return 0;
        return ptr;
    }

    uint64_t message(uint32_t index) const noexcept {
        const uint64_t outer = wrapper(index);
        uint64_t ptr = 0, klass = 0;
        uint32_t kind = 0;
        if (!outer || !r(outer + kWrapperWordOff, kind) ||
            (kind != kCondensedMessage && kind != kIncomingMessage) ||
            !r(outer + kWrapperItemOff, ptr) || !ptr || !r(ptr, klass) ||
            klass != program_ + kProgramMsgClassOff)
            return 0;
        return ptr;
    }

    bool grow_list() {
        if (rows_.count < rows_.room) return true;
        if (rows_.count >= kMaxListRows || !new_array_fn_) return false;
        const uint32_t capacity =
            std::min<uint32_t>(kMaxListRows, std::max<uint32_t>(8u, rows_.room * 2u));
        const uint64_t element_class = rows_.wrapper_class;
        const uint32_t count = rows_.count;
        uint64_t storage = 0;
        if (!new_array(count, capacity, element_class, storage)) return false;
        if (!refresh() || count != rows_.count || element_class != rows_.wrapper_class)
            return false;
        uint32_t length = 0, room = 0;
        if (!r(storage + kArrayLengthOff, length) || length != rows_.count ||
            !r(storage + kArrayRoomOff, room) || room != capacity)
            return false;
        for (uint32_t i = 0; i < rows_.count; ++i) {
            uint64_t element = 0;
            if (!r(rows_.storage + kArrayElementsOff + static_cast<uint64_t>(i) * 8u, element))
                return false;
            if (!store_item(storage, i, element)) return false;
        }
        if (!store_phone_reference(rows_.list + kListStorageOff, storage)) return false;
        rows_.storage = storage;
        rows_.room = capacity;
        return true;
    }

    bool build(uint32_t index, uint32_t uid, int kind, uint32_t header_hash,
               uint32_t body_hash) {
        const uint64_t wrap = rows_.wrapper_class;
        const uint64_t msg_class = program_ + kProgramMsgClassOff;
        const uint64_t body_class = program_ + kProgramBodyClassOff;
        if (!notification_descriptor(msg_class, kMsgClassType, 0x68u) ||
            !notification_descriptor(body_class, kBodyClassType, 0x58u))
            return false;
        auto fresh = [&]() -> bool {
            return refresh() && rows_.wrapper_class == wrap && rows_.count == index &&
                   index < rows_.room;
        };
        uint64_t obj = 0;
        auto allocate = [&](uint64_t klass) -> bool {
            return new_object(klass, obj) && fresh();
        };

        // Provisional slot stays in the backing array's scan list; List.Count is only
        // raised once the whole graph is initialized.
        if (!allocate(wrap) || !store_item(rows_.storage, index, obj) ||
            !w<uint32_t>(rows_.storage + kArrayLengthOff, index + 1u) ||
            !allocate(msg_class))
            return false;

        const bool sms = kind == kKindSms;
        const bool call = kind == kKindCall;
        const uint32_t outer_kind = sms ? kIncomingMessage : kCondensedMessage;
        const uint32_t inner_kind = sms ? kBodyTextKind : 0u;
        const uint64_t outer = wrapper(index);
        if (!outer || !w<uint64_t>(outer + kWrapperWordOff, static_cast<uint64_t>(outer_kind)) ||
            !store_phone_reference(outer + kWrapperItemOff, obj) ||
            !allocate(list_class_))
            return false;
        const uint64_t parent = message(index);
        if (!parent || !store_phone_reference(parent + 0x28u, obj)) return false;
        auto child_list = [&]() -> uint64_t {
            const uint64_t current = message(index);
            uint64_t list = 0, klass = 0;
            return current && r(current + 0x28u, list) && list && r(list, klass) &&
                           klass == list_class_
                       ? list
                       : 0;
        };
        uint64_t array = 0;
        if (!new_array(1u, 1u, wrap, array) || !fresh()) return false;
        uint64_t child = child_list();
        if (!child || !store_phone_reference(child + kListStorageOff, array) ||
            !allocate(wrap))
            return false;
        uint64_t storage = 0;
        child = child_list();
        if (!child || !r(child + kListStorageOff, storage) || !storage ||
            !store_item(storage, 0u, obj) || !allocate(body_class))
            return false;
        child = child_list();
        uint64_t inner = 0, klass = 0;
        if (!child || !r(child + kListStorageOff, storage) || !storage ||
            !r(storage + kArrayElementsOff, inner) || !inner || !r(inner, klass) ||
            klass != wrap || !store_phone_reference(inner + kWrapperItemOff, obj))
            return false;

        // Message_Incoming (sms) uses BodyText + _expanded=1 to hide the condensed corner
        // app icon. CondensedMessage (call) uses inner key 0 and the green call badge.
        const uint64_t text = obj;
        const uint64_t row = message(index);
        const uint64_t badge =
            sms ? 0ull : picture_key_for_name("NOTIFICATION_PHONE_ACCEPT");
        return row != 0 &&
               w<uint64_t>(inner + kWrapperWordOff, static_cast<uint64_t>(inner_kind)) &&
               w<uint32_t>(text + 8u, uid) &&
               w<uint32_t>(text + 0x14u, body_hash) &&
               w<uint8_t>(text + 0x5Cu, static_cast<uint8_t>(sms ? 1 : 0)) &&
               w<uint32_t>(child + kListCountOff, 1u) &&
               w<uint32_t>(child + kListChangesOff, 1u) &&
               w<uint32_t>(row + 8u, uid) &&
               w<uint32_t>(row + 0x14u, header_hash) &&
               w<uint8_t>(row + 0x20u, static_cast<uint8_t>(call ? 0 : 1)) &&
               w<uint64_t>(row + 0x30u, badge) &&
               w<uint64_t>(row + 0x38u, kDefaultPictureKey) &&
               w<uint8_t>(row + 0x48u, static_cast<uint8_t>(sms ? 1 : 0)) &&
               w<uint64_t>(row + 0x50u, 0ull) &&
               w<uint32_t>(row + 0x68u, 0u);
    }

    void remove_row(ListState& list, uint32_t index) {
        for (uint32_t i = index; i + 1u < list.count; ++i) {
            uint64_t next = 0;
            (void)r(list.storage + kArrayElementsOff +
                        static_cast<uint64_t>(i + 1u) * 8u,
                    next);
            if (!store_item(list.storage, i, next)) return;
        }
        const uint32_t count = list.count - 1u;
        if (!store_item(list.storage, count, 0ull)) return;
        (void)w<uint32_t>(list.storage + kArrayLengthOff, count);
        (void)w<uint32_t>(list.list + kListCountOff, count);
        (void)w<uint32_t>(list.list + kListChangesOff, list.changes + 1u);
        list.count = count;
        ++list.changes;
        (void)notify_removed(list.field, index);
    }

    const pengvin_host_api_t* host_ = nullptr;
    uint64_t image_base_ = 0;
    uint32_t image_size_ = 0;
    bool verified_ = false;
    bool faulted_ = false;
    bool bound_ever_ = false;
    uint32_t append_failures_ = 0;
    std::string error_;

    uint64_t lock_fn_ = 0;
    uint64_t unlock_fn_ = 0;
    uint64_t lock_obj_ = 0;
    uint64_t notify_field_fn_ = 0;
    uint64_t notify_appended_fn_ = 0;
    uint64_t notify_removed_fn_ = 0;
    uint64_t new_fn_ = 0;
    uint64_t array_store_fn_ = 0;
    uint64_t new_array_fn_ = 0;
    uint64_t resolve_fn_ = 0;
    uint64_t binding_table_ = 0;
    uint64_t young_base_ = 0;
    uint64_t old_base_ = 0;
    uint64_t cards_base_ = 0;

    uint32_t thread_id_ = 0;
    ListState rows_{};
    uint64_t provider_ = 0;
    uint64_t program_ = 0;
    uint64_t list_class_ = 0;
};

Engine g_engine;
GameFeedBackend g_backend;

// Joins PengVIn's CText::Get detour chain (newest link runs first; the original it gives
// us is the previous chain, so VISE's labels, PengVIn's labels and the title keep working).
bool install_ctext_detour(const pengvin_host_api_t* host, std::string& error) {
    if (!host) {
        error = "host is missing";
        return false;
    }
    if (!host->detours.install) {
        error = "host has no detour chains (mod ABI 1.6 or newer is needed)";
        return false;
    }
    if (!host->title_base) {
        error = "title image is unknown";
        return false;
    }
    if (host->title_image_size != 0 &&
        (kCtextGetRva > host->title_image_size ||
         kCtextGetMinBytes > host->title_image_size - kCtextGetRva)) {
        error = "CText::Get is outside the title image";
        return false;
    }
    if (g_detour_installed.load(std::memory_order_acquire) &&
        g_detour_handle.load(std::memory_order_acquire) != 0)
        return true;

    uintptr_t detour_addr = 0;
    const auto detour_fn = &vicord_ctext_get;
    static_assert(sizeof(detour_addr) == sizeof(detour_fn), "function pointer size");
    std::memcpy(&detour_addr, &detour_fn, sizeof(detour_addr));

    pengvin_detour_desc_t desc{};
    desc.size = sizeof(desc);
    desc.flags = 0;
    desc.target = static_cast<uintptr_t>(host->title_base + kCtextGetRva);
    desc.expected = nullptr;
    desc.expected_len = 0;
    desc.detour = detour_addr;
    desc.out_original = &g_ctext_original;
    uint64_t handle = 0;
    const uint32_t code = host->detours.install(host->detours.ctx, &desc, &handle);
    if (code != PENGVIN_HOOK_OK) {
        error = "CText::Get detour install failed (code " + std::to_string(code) + ")";
        return false;
    }
    g_detour_handle.store(handle, std::memory_order_release);
    g_detour_installed.store(true, std::memory_order_release);
    return true;
}

void disable_ctext_detour_best_effort() noexcept {
    const uint64_t handle = g_detour_handle.exchange(0, std::memory_order_acq_rel);
    g_detour_installed.store(false, std::memory_order_release);
    if (handle == 0) return;
    const pengvin_host_api_t* host = g_host.load(std::memory_order_acquire);
    if (host && host->detours.set_enabled) {
        (void)host->detours.set_enabled(host->detours.ctx, handle, false);
    }
}

// --- Text helpers -----------------------------------------------------------

std::size_t utf8_floor(std::string_view s, std::size_t max_bytes) noexcept {
    if (s.size() <= max_bytes) return s.size();
    std::size_t n = max_bytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0u) == 0x80u) --n;
    return n;
}

std::string clean_feed_text(const std::string& in, std::size_t max_bytes) {
    std::string out;
    out.reserve(std::min(in.size(), max_bytes + 8u));
    for (const char c : in) {
        const unsigned char b = static_cast<unsigned char>(c);
        out.push_back((b < 0x20u || b == 0x7Fu) ? ' ' : c);
    }
    std::size_t a = 0;
    while (a < out.size() && out[a] == ' ') ++a;
    std::size_t b = out.size();
    while (b > a && out[b - 1u] == ' ') --b;
    out = out.substr(a, b - a);
    if (out.size() > max_bytes) out.resize(utf8_floor(out, max_bytes));
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// namespace game_notify: picture key, text pool, hook callback, engine, tests
// ---------------------------------------------------------------------------

uint64_t picture_key_for_name(std::string_view name) noexcept {
    constexpr uint64_t c1 = 0x87C37B91114253D5ull;
    constexpr uint64_t c2 = 0x4CF5AD432745937Full;
    const auto rotl = [](uint64_t x, unsigned r) { return (x << r) | (x >> (64u - r)); };
    const auto fmix = [](uint64_t k) {
        k ^= k >> 33u;
        k *= 0xFF51AFD7ED558CCDull;
        k ^= k >> 33u;
        k *= 0xC4CEB9FE1A85EC53ull;
        k ^= k >> 33u;
        return k;
    };
    const auto byte_at = [name](std::size_t i) -> uint8_t {
        char c = name[i];
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
        else if (c == '\\')
            c = '/';
        return static_cast<uint8_t>(c);
    };

    uint64_t h1 = 0u;
    uint64_t h2 = 0u;
    const std::size_t length = name.size();
    const std::size_t blocks = length / 16u;
    for (std::size_t i = 0; i < blocks; ++i) {
        uint64_t k1 = 0u;
        uint64_t k2 = 0u;
        for (std::size_t b = 0; b < 8u; ++b) {
            k1 |= static_cast<uint64_t>(byte_at(i * 16u + b)) << (b * 8u);
            k2 |= static_cast<uint64_t>(byte_at(i * 16u + 8u + b)) << (b * 8u);
        }
        k1 *= c1;
        k1 = rotl(k1, 31u);
        k1 *= c2;
        h1 ^= k1;
        h1 = rotl(h1, 27u);
        h1 += h2;
        h1 = h1 * 5u + 0x52DCE729u;
        k2 *= c2;
        k2 = rotl(k2, 33u);
        k2 *= c1;
        h2 ^= k2;
        h2 = rotl(h2, 31u);
        h2 += h1;
        h2 = h2 * 5u + 0x38495AB5u;
    }

    const std::size_t tail = length - blocks * 16u;
    uint64_t k1 = 0u;
    uint64_t k2 = 0u;
    for (std::size_t i = tail; i > 8u; --i)
        k2 ^= static_cast<uint64_t>(byte_at(blocks * 16u + i - 1u)) << ((i - 9u) * 8u);
    if (tail > 8u) {
        k2 *= c2;
        k2 = rotl(k2, 33u);
        k2 *= c1;
        h2 ^= k2;
    }
    const std::size_t low = tail < 8u ? tail : 8u;
    for (std::size_t i = low; i > 0u; --i)
        k1 ^= static_cast<uint64_t>(byte_at(blocks * 16u + i - 1u)) << ((i - 1u) * 8u);
    if (low > 0u) {
        k1 *= c1;
        k1 = rotl(k1, 31u);
        k1 *= c2;
        h1 ^= k1;
    }

    h1 ^= static_cast<uint64_t>(length);
    h2 ^= static_cast<uint64_t>(length);
    h1 += h2;
    h2 += h1;
    h1 = fmix(h1);
    h2 = fmix(h2);
    h1 += h2;
    h2 += h1;
    return h1;
}

uint32_t add_text(std::string_view text) noexcept {
    if (text.empty() || text.size() > kTextMax) return 0u;
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < 0x20u || byte == 0x7Fu) return 0u;
    }
    try {
        std::lock_guard<std::mutex> guard(g_text_mu);
        for (std::size_t i = 0; i < kTextSlots; ++i) {
            const uint32_t hash = g_text_hashes[i].load(std::memory_order_acquire);
            if (hash == 0u) continue;
            if (std::string_view(g_text_buffers[i].data()) == text) return hash;
        }
        for (std::size_t i = 0; i < kTextSlots; ++i) {
            if (g_text_hashes[i].load(std::memory_order_acquire) != 0u) continue;
            auto& buffer = g_text_buffers[i];
            std::memcpy(buffer.data(), text.data(), text.size());
            buffer[text.size()] = '\0';
            const uint32_t hash = kTextHashFirst + static_cast<uint32_t>(i);
            g_text_hashes[i].store(hash, std::memory_order_release);
            return hash;
        }
    } catch (...) {
    }
    return 0u;
}

const char* lookup_text(uint32_t hash) noexcept {
    if (hash < kTextHashFirst) return nullptr;
    const uint32_t index = hash - kTextHashFirst;
    if (index >= kTextSlots) return nullptr;
    if (g_text_hashes[index].load(std::memory_order_acquire) != hash) return nullptr;
    return g_text_buffers[index].data();
}

void reset_text_pool_for_tests() noexcept {
    std::lock_guard<std::mutex> guard(g_text_mu);
    for (std::size_t i = 0; i < kTextSlots; ++i) {
        g_text_hashes[i].store(0u, std::memory_order_release);
        g_text_buffers[i].fill('\0');
    }
}

std::size_t text_pool_used_for_tests() noexcept {
    std::lock_guard<std::mutex> guard(g_text_mu);
    std::size_t used = 0;
    for (std::size_t i = 0; i < kTextSlots; ++i) {
        if (g_text_hashes[i].load(std::memory_order_acquire) != 0u) ++used;
    }
    return used;
}

void set_ctext_original_for_tests(const void* fn) noexcept {
    __atomic_store_n(&g_ctext_original, reinterpret_cast<uintptr_t>(fn),
                     __ATOMIC_RELEASE);
}

const void* get_ctext_original_for_tests() noexcept {
    return reinterpret_cast<const void*>(
        __atomic_load_n(&g_ctext_original, __ATOMIC_ACQUIRE));
}

void set_clock_for_tests(Engine::ClockFn fn) noexcept {
    g_engine.set_clock(fn);
}

// --- Engine ----------------------------------------------------------------

void Engine::configure(FeedBackend* backend, ClockFn clock, uint32_t uid_first) {
    std::lock_guard<std::mutex> lock(mu_);
    backend_ = backend;
    clock_ = clock;
    next_uid_ = uid_first ? uid_first : kUidFirst;
    for (auto& item : items_) item = Item{};
    available_ = false;
    stopped_ = false;
}

void Engine::set_clock(ClockFn clock) noexcept { clock_ = clock; }

void Engine::set_available(bool value) noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    available_ = value;
}

bool Engine::available() const noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    return available_;
}

bool Engine::stopped() const noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    return stopped_;
}

bool Engine::has_work() const noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& item : items_) {
        if (item.uid != 0) return true;
    }
    return false;
}

std::size_t Engine::item_count() const noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    std::size_t n = 0;
    for (const auto& item : items_) {
        if (item.uid != 0) ++n;
    }
    return n;
}

uint64_t Engine::now_ms() const noexcept {
    if (clock_) return clock_();
    return steady_now_ms();
}

bool Engine::enqueue(int kind, uint32_t header_hash, uint32_t body_hash,
                     uint32_t duration_ms) {
    if (kind != kKindSms && kind != kKindCall) return false;
    if (header_hash == 0u || body_hash == 0u) return false;
    if (duration_ms == 0u) duration_ms = 4000u;
    if (duration_ms < 1000u) duration_ms = 1000u;
    if (duration_ms > 30000u) duration_ms = 30000u;

    std::lock_guard<std::mutex> lock(mu_);
    if (stopped_ || !available_ || !backend_) return false;
    const uint64_t expires = now_ms() + static_cast<uint64_t>(duration_ms);

    // Dedup: an identical notification already queued or on screen just stays longer.
    for (auto& item : items_) {
        if (item.uid == 0) continue;
        if (item.kind == static_cast<uint8_t>(kind) && item.header_hash == header_hash &&
            item.body_hash == body_hash) {
            if (expires > item.expires_ms) item.expires_ms = expires;
            return true;
        }
    }
    for (auto& item : items_) {
        if (item.uid != 0) continue;
        item = Item{};
        item.uid = next_uid_++;
        if (next_uid_ == 0u) next_uid_ = kUidFirst;
        item.header_hash = header_hash;
        item.body_hash = body_hash;
        item.expires_ms = expires;
        item.kind = static_cast<uint8_t>(kind);
        item.published = false;
        return true;
    }
    return false;
}

void Engine::tick() {
    std::lock_guard<std::mutex> lock(mu_);
    if (stopped_ || !backend_) return;
    backend_->begin_tick();
    const uint64_t now = now_ms();
    for (auto& item : items_) {
        if (item.uid == 0) continue;
        const bool retiring = now >= item.expires_ms;
        if (retiring && !item.published) {
            backend_->on_unpublished_expiry();
            item = Item{};
            continue;
        }
        if ((retiring || !item.published) && backend_->refresh()) {
            if (retiring) {
                if (backend_->remove(item.uid, item.header_hash)) item = Item{};
            } else if (!item.published) {
                if (backend_->append(item.uid, item.kind, item.header_hash, item.body_hash)) {
                    item.published = true;
                } else {
                    item = Item{};
                }
            }
        }
        if (retiring && item.uid != 0) {
            if (!backend_->provider_bound_any_thread()) item = Item{};
        }
    }
}

void Engine::shutdown() {
    std::lock_guard<std::mutex> lock(mu_);
    if (stopped_) {
        for (auto& item : items_) item = Item{};
        available_ = false;
        return;
    }
    stopped_ = true;
    available_ = false;
    if (backend_) {
        backend_->begin_tick();
        for (auto& item : items_) {
            if (item.uid == 0) continue;
            if (!item.published) {
                item = Item{};
                continue;
            }
            if (backend_->refresh()) {
                if (backend_->remove(item.uid, item.header_hash)) {
                    item = Item{};
                    continue;
                }
            }
            if (item.uid != 0 && !backend_->provider_bound_any_thread()) item = Item{};
        }
    }
    for (auto& item : items_) item = Item{};
}

}  // namespace game_notify

// ---------------------------------------------------------------------------
// Global mod API
// ---------------------------------------------------------------------------

extern "C" VICORD_MS_ABI const uint8_t* vicord_ctext_get(void* ctx, uint32_t hash,
                                                         uint32_t flag) noexcept {
    using namespace game_notify;
    if (const char* text = lookup_text(hash)) {
        return reinterpret_cast<const uint8_t*>(text);
    }
    const uintptr_t original = __atomic_load_n(&g_ctext_original, __ATOMIC_ACQUIRE);
    if (!original) return nullptr;
    using OriginalFn = const uint8_t*(VICORD_MS_ABI*)(void*, uint32_t, uint32_t);
    OriginalFn fn = nullptr;
    static_assert(sizeof(fn) == sizeof(original), "function pointer size");
    std::memcpy(&fn, &original, sizeof(fn));
    return fn(ctx, hash, flag);
}

bool game_notify_init(const pengvin_host_api_t* host) {
    using namespace game_notify;

    // Disable a link left over from a previous init in this process (best effort).
    try {
        disable_ctext_detour_best_effort();
    } catch (...) {
    }
    g_tick_needed.store(0u, std::memory_order_release);
    g_detour_warned.store(false, std::memory_order_release);
    g_verify_warned.store(false, std::memory_order_release);
    g_fault_warned.store(false, std::memory_order_release);
    g_pool_warned.store(false, std::memory_order_release);
    g_host.store(nullptr, std::memory_order_release);
    g_backend.reset();
    g_engine.configure(&g_backend, &steady_now_ms, kUidFirst);

    if (!host) return false;
    if (host->abi_version != PENGVIN_MOD_ABI_VERSION) return false;
    if (host->size < offsetof(pengvin_host_api_t, memory) + sizeof(pengvin_memory_api_t))
        return false;
    if (host->size < offsetof(pengvin_host_api_t, detours) + sizeof(pengvin_detours_api_t))
        return false;
    if (!host->memory.read || !host->memory.write || !host->memory.call_win64) return false;
    if (!host->title_base || !host->title_image_size) return false;

    g_host.store(host, std::memory_order_release);
    // Feed symbols are verified and the CText::Get detour is joined on the first tick
    // (title script thread), never through pre-boot staging.
    g_tick_needed.store(1u, std::memory_order_release);
    return true;
}

bool game_notify_available() { return game_notify::g_engine.available(); }

bool game_notify_push(int kind, const std::string& header, const std::string& body,
                      uint32_t duration_ms) {
    using namespace game_notify;
    if (kind != kKindSms && kind != kKindCall) return false;
    if (!g_engine.available()) return false;
    std::string h = clean_feed_text(header, kFeedTextMaxBytes);
    if (h.empty()) h = "Phone";
    std::string b = clean_feed_text(body, kFeedTextMaxBytes);
    if (b.empty()) return false;
    const uint32_t header_hash = add_text(h);
    const uint32_t body_hash = add_text(b);
    if (header_hash == 0u || body_hash == 0u) {
        log_once_cstr(g_pool_warned, g_host.load(std::memory_order_acquire), PENGVIN_LOG_WARN,
                      "native notification text pool is full; falling back to overlay toasts");
        return false;
    }
    const bool queued = g_engine.enqueue(kind, header_hash, body_hash, duration_ms);
    if (queued) g_tick_needed.store(1u, std::memory_order_release);
    return queued;
}

void game_notify_tick() {
    using namespace game_notify;
    if (g_tick_needed.load(std::memory_order_acquire) == 0u) return;
    const pengvin_host_api_t* const host = g_host.load(std::memory_order_acquire);
    if (!host) {
        g_tick_needed.store(0u, std::memory_order_release);
        return;
    }
    try {
        if (!g_backend.verified()) {
            std::string error;
            if (!g_backend.verify_symbols(host, error)) {
                g_engine.set_available(false);
                log_once(g_verify_warned, host, PENGVIN_LOG_WARN,
                         "native game notifications unavailable: " + error +
                             "; falling back to overlay toasts");
                g_tick_needed.store(0u, std::memory_order_release);
                return;
            }
        }
        if (!g_detour_installed.load(std::memory_order_acquire)) {
            std::string error;
            if (!install_ctext_detour(host, error)) {
                g_engine.set_available(false);
                log_once(g_detour_warned, host, PENGVIN_LOG_WARN,
                         "native game notifications unavailable: " + error +
                             "; falling back to overlay toasts");
                g_tick_needed.store(0u, std::memory_order_release);
                return;
            }
            g_engine.set_available(!g_engine.stopped());
        }
        g_engine.tick();
        if (g_backend.faulted()) {
            g_engine.set_available(false);
            if (!g_fault_warned.exchange(true, std::memory_order_acq_rel)) {
                log_line(host, PENGVIN_LOG_WARN,
                         std::string("native game notifications disabled: ") +
                             g_backend.fault_reason() + "; falling back to overlay toasts");
            }
        }
        const uint32_t need = g_engine.has_work() ? 1u : 0u;
        g_tick_needed.store(need, std::memory_order_release);
        // Close the race with a concurrent push that set the flag while we were storing 0:
        // any push whose flag store could be overwritten here already enqueued its item.
        if (need == 0u && g_engine.has_work())
            g_tick_needed.store(1u, std::memory_order_release);
    } catch (...) {
        g_engine.set_available(false);
        g_tick_needed.store(0u, std::memory_order_release);
    }
}

void game_notify_shutdown() {
    using namespace game_notify;
    try {
        g_engine.shutdown();
    } catch (...) {
    }
    try {
        disable_ctext_detour_best_effort();
    } catch (...) {
    }
    g_tick_needed.store(0u, std::memory_order_release);
    g_engine.set_available(false);
}
