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
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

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

// AC26 handsfree: while the title call UI is ended but the Discord call keeps running, the
// title shows a misleading "Call ended" banner/notification. During the capture window after
// handsfree we recognise that text at CText::Get and remember its hash; while suppression stays
// active the hash is answered with kHandsfreeContinueText, and the tick removes any matching
// title-ended row from the HUD feed.
constexpr uint64_t kCallEndedCaptureWindowMs = 15000u;
constexpr std::size_t kMaxCallEndedHashes = 8u;
std::atomic<bool> g_call_ended_suppress{false};
std::atomic<uint64_t> g_call_ended_capture_until_ms{0};
std::array<std::atomic<uint32_t>, kMaxCallEndedHashes> g_call_ended_hashes{};

// AC26 prompt timing: watch for the title's call banner row in the HUD feed.
constexpr uint32_t kPengvinLabelFirst = 0x50650000u;
constexpr uint32_t kPengvinLabelLast = 0x5065FFFFu;
std::atomic<bool> g_watch_title_banner{false};
std::atomic<bool> g_title_banner_present{false};
std::atomic<uint32_t> g_tick_needed{0};
std::atomic<bool> g_detour_warned{false};
std::atomic<bool> g_verify_warned{false};
std::atomic<bool> g_fault_warned{false};
std::atomic<bool> g_pool_warned{false};
std::atomic<bool> g_picture_warned{false};
std::atomic<bool> g_avatar_image_logged{false};
std::atomic<bool> g_picture_registered_logged{false};
std::atomic<bool> g_avatar_timeout_warned{false};
std::atomic<bool> g_override_warned{false};

// The avatar picture key handed to GameFeedBackend::append for the notification being
// published (FeedBackend::append's public signature is hashes-only).
std::atomic<uint64_t> g_append_picture_key{0};

// Native contextual Up prompt state (title script thread; shutdown may read/clear).
std::atomic<bool> g_prompt_created{false};
std::atomic<uint32_t> g_prompt_handle{0};
std::atomic<bool> g_prompt_disabled{false};
std::atomic<bool> g_prompt_warned{false};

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

// --- Picture registration (VISE PictureInsert port) -------------------------

constexpr uint32_t kPictureStoreRva = 0xAB42E88u;
constexpr uint32_t kPictureStoreVtableRva = 0x61CF7C0u;
constexpr uint32_t kPictureCreateTextureRva = 0x34BEB0u;
constexpr uint32_t kHudAllocateRva = 0x4F97130u;
constexpr uint32_t kPictureMakeDictionaryRva = 0x1D5A370u;
constexpr uint32_t kPictureAddTextureRva = 0x5C061F0u;
constexpr uint32_t kPictureRegisterDictionaryRva = 0x1D5A3E0u;
constexpr uint32_t kPictureKeyExistsRva = 0x1D5A310u;
constexpr uint32_t kPictureSlotHoldersRva = 0x503F4F0u;
constexpr uint32_t kPictureRemoveSlotRva = 0x25EFAF0u;
constexpr uint32_t kPictureReleaseTextureRva = 0x4FB0380u;
constexpr uint32_t kPictureStoreLookupRva = 0x1A2FED0u;
constexpr uint32_t kPictureAssetOverrideRva = 0x4037A10u;
constexpr uint32_t kPictureReadyRva = 0x13B8A20u;
constexpr uint32_t kPictureNaturalSizeRva = 0x15BE960u;
constexpr uint32_t kPictureOverrideMaxSide = 2048u;
constexpr uint64_t kStockWallpaperKey = 0xC58E8A5D46542B25ull;
constexpr uint64_t kStockBlurredWallpaperKey = 0x54F160E4511CF7A3ull;
constexpr std::size_t kPictureLookupEntries = 128u;

constexpr std::size_t kMaxStoredImages = 32;
constexpr std::size_t kMaxImageStoreBytes = 4u * 1024u * 1024u;
constexpr std::size_t kMaxRegisteredPictures = 64;
// How long a notification waits for its avatar image before publishing with the stock icon.
constexpr uint64_t kAvatarGraceMs = 1500u;

const SymbolSpec kPictureSymbols[] = {
    {"picture.create_texture", kPictureCreateTextureRva,
     "41 57 41 56 41 55 41 54 56 57 55 53 48 83 EC 68"},
    {"picture.make_dictionary", kPictureMakeDictionaryRva, "56 48 83 EC 20 48 89 CE E8"},
    {"picture.dictionary_arrays", kPictureMakeDictionaryRva + 0x2Eu,
     "48 89 46 20 89 46 28 48 89 46 30 89 46 38"},
    {"picture.add_texture", kPictureAddTextureRva,
     "56 57 53 48 83 EC 30 48 89 CF 89 54 24 24 4C 89 C6 48 83 C1 20 31 DB 0F B7 47 28"},
    {"picture.texture_array", kPictureAddTextureRva + 0x2Bu,
     "48 83 C7 30 4C 8D 44 24 28 89 DA 48 89 F9 49 89 30"},
    {"picture.register_dictionary", kPictureRegisterDictionaryRva,
     "41 57 41 56 56 57 55 53 48 83 EC 28 48 89 CF 48 8B 09"},
    {"picture.key_exists", kPictureKeyExistsRva,
     "44 8B 91 98 00 00 00 49 89 D0 48 89 D0 31 D2"},
    {"picture.slot_holders", kPictureSlotHoldersRva,
     "41 56 56 57 53 48 83 EC 28 89 D6 89 CF E8"},
    {"picture.remove_slot", kPictureRemoveSlotRva,
     "41 56 56 57 53 48 83 EC 28 48 8B 01 48 89 CF"},
    {"picture.release_texture", kPictureReleaseTextureRva,
     "56 48 83 EC 20 66 B8 FF FF 66 F0 0F C1 41 46"},
    {"hud.allocate", kHudAllocateRva, "BA 10 00 00 00 E9"},
};

// ASCII case-folded JOAAT32, identical to VISE's joaat().
uint32_t joaat_hash(std::string_view text) noexcept {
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

// The game's texture description / source, copied byte-for-byte from VISE.
struct TextureDescBytes {
    uint16_t width = 0u;
    uint16_t height = 0u;
    uint16_t mips = 1u;
    uint8_t unk6 = 1u;
    uint8_t format = 0x1Cu;  // DXGI_FORMAT_R8G8B8A8_UNORM
    uint8_t unk8 = 0xFFu;
    uint8_t unk9 = 0u;
    uint8_t unk10 = 1u;
    uint8_t unk11 = 0u;
    uint8_t flags12 = 0u;
    uint8_t flags13 = 0u;  // bit 1 set: kept to a few formats (not RGBA8)
    uint8_t reserved14[2]{};
};
static_assert(sizeof(TextureDescBytes) == 16u, "the game reads 14 bytes of a texture description");
static_assert(offsetof(TextureDescBytes, flags13) == 0xDu, "the game's flags byte sits at +0xD");

struct TextureSourceBytes {
    const void* pixels = nullptr;
    uint64_t size = 0u;
    uint64_t reserved[3]{};
};
static_assert(sizeof(TextureSourceBytes) == 40u, "TextureSourceBytes layout");

using CreateTextureFn = void* (VICORD_MS_ABI*)(uint64_t, const void*, uint32_t, uint32_t,
                                               const void*, uint32_t, uint8_t, void*, uint64_t,
                                               void*);

struct CreateTextureCall {
    CreateTextureFn fn = nullptr;
    uint64_t a0 = 0;
    const void* a1 = nullptr;
    uint32_t a2 = 0;
    uint32_t a3 = 0;
    const void* a4 = nullptr;
    uint32_t a5 = 0;
    uint8_t a6 = 0;
    void* a7 = nullptr;
    uint64_t a8 = 0;
    void* a9 = nullptr;
    void* result = nullptr;
};

void* VICORD_MS_ABI create_texture_win64(CreateTextureCall* c) noexcept {
    return c->fn(c->a0, c->a1, c->a2, c->a3, c->a4, c->a5, c->a6, c->a7, c->a8, c->a9);
}

void create_texture_guarded_thunk(uintptr_t arg) {
    auto* c = reinterpret_cast<CreateTextureCall*>(arg);
    c->result = create_texture_win64(c);
}

struct ImageData {
    uint32_t id = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    std::vector<uint8_t> rgba;
    uint64_t last_used = 0;
};

class ImageStore {
public:
    void clear() noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        images_.clear();
        bytes_ = 0;
        clock_ = 0;
    }

    bool set(uint32_t image_id, uint16_t width, uint16_t height,
             const std::vector<uint8_t>& rgba) {
        if (image_id == 0u || width == 0u || height == 0u || width > 4096u || height > 4096u)
            return false;
        const std::size_t expected = static_cast<std::size_t>(width) * height * 4u;
        if (rgba.size() != expected || expected > kMaxImageStoreBytes) return false;
        try {
            auto data = std::make_shared<ImageData>();
            data->id = image_id;
            data->width = width;
            data->height = height;
            data->rgba = rgba;
            std::lock_guard<std::mutex> lock(mu_);
            for (std::size_t i = 0; i < images_.size(); ++i) {
                if (images_[i]->id == image_id) {
                    bytes_ -= images_[i]->rgba.size();
                    images_.erase(images_.begin() + static_cast<std::ptrdiff_t>(i));
                    break;
                }
            }
            while (!images_.empty() &&
                   (images_.size() >= kMaxStoredImages ||
                    bytes_ + expected > kMaxImageStoreBytes)) {
                std::size_t oldest = 0;
                for (std::size_t i = 1; i < images_.size(); ++i) {
                    if (images_[i]->last_used < images_[oldest]->last_used) oldest = i;
                }
                bytes_ -= images_[oldest]->rgba.size();
                images_.erase(images_.begin() + static_cast<std::ptrdiff_t>(oldest));
            }
            data->last_used = ++clock_;
            images_.push_back(data);
            bytes_ += expected;
            return true;
        } catch (...) {
            return false;
        }
    }

    std::shared_ptr<const ImageData> get(uint32_t image_id) {
        std::lock_guard<std::mutex> lock(mu_);
        for (auto& image : images_) {
            if (image->id == image_id) {
                image->last_used = ++clock_;
                return image;
            }
        }
        return nullptr;
    }

private:
    std::mutex mu_;
    std::vector<std::shared_ptr<ImageData>> images_;
    std::size_t bytes_ = 0;
    uint64_t clock_ = 0;
};

// --- Picture asset override hooks (VISE override_symbols port) ----------------

struct OverrideTableEntry {
    std::atomic<uint64_t> key{0};
    uint32_t texture_hash = 0;
    uint32_t width = 0;
    uint32_t height = 0;
};

std::array<OverrideTableEntry, kPictureLookupEntries> g_override_pictures{};
std::atomic<uint32_t> g_override_picture_count{0};

alignas(8) uintptr_t g_override_asset_original = 0;
alignas(8) uintptr_t g_override_ready_original = 0;
alignas(8) uintptr_t g_override_size_original = 0;
std::atomic<uint64_t> g_override_asset_handle{0};
std::atomic<uint64_t> g_override_ready_handle{0};
std::atomic<uint64_t> g_override_size_handle{0};
std::atomic<bool> g_override_installed{false};
std::atomic<uintptr_t> g_override_store_lookup{0};

void clear_picture_override_table() noexcept {
    for (auto& entry : g_override_pictures) {
        entry.key.store(0u, std::memory_order_relaxed);
    }
    g_override_picture_count.store(0u, std::memory_order_release);
}

bool publish_picture_override_entry(uint64_t key, uint32_t texture_hash, uint32_t width,
                                    uint32_t height) noexcept {
    if (key == 0u) return false;
    const uint32_t index = g_override_picture_count.load(std::memory_order_relaxed);
    if (index >= kPictureLookupEntries) return false;
    OverrideTableEntry& entry = g_override_pictures[index];
    entry.texture_hash = texture_hash;
    entry.width = width;
    entry.height = height;
    entry.key.store(key, std::memory_order_release);
    g_override_picture_count.store(index + 1u, std::memory_order_release);
    return true;
}

bool lookup_picture_override(uint64_t key, uint32_t& texture_hash, uint32_t& width,
                             uint32_t& height) noexcept {
    if (key == 0u) return false;
    uint32_t count = g_override_picture_count.load(std::memory_order_acquire);
    if (count > kPictureLookupEntries) count = static_cast<uint32_t>(kPictureLookupEntries);
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t entry_key =
            g_override_pictures[i].key.load(std::memory_order_acquire);
        if (entry_key != key) continue;
        texture_hash = g_override_pictures[i].texture_hash;
        width = g_override_pictures[i].width;
        height = g_override_pictures[i].height;
        return true;
    }
    return false;
}

bool find_override_picture(uint64_t key, uint32_t& texture_hash, uint32_t& width,
                           uint32_t& height) noexcept {
    if (key == 0u || key == kStockWallpaperKey || key == kStockBlurredWallpaperKey)
        return false;
    if (!lookup_picture_override(key, texture_hash, width, height)) return false;
    return width > 0u && height > 0u && width <= kPictureOverrideMaxSide &&
           height <= kPictureOverrideMaxSide;
}

using AssetOverrideOriginalFn = void* (VICORD_MS_ABI*)(void*, void*, uint64_t, void*);
using PictureReadyOriginalFn = uint8_t (VICORD_MS_ABI*)(const void*);
using PictureSizeOriginalFn = void (VICORD_MS_ABI*)(float*, uint64_t);
using StoreLookupFn = void* (VICORD_MS_ABI*)(void*, uint32_t, uint64_t, uint32_t, const void*);

struct OverrideStoreCall {
    StoreLookupFn fn = nullptr;
    void* renderer = nullptr;
    uint32_t flags = 0;
    uint64_t key = 0;
    uint32_t hash = 0;
    const void* rect = nullptr;
    void* result = nullptr;
};

void override_store_guarded_thunk(uintptr_t arg) {
    auto* call = reinterpret_cast<OverrideStoreCall*>(arg);
    if (call && call->fn) {
        call->result =
            call->fn(call->renderer, call->flags, call->key, call->hash, call->rect);
    }
}

struct ReadyKeyReadCall {
    const void* reference = nullptr;
    uint64_t key = 0;
    bool read = false;
};

void ready_key_read_guarded_thunk(uintptr_t arg) {
    auto* call = reinterpret_cast<ReadyKeyReadCall*>(arg);
    if (!call || !call->reference) return;
    std::memcpy(&call->key, static_cast<const uint8_t*>(call->reference) + 8u,
                sizeof(call->key));
    call->read = true;
}

extern "C" VICORD_MS_ABI void* vicord_asset_override(void* context, void* data,
                                                      uint64_t asset_key,
                                                      void* place) noexcept {
    uint32_t texture_hash = 0, width = 0, height = 0;
    if (context && data && place &&
        find_override_picture(asset_key, texture_hash, width, height)) {
        const uintptr_t lookup = g_override_store_lookup.load(std::memory_order_acquire);
        if (lookup != 0u) {
            void* renderer = nullptr;
            std::memcpy(&renderer, static_cast<const uint8_t*>(context) + 0x18u,
                        sizeof(renderer));
            uint32_t flags = 0;
            std::memcpy(&flags, static_cast<const uint8_t*>(data) + 0x10u, sizeof(flags));
            alignas(16) std::array<float, 4> rectangle{};
            std::memcpy(rectangle.data(), place, sizeof(rectangle));
            if (renderer) {
                OverrideStoreCall call;
                StoreLookupFn fn = nullptr;
                static_assert(sizeof(fn) == sizeof(lookup), "function pointer size");
                std::memcpy(&fn, &lookup, sizeof(fn));
                call.fn = fn;
                call.renderer = renderer;
                call.flags = flags;
                call.key = asset_key;
                call.hash = texture_hash;
                call.rect = rectangle.data();
                const pengvin_host_api_t* host = g_host.load(std::memory_order_acquire);
                bool ran = false;
                if (host && host->memory_ext.run_guarded) {
                    uint32_t signal = 0;
                    uintptr_t fault_addr = 0;
                    if (host->memory_ext.run_guarded(
                            host->memory_ext.ctx, &override_store_guarded_thunk,
                            reinterpret_cast<uintptr_t>(&call), &signal, &fault_addr)) {
                        ran = true;
                    }
                } else {
                    override_store_guarded_thunk(reinterpret_cast<uintptr_t>(&call));
                    ran = true;
                }
                if (ran && call.result) return call.result;
            }
        }
    }
    const uintptr_t original =
        __atomic_load_n(&g_override_asset_original, __ATOMIC_ACQUIRE);
    if (original == 0u) return nullptr;
    AssetOverrideOriginalFn fn = nullptr;
    static_assert(sizeof(fn) == sizeof(original), "function pointer size");
    std::memcpy(&fn, &original, sizeof(fn));
    return fn(context, data, asset_key, place);
}

extern "C" VICORD_MS_ABI uint8_t vicord_picture_ready(const void* reference) noexcept {
    if (reference) {
        uint64_t key = 0;
        bool have_key = false;
        const pengvin_host_api_t* host = g_host.load(std::memory_order_acquire);
        if (host && host->memory.read) {
            have_key = host->memory.read(reinterpret_cast<uintptr_t>(reference) + 8u,
                                         reinterpret_cast<uint8_t*>(&key), sizeof(key));
        } else if (host && host->memory_ext.run_guarded) {
            ReadyKeyReadCall call{reference, 0u, false};
            uint32_t signal = 0;
            uintptr_t fault_addr = 0;
            if (host->memory_ext.run_guarded(
                    host->memory_ext.ctx, &ready_key_read_guarded_thunk,
                    reinterpret_cast<uintptr_t>(&call), &signal, &fault_addr)) {
                key = call.key;
                have_key = call.read;
            }
        }
        uint32_t texture_hash = 0, width = 0, height = 0;
        if (have_key && find_override_picture(key, texture_hash, width, height)) return 1u;
    }
    const uintptr_t original =
        __atomic_load_n(&g_override_ready_original, __ATOMIC_ACQUIRE);
    if (original == 0u) return 0u;
    PictureReadyOriginalFn fn = nullptr;
    static_assert(sizeof(fn) == sizeof(original), "function pointer size");
    std::memcpy(&fn, &original, sizeof(fn));
    return fn(reference);
}

extern "C" VICORD_MS_ABI void vicord_picture_size(float* out_size, uint64_t key) noexcept {
    uint32_t texture_hash = 0, width = 0, height = 0;
    if (out_size && find_override_picture(key, texture_hash, width, height)) {
        out_size[0] = static_cast<float>(width);
        out_size[1] = static_cast<float>(height);
        return;
    }
    const uintptr_t original =
        __atomic_load_n(&g_override_size_original, __ATOMIC_ACQUIRE);
    if (original != 0u) {
        PictureSizeOriginalFn fn = nullptr;
        static_assert(sizeof(fn) == sizeof(original), "function pointer size");
        std::memcpy(&fn, &original, sizeof(fn));
        fn(out_size, key);
    } else if (out_size) {
        out_size[0] = 0.0f;
        out_size[1] = 0.0f;
    }
}

void disable_override_hooks(const pengvin_host_api_t* host) noexcept {
    const uint64_t handles[3] = {
        g_override_asset_handle.exchange(0u, std::memory_order_acq_rel),
        g_override_ready_handle.exchange(0u, std::memory_order_acq_rel),
        g_override_size_handle.exchange(0u, std::memory_order_acq_rel),
    };
    const bool any_handle = handles[0] != 0u || handles[1] != 0u || handles[2] != 0u;
    if (any_handle && host && host->detours.set_enabled) {
        for (const uint64_t handle : handles) {
            if (handle != 0u) {
                (void)host->detours.set_enabled(host->detours.ctx, handle, false);
            }
        }
    }
    g_override_installed.store(false, std::memory_order_release);
    g_override_store_lookup.store(0u, std::memory_order_release);
    clear_picture_override_table();
}

bool install_override_hooks(const pengvin_host_api_t* host, uint64_t image_base,
                            uint32_t image_size, std::string& error) {
    if (g_override_installed.load(std::memory_order_acquire)) return true;
    if (!host || !host->detours.install) {
        error = "host has no detour chains (mod ABI 1.6 or newer is needed)";
        return false;
    }
    const uint32_t rvas[3] = {kPictureAssetOverrideRva, kPictureReadyRva,
                               kPictureNaturalSizeRva};
    for (const uint32_t rva : rvas) {
        if (image_size != 0u && (rva >= image_size || image_size - rva < 16u)) {
            error = "picture gate functions are outside the title image";
            return false;
        }
    }
    const uintptr_t targets[3] = {
        static_cast<uintptr_t>(image_base + kPictureAssetOverrideRva),
        static_cast<uintptr_t>(image_base + kPictureReadyRva),
        static_cast<uintptr_t>(image_base + kPictureNaturalSizeRva),
    };
    uintptr_t detours[3] = {0, 0, 0};
    {
        const auto fn = &vicord_asset_override;
        std::memcpy(&detours[0], &fn, sizeof(detours[0]));
        const auto fn_ready = &vicord_picture_ready;
        std::memcpy(&detours[1], &fn_ready, sizeof(detours[1]));
        const auto fn_size = &vicord_picture_size;
        std::memcpy(&detours[2], &fn_size, sizeof(detours[2]));
    }
    uintptr_t* const originals[3] = {&g_override_asset_original,
                                      &g_override_ready_original,
                                      &g_override_size_original};
    std::atomic<uint64_t>* const handles[3] = {&g_override_asset_handle,
                                               &g_override_ready_handle,
                                               &g_override_size_handle};
    const char* const names[3] = {"asset override", "picture ready", "natural size"};
    g_override_store_lookup.store(
        static_cast<uintptr_t>(image_base + kPictureStoreLookupRva),
        std::memory_order_release);
    uint64_t installed_handles[3] = {0, 0, 0};
    for (int i = 0; i < 3; ++i) {
        pengvin_detour_desc_t desc{};
        desc.size = sizeof(desc);
        desc.flags = 0;
        desc.target = targets[i];
        desc.expected = nullptr;
        desc.expected_len = 0;
        desc.detour = detours[i];
        desc.out_original = originals[i];
        uint64_t handle = 0;
        const uint32_t code = host->detours.install(host->detours.ctx, &desc, &handle);
        if (code != PENGVIN_HOOK_OK) {
            if (host->detours.set_enabled) {
                for (int j = 0; j < i; ++j) {
                    if (installed_handles[j] != 0u) {
                        (void)host->detours.set_enabled(host->detours.ctx,
                                                        installed_handles[j], false);
                    }
                }
            }
            g_override_asset_handle.store(0u, std::memory_order_release);
            g_override_ready_handle.store(0u, std::memory_order_release);
            g_override_size_handle.store(0u, std::memory_order_release);
            g_override_store_lookup.store(0u, std::memory_order_release);
            error = std::string(names[i]) + " detour install failed (code " +
                    std::to_string(code) + ")";
            return false;
        }
        installed_handles[i] = handle;
        handles[i]->store(handle, std::memory_order_release);
    }
    g_override_installed.store(true, std::memory_order_release);
    return true;
}

// The game's notification portrait expects a circular image (its stock icons carry an alpha
// mask); Discord avatars are square. Soft-mask the RGBA used for the game texture itself so the
// corners become transparent and the toast shows a clean antialiased circle. The mod's own image
// cache keeps the original square pixels (used by calls.start, which masks the caller photo).
std::vector<uint8_t> circular_avatar_texture(const std::vector<uint8_t>& rgba, uint16_t width,
                                             uint16_t height) {
    std::vector<uint8_t> out = rgba;
    const size_t expected = static_cast<size_t>(width) * height * 4u;
    if (width == 0 || height == 0 || out.size() < expected) return out;
    const float cx = static_cast<float>(width) * 0.5f;
    const float cy = static_cast<float>(height) * 0.5f;
    const float radius = std::min<float>(width, height) * 0.5f;
    for (uint16_t y = 0; y < height; ++y) {
        for (uint16_t x = 0; x < width; ++x) {
            const float dx = (static_cast<float>(x) + 0.5f) - cx;
            const float dy = (static_cast<float>(y) + 0.5f) - cy;
            const float d = std::sqrt(dx * dx + dy * dy);
            float cover = radius - d + 0.5f;
            if (cover >= 1.0f) continue;
            if (cover < 0.0f) cover = 0.0f;
            const size_t a = (static_cast<size_t>(y) * width + x) * 4u + 3u;
            out[a] = static_cast<uint8_t>(std::lround(static_cast<float>(out[a]) * cover));
        }
    }
    return out;
}

enum class PictureResolveResult { ok, image_missing, failed };

class PictureRegistry {
public:
    void reset() noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        clear_picture_override_table();
        entries_.clear();
        failed_.clear();
        host_ = nullptr;
        image_base_ = 0;
        image_size_ = 0;
        verified_ = false;
        disabled_ = false;
        create_texture_fn_ = nullptr;
        allocate_fn_ = 0;
        make_dictionary_fn_ = 0;
        add_texture_fn_ = 0;
        register_dictionary_fn_ = 0;
        key_exists_fn_ = 0;
        slot_holders_fn_ = 0;
        remove_slot_fn_ = 0;
        release_texture_fn_ = 0;
        lock_fn_ = 0;
        unlock_fn_ = 0;
        lock_obj_ = 0;
    }

    // Title script thread: resolves/registers the game picture for an avatar image id.
    PictureResolveResult resolve(uint32_t image_id, const pengvin_host_api_t* host,
                                 ImageStore& images, uint64_t& out_key) {
        out_key = 0;
        if (image_id == 0u) return PictureResolveResult::failed;
        std::lock_guard<std::mutex> lock(mu_);
        const auto it = entries_.find(image_id);
        if (it != entries_.end()) {
            if (it->second.key != 0u) {
                out_key = it->second.key;
                return PictureResolveResult::ok;
            }
            return PictureResolveResult::failed;
        }
        if (disabled_ || failed_.count(image_id) != 0u) return PictureResolveResult::failed;

        const auto image = images.get(image_id);
        if (!image || image->rgba.empty()) return PictureResolveResult::image_missing;
        if (!verify_locked(host)) return PictureResolveResult::failed;

        if (entries_.size() + failed_.size() >= kMaxRegisteredPictures) {
            failed_.insert(image_id);
            report_locked(host_, "the picture cache is full");
            return PictureResolveResult::failed;
        }
        std::string name;
        try {
            name = "vicord_av_" + std::to_string(image_id);
        } catch (...) {
            return PictureResolveResult::failed;
        }
        const uint64_t key = picture_key_for_name(name);
        if (key == 0u) {
            failed_.insert(image_id);
            return PictureResolveResult::failed;
        }
        Entry entry{};
        entry.image_id = image_id;
        entry.key = key;
        entry.texture_hash = joaat_hash(name);
        // The scripts' UI lock protects the picture store exchange, like VISE's
        // insert_txd_pixels.
        if (!take_hud_lock_locked(true)) {
            failed_.insert(image_id);
            return PictureResolveResult::failed;
        }
        const bool inserted = insert_locked(host_, name, key, entry.texture_hash, *image, entry);
        const bool unlocked = take_hud_lock_locked(false);
        if (!inserted || !unlocked) {
            failed_.insert(image_id);
            return PictureResolveResult::failed;
        }
        entries_[image_id] = entry;
        if (!publish_picture_override_entry(key, entry.texture_hash, image->width,
                                             image->height)) {
            entries_.erase(image_id);
            failed_.insert(image_id);
            report_locked(host, "the picture lookup table is full");
            return PictureResolveResult::failed;
        }
        out_key = key;
        try {
            char line[160];
            std::snprintf(
                line, sizeof(line),
                "native notification picture: avatar picture registered (key 0x%016llX)",
                static_cast<unsigned long long>(key));
            log_once_cstr(g_picture_registered_logged, host, PENGVIN_LOG_INFO, line);
        } catch (...) {
        }
        return PictureResolveResult::ok;
    }

    // Best-effort release of inserted pictures on shutdown.
    void release_all() noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        if (!host_ || !verified_ || !host_->memory.read || !host_->memory.write ||
            !host_->memory.call_win64)
            return;
        uint64_t vtable = 0;
        if (!rd(image_base_ + kPictureStoreRva, vtable) ||
            vtable != image_base_ + kPictureStoreVtableRva) {
            entries_.clear();
            failed_.clear();
            return;
        }
        const uint64_t lock_args[1] = {lock_obj_};
        if (!raw_call(lock_fn_, lock_args, 1)) {
            entries_.clear();
            failed_.clear();
            return;
        }
        for (auto& kv : entries_) {
            Entry& entry = kv.second;
            if (!entry.inserted || entry.texture == 0u || entry.dictionary == 0u) continue;
            uint64_t holders = 0;
            const uint64_t holder_args[2] = {image_base_ + kPictureStoreRva, entry.slot};
            if (!raw_call(slot_holders_fn_, holder_args, 2, &holders)) continue;
            if ((holders & 0xFFFFFFFFu) > 1u) continue;
            uint16_t texture_holders = 0;
            if (!rd(entry.texture + 0x46u, texture_holders) || texture_holders > 1u) continue;
            drop_dictionary_ref_locked(entry.dictionary);
            alignas(8) void* store_slot =
                reinterpret_cast<void*>(static_cast<uintptr_t>(image_base_ + kPictureStoreRva));
            const uint64_t remove_args[2] = {
                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&store_slot)), entry.slot};
            uint64_t rax = 0;
            (void)raw_call(remove_slot_fn_, remove_args, 2, &rax);
            entry.inserted = false;
        }
        (void)raw_call(unlock_fn_, lock_args, 1);
        entries_.clear();
        failed_.clear();
    }

private:
    struct Entry {
        uint32_t image_id = 0;
        uint64_t key = 0;
        uint32_t texture_hash = 0;
        uint64_t texture = 0;
        uint64_t dictionary = 0;
        uint32_t slot = 0;
        bool inserted = false;
    };

    template <typename T>
    bool rd(uint64_t addr, T& value) const noexcept {
        if (!host_ || !host_->memory.read || addr < 0x10000ull) return false;
        return host_->memory.read(static_cast<uintptr_t>(addr),
                                  reinterpret_cast<uint8_t*>(&value), sizeof(T));
    }

    template <typename T>
    bool wr(uint64_t addr, T value) const noexcept {
        if (!host_ || !host_->memory.write || addr < 0x10000ull) return false;
        return host_->memory.write(static_cast<uintptr_t>(addr),
                                   reinterpret_cast<const uint8_t*>(&value), sizeof(T));
    }

    bool raw_call(uint64_t fn, const uint64_t* args, std::size_t count,
                  uint64_t* out_rax = nullptr) noexcept {
        if (!host_ || !host_->memory.call_win64 || !fn) return false;
        uint64_t rax = 0;
        uint32_t signal = 0;
        if (!host_->memory.call_win64(static_cast<uintptr_t>(fn), args, count, &rax, &signal))
            return false;
        if (out_rax) *out_rax = rax;
        return true;
    }

    bool call_locked(uint64_t fn, const uint64_t* args, std::size_t count,
                     uint64_t* out_rax = nullptr) noexcept {
        if (raw_call(fn, args, count, out_rax)) return true;
        fail_locked("a guarded picture call faulted");
        return false;
    }

    void report_locked(const pengvin_host_api_t* host, const char* reason) noexcept {
        try {
            log_once(g_picture_warned, host, PENGVIN_LOG_WARN,
                     std::string("native notification picture unavailable: ") +
                         (reason ? reason : "picture registration failed") +
                         "; using the default picture");
        } catch (...) {
        }
    }

    void fail_locked(const char* reason) noexcept {
        disabled_ = true;
        report_locked(host_, reason);
    }

    bool take_hud_lock_locked(bool take) noexcept {
        const uint64_t fn = take ? lock_fn_ : unlock_fn_;
        if (!fn || !lock_obj_) {
            fail_locked("picture lock symbols are unavailable");
            return false;
        }
        const uint64_t args[1] = {lock_obj_};
        return call_locked(fn, args, 1);
    }

    bool verify_locked(const pengvin_host_api_t* host) {
        if (verified_) return true;
        if (disabled_) return false;
        if (!host || !host->memory.read || !host->memory.write || !host->memory.call_win64) {
            host_ = host;
            fail_locked("host memory API is missing");
            return false;
        }
        if (!host->memory_ext.run_guarded) {
            host_ = host;
            fail_locked("host has no guarded caller (memory_ext.run_guarded)");
            return false;
        }
        if (!host->title_base || !host->title_image_size) {
            host_ = host;
            fail_locked("title image is unknown");
            return false;
        }
        host_ = host;
        image_base_ = static_cast<uint64_t>(host->title_base);
        image_size_ = host->title_image_size;
        for (const auto& spec : kPictureSymbols) {
            uint8_t bytes[32] = {};
            uint8_t mask[32] = {};
            const std::size_t n = parse_pattern(spec.pattern, bytes, mask, sizeof(bytes));
            if (n == 0 || static_cast<uint64_t>(spec.rva) + n > image_size_) {
                fail_locked("game build mismatch in picture symbols");
                return false;
            }
            uint8_t actual[32] = {};
            if (!host->memory.read(static_cast<uintptr_t>(image_base_ + spec.rva), actual, n)) {
                fail_locked("cannot read the picture symbols");
                return false;
            }
            for (std::size_t i = 0; i < n; ++i) {
                if (mask[i] && actual[i] != bytes[i]) {
                    fail_locked("game build mismatch in picture symbols");
                    return false;
                }
            }
        }
        uint64_t vtable = 0;
        if (!rd(image_base_ + kPictureStoreRva, vtable)) {
            fail_locked("cannot read the picture store");
            return false;
        }
        if (vtable != image_base_ + kPictureStoreVtableRva) {
            fail_locked("picture store vtable mismatch");
            return false;
        }
        uint64_t create_addr = image_base_ + kPictureCreateTextureRva;
        static_assert(sizeof(create_texture_fn_) == sizeof(create_addr), "function pointer size");
        std::memcpy(&create_texture_fn_, &create_addr, sizeof(create_texture_fn_));
        allocate_fn_ = image_base_ + kHudAllocateRva;
        make_dictionary_fn_ = image_base_ + kPictureMakeDictionaryRva;
        add_texture_fn_ = image_base_ + kPictureAddTextureRva;
        register_dictionary_fn_ = image_base_ + kPictureRegisterDictionaryRva;
        key_exists_fn_ = image_base_ + kPictureKeyExistsRva;
        slot_holders_fn_ = image_base_ + kPictureSlotHoldersRva;
        remove_slot_fn_ = image_base_ + kPictureRemoveSlotRva;
        release_texture_fn_ = image_base_ + kPictureReleaseTextureRva;
        lock_fn_ = image_base_ + kHudLockRva;
        unlock_fn_ = image_base_ + kHudUnlockRva;
        lock_obj_ = image_base_ + kHudLockObjectRva;
        std::string override_error;
        if (!install_override_hooks(host, image_base_, image_size_, override_error)) {
            disabled_ = true;
            try {
                log_once(g_override_warned, host, PENGVIN_LOG_WARN,
                         "native notification picture: picture override hooks unavailable: " +
                             override_error);
            } catch (...) {
            }
            return false;
        }
        verified_ = true;
        return true;
    }

    void release_texture_locked(uint64_t texture) noexcept {
        if (texture == 0u) return;
        const uint64_t args[1] = {texture};
        (void)raw_call(release_texture_fn_, args, 1);
    }

    void drop_dictionary_ref_locked(uint64_t dictionary) noexcept {
        if (!dictionary) return;
        uint32_t count = 0;
        if (!rd(dictionary + 0x18u, count) || count == 0u) return;
        if (count > 1u) {
            (void)wr(dictionary + 0x18u, count - 1u);
            return;
        }
        uint64_t vtable = 0, dtor = 0;
        if (!rd(dictionary, vtable) || !vtable || !rd(vtable, dtor) || !dtor) return;
        const uint64_t args[2] = {dictionary, 1u};
        uint64_t rax = 0;
        (void)raw_call(dtor, args, 2, &rax);
    }

    bool insert_locked(const pengvin_host_api_t* host, const std::string& name, uint64_t key,
                       uint32_t texture_hash, const ImageData& image, Entry& entry) {
        (void)name;
        uint64_t vtable = 0;
        if (!rd(image_base_ + kPictureStoreRva, vtable) ||
            vtable != image_base_ + kPictureStoreVtableRva) {
            fail_locked("picture store vtable mismatch");
            return false;
        }
        uint64_t rax = 0;
        const uint64_t exists_args[2] = {image_base_ + kPictureStoreRva, key};
        if (!call_locked(key_exists_fn_, exists_args, 2, &rax)) return false;
        if ((rax & 0xFFu) != 0u) {
            entry.key = key;
            entry.inserted = false;
            return true;
        }

        TextureDescBytes desc{};
        desc.width = image.width;
        desc.height = image.height;
        const std::vector<uint8_t> texture_rgba =
            circular_avatar_texture(image.rgba, image.width, image.height);
        TextureSourceBytes source{};
        source.pixels = texture_rgba.data();
        source.size = static_cast<uint64_t>(texture_rgba.size());
        std::array<uint8_t, 0x30> extra{};

        CreateTextureCall tex{};
        tex.fn = create_texture_fn_;
        tex.a0 = 0u;
        tex.a1 = &desc;
        tex.a2 = 0u;
        tex.a3 = 2u;
        tex.a4 = &source;
        tex.a5 = 8u;
        tex.a6 = 0u;
        tex.a7 = extra.data();
        tex.a8 = 0u;
        tex.a9 = nullptr;
        uint32_t signal = 0;
        uintptr_t fault_addr = 0;
        if (!host->memory_ext.run_guarded(host->memory_ext.ctx, &create_texture_guarded_thunk,
                                          reinterpret_cast<uintptr_t>(&tex), &signal,
                                          &fault_addr)) {
            fail_locked("the game faulted while making a picture texture");
            return false;
        }
        if (!tex.result) {
            report_locked(host, "the game made no texture");
            return false;
        }
        const uint64_t texture = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tex.result));

        const uint64_t alloc_args[1] = {0x40u};
        uint64_t dictionary = 0;
        if (!call_locked(allocate_fn_, alloc_args, 1, &dictionary)) {
            release_texture_locked(texture);
            return false;
        }
        if (!dictionary) {
            report_locked(host, "the game had no memory for a picture dictionary");
            release_texture_locked(texture);
            return false;
        }
        const uint64_t md_args[1] = {dictionary};
        if (!call_locked(make_dictionary_fn_, md_args, 1)) {
            release_texture_locked(texture);
            return false;
        }
        const uint64_t add_args[3] = {dictionary, texture_hash, texture};
        rax = 0;
        if (!call_locked(add_texture_fn_, add_args, 3, &rax) || (rax & 0xFFu) == 0u) {
            drop_dictionary_ref_locked(dictionary);
            release_texture_locked(texture);
            report_locked(host, "the game refused the picture texture");
            return false;
        }

        alignas(8) void* store_slot =
            reinterpret_cast<void*>(static_cast<uintptr_t>(image_base_ + kPictureStoreRva));
        alignas(8) uint32_t slot = 0x3FFFFFu;
        const uint64_t register_args[4] = {
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&store_slot)),
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&slot)), key, dictionary};
        if (!call_locked(register_dictionary_fn_, register_args, 4)) {
            drop_dictionary_ref_locked(dictionary);
            return false;
        }
        if (slot == 0x3FFFFFu) {
            drop_dictionary_ref_locked(dictionary);
            report_locked(host, "the picture store had no place for the picture");
            return false;
        }
        entry.texture = texture;
        entry.dictionary = dictionary;
        entry.slot = slot;
        entry.inserted = true;
        return true;
    }

    std::mutex mu_;
    const pengvin_host_api_t* host_ = nullptr;
    uint64_t image_base_ = 0;
    uint32_t image_size_ = 0;
    bool verified_ = false;
    bool disabled_ = false;
    std::unordered_map<uint32_t, Entry> entries_;
    std::unordered_set<uint32_t> failed_;
    CreateTextureFn create_texture_fn_ = nullptr;
    uint64_t allocate_fn_ = 0;
    uint64_t make_dictionary_fn_ = 0;
    uint64_t add_texture_fn_ = 0;
    uint64_t register_dictionary_fn_ = 0;
    uint64_t key_exists_fn_ = 0;
    uint64_t slot_holders_fn_ = 0;
    uint64_t remove_slot_fn_ = 0;
    uint64_t release_texture_fn_ = 0;
    uint64_t lock_fn_ = 0;
    uint64_t unlock_fn_ = 0;
    uint64_t lock_obj_ = 0;
};

// --- Native contextual prompt (VISE prompt_create_impl port) ----------------

constexpr uint64_t kPromptRegisterBegin = 0xA5AE6BE6FB06821Bull;
constexpr uint64_t kPromptSetType = 0x6406DC4E0B5A3BAFull;
constexpr uint64_t kPromptSetControlAction = 0x6B5F7DA74ACAD48Bull;
constexpr uint64_t kPromptSetStandardMode = 0x66888BE43399A986ull;
constexpr uint64_t kPromptSetAttribute = 0x1D1E7FC0A9F1892Aull;
constexpr uint64_t kPromptEndRegistration = 0x5DD527460855D969ull;
constexpr uint64_t kPromptDelete = 0xB2EC30A6FF121772ull;
constexpr uint64_t kPromptControlActionPhone = 0x4CF871D0ull;  // INPUT_PHONE

bool natives_usable(const pengvin_host_api_t* host) noexcept {
    return host && host->natives.invoke && host->natives.on_script_thread &&
           host->natives.on_script_thread();
}

bool prompt_call(const pengvin_host_api_t* host, uint64_t hash, const uint64_t* args,
                 std::size_t argc) noexcept {
    if (!host || !host->natives.invoke) return false;
    uint64_t results[4] = {};
    return host->natives.invoke(hash, args, argc, results, 4u);
}

void prompt_unavailable(const pengvin_host_api_t* host, const char* reason) noexcept {
    g_prompt_disabled.store(true, std::memory_order_release);
    try {
        log_once(g_prompt_warned, host, PENGVIN_LOG_WARN,
                 std::string("native contextual Up prompt unavailable: ") +
                     (reason ? reason : "native call failed") +
                     "; Up key handling still works without it");
    } catch (...) {
    }
}

bool create_contextual_prompt(const pengvin_host_api_t* host) {
    if (!natives_usable(host)) {
        prompt_unavailable(host, "game natives are unavailable or not on the script thread");
        return false;
    }
    uint64_t results[4] = {};
    if (!host->natives.invoke(kPromptRegisterBegin, nullptr, 0u, results, 4u)) {
        prompt_unavailable(host, "prompt register begin failed");
        return false;
    }
    const uint32_t handle = static_cast<uint32_t>(results[0] & 0xFFFFFFFFull);
    if (handle == 0u) {
        prompt_unavailable(host, "prompt register begin returned no handle");
        return false;
    }
    const uint64_t h = static_cast<uint64_t>(handle);
    auto fail = [&](const char* why) -> bool {
        const uint64_t del_args[1] = {h};
        (void)prompt_call(host, kPromptDelete, del_args, 1u);
        prompt_unavailable(host, why);
        return false;
    };
    const uint64_t type7[2] = {h, 7u};
    if (!prompt_call(host, kPromptSetType, type7, 2u)) return fail("prompt set type 7 failed");
    const uint64_t type17[2] = {h, 17u};
    if (!prompt_call(host, kPromptSetType, type17, 2u)) return fail("prompt set type 17 failed");
    const uint64_t action[2] = {h, kPromptControlActionPhone};
    if (!prompt_call(host, kPromptSetControlAction, action, 2u))
        return fail("prompt set control action failed");
    const uint64_t mode[2] = {h, 0u};
    if (!prompt_call(host, kPromptSetStandardMode, mode, 2u))
        return fail("prompt set standard mode failed");
    const uint64_t attr[3] = {h, 68u, 1u};
    if (!prompt_call(host, kPromptSetAttribute, attr, 3u))
        return fail("prompt set attribute failed");
    const uint64_t end[1] = {h};
    if (!prompt_call(host, kPromptEndRegistration, end, 1u))
        return fail("prompt end registration failed");
    g_prompt_handle.store(handle, std::memory_order_release);
    g_prompt_created.store(true, std::memory_order_release);
    return true;
}

void delete_contextual_prompt(const pengvin_host_api_t* host) noexcept {
    const bool created = g_prompt_created.exchange(false, std::memory_order_acq_rel);
    const uint32_t handle = g_prompt_handle.exchange(0u, std::memory_order_acq_rel);
    if (!created || handle == 0u) return;
    if (!natives_usable(host)) return;
    const uint64_t args[1] = {static_cast<uint64_t>(handle)};
    if (!prompt_call(host, kPromptDelete, args, 1u)) {
        g_prompt_disabled.store(true, std::memory_order_release);
        if (!g_prompt_warned.exchange(true, std::memory_order_acq_rel)) {
            log_line(host, PENGVIN_LOG_WARN,
                     "native contextual Up prompt delete failed; continuing without prompt");
        }
    }
}

void update_contextual_prompt(const pengvin_host_api_t* host, bool phone_up,
                              bool message_visible) noexcept {
    const bool wanted = message_visible && !phone_up;
    try {
        if (wanted) {
            if (!g_prompt_created.load(std::memory_order_acquire) &&
                !g_prompt_disabled.load(std::memory_order_acquire)) {
                (void)create_contextual_prompt(host);
            }
        } else if (g_prompt_created.load(std::memory_order_acquire)) {
            delete_contextual_prompt(host);
        }
    } catch (...) {
        prompt_unavailable(host, "prompt update threw");
    }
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
        const uint64_t picture_key = g_append_picture_key.load(std::memory_order_acquire);
        if (!build(index, uid, kind, header_hash, body_hash, picture_key)) {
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

    void suppress_call_ended_rows(const uint32_t* hashes, std::size_t count) override {
        if (!verified_ || faulted_ || !hashes || count == 0u) return;
        auto is_target = [&](uint32_t hash) noexcept {
            if (hash == 0u) return false;
            for (std::size_t k = 0; k < count; ++k) {
                if (hashes[k] == hash) return true;
            }
            return false;
        };
        bool removed = false;
        uint32_t i = 0;
        while (i < rows_.count) {
            const uint64_t row = message(i);
            uint32_t uid = 0u, header = 0u, body = 0u;
            if (!row || !r(row + 8u, uid)) {
                ++i;
                continue;
            }
            // Never touch Vicord's own notification rows.
            if (uid >= kUidFirst && uid < kUidFirst + 0x100u) {
                ++i;
                continue;
            }
            bool match = r(row + 0x14u, header) && is_target(header);
            if (!match) match = condensed_body_text_hash(row, body) && is_target(body);
            if (!match) {
                ++i;
                continue;
            }
            const uint32_t before = rows_.count;
            remove_row(rows_, i);
            if (rows_.count == before) {
                ++i;
                continue;
            }
            removed = true;
        }
        if (removed) {
            (void)w<uint8_t>(provider_ + kProviderHasNotificationsOff,
                             static_cast<uint8_t>(rows_.count != 0 ? 1 : 0));
            (void)notify_field(provider_ + kProviderHasNotificationsOff);
        }
    }

    bool title_call_banner_present() override {
        if (!verified_ || faulted_) return false;
        for (uint32_t i = 0; i < rows_.count; ++i) {
            const uint64_t row = message(i);
            uint32_t uid = 0u, header = 0u;
            if (!row || !r(row + 8u, uid) || !r(row + 0x14u, header)) continue;
            // Never treat Vicord's own call notifications as the title's call banner.
            if (uid >= kUidFirst && uid < kUidFirst + 0x100u) continue;
            if (header >= kPengvinLabelFirst && header <= kPengvinLabelLast) return true;
        }
        return false;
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

    // Text hash of a CondensedMessage's body item (dynamicContentList -> wrapper -> BodyText).
    bool condensed_body_text_hash(uint64_t row, uint32_t& out) const noexcept {
        uint64_t child = 0u, storage = 0u, wrap = 0u, body = 0u;
        uint32_t count = 0u, word = 0u;
        if (!r(row + 0x28u, child) || !child ||
            !r(child + kListCountOff, count) || count == 0u ||
            !r(child + kListStorageOff, storage) || !storage ||
            !r(storage + kArrayElementsOff, wrap) || !wrap ||
            !r(wrap + kWrapperWordOff, word) ||
            (word != 0u && word != kBodyTextKind) ||
            !r(wrap + kWrapperItemOff, body) || !body)
            return false;
        return r(body + 0x14u, out);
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
               uint32_t body_hash, uint64_t picture_key) {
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
               w<uint64_t>(row + 0x38u, picture_key ? picture_key : kDefaultPictureKey) &&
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

// --- Runtime queue (items carry channel + avatar for activation/pictures) ----

struct RuntimeItem {
    uint32_t uid = 0;
    uint32_t header_hash = 0;
    uint32_t body_hash = 0;
    uint32_t avatar_image_id = 0;
    uint64_t expires_ms = 0;
    uint64_t duration_ms = 0;
    uint64_t grace_deadline_ms = 0;
    uint64_t picture_key = 0;
    uint8_t kind = 0;
    bool published = false;
    bool picture_resolved = false;
    std::string channel;
};

struct PendingRemoval {
    uint32_t uid = 0;
    uint32_t header_hash = 0;
};

class Runtime {
public:
    using ClockFn = uint64_t (*)();
    static constexpr std::size_t kMaxItems = kMaxNotifications;
    static constexpr std::size_t kMaxRemovals = 64;

    void configure(FeedBackend* backend, ClockFn clock, uint32_t uid_first = kUidFirst) {
        std::lock_guard<std::mutex> lock(mu_);
        backend_ = backend;
        clock_ = clock;
        next_uid_ = uid_first ? uid_first : kUidFirst;
        for (auto& item : items_) item = RuntimeItem{};
        removal_count_ = 0;
        available_ = false;
        stopped_ = false;
    }

    void set_clock(ClockFn fn) noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        clock_ = fn;
    }

    void set_available(bool value) noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        available_ = value;
    }

    bool available() const noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        return available_;
    }

    bool stopped() const noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        return stopped_;
    }

    bool has_work() const noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        if (removal_count_ != 0) return true;
        for (const auto& item : items_) {
            if (item.uid != 0) return true;
        }
        return false;
    }

    bool has_message() const noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& item : items_) {
            if (item.uid != 0 && item.kind == kKindSms && !item.channel.empty()) return true;
        }
        return false;
    }

    bool has_visible_message() const noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        const uint64_t now = now_ms();
        for (const auto& item : items_) {
            if (item.uid != 0 && item.kind == kKindSms && !item.channel.empty() &&
                item.published && now < item.expires_ms)
                return true;
        }
        return false;
    }

    bool take_message(std::string& channel_out) {
        try {
            std::lock_guard<std::mutex> lock(mu_);
            if (stopped_) return false;
            int best = -1;
            uint32_t best_uid = 0;
            for (std::size_t i = 0; i < kMaxItems; ++i) {
                const auto& item = items_[i];
                if (item.uid == 0 || item.kind != kKindSms || item.channel.empty()) continue;
                if (best < 0 || item.uid > best_uid) {
                    best = static_cast<int>(i);
                    best_uid = item.uid;
                }
            }
            if (best < 0) return false;
            channel_out = items_[best].channel;
            if (items_[best].published) {
                if (removal_count_ >= kMaxRemovals) {
                    for (std::size_t i = 1; i < removal_count_; ++i)
                        removals_[i - 1] = removals_[i];
                    --removal_count_;
                }
                removals_[removal_count_++] = {items_[best].uid, items_[best].header_hash};
            }
            items_[best] = RuntimeItem{};
            return true;
        } catch (...) {
            return false;
        }
    }

    bool enqueue(int kind, uint32_t header_hash, uint32_t body_hash, uint32_t duration_ms,
                 const std::string& channel, uint32_t avatar_image_id) {
        if (kind != kKindSms && kind != kKindCall) return false;
        if (header_hash == 0u || body_hash == 0u) return false;
        if (duration_ms == 0u) duration_ms = 4000u;
        if (duration_ms < 1000u) duration_ms = 1000u;
        if (duration_ms > 30000u) duration_ms = 30000u;
        try {
            std::lock_guard<std::mutex> lock(mu_);
            if (stopped_ || !available_ || !backend_) return false;
            const uint64_t now = now_ms();
            const uint64_t expires = now + static_cast<uint64_t>(duration_ms);
            std::string channel_copy =
                channel.size() > 128u ? channel.substr(0, 128u) : channel;
            for (auto& item : items_) {
                if (item.uid == 0) continue;
                if (item.kind == static_cast<uint8_t>(kind) &&
                    item.header_hash == header_hash && item.body_hash == body_hash &&
                    item.channel == channel_copy && item.avatar_image_id == avatar_image_id) {
                    if (static_cast<uint64_t>(duration_ms) > item.duration_ms)
                        item.duration_ms = duration_ms;
                    if (expires > item.expires_ms) item.expires_ms = expires;
                    return true;
                }
            }
            for (auto& item : items_) {
                if (item.uid != 0) continue;
                item = RuntimeItem{};
                item.uid = next_uid_++;
                if (next_uid_ == 0u) next_uid_ = kUidFirst;
                item.header_hash = header_hash;
                item.body_hash = body_hash;
                item.duration_ms = duration_ms;
                item.expires_ms = expires;
                item.grace_deadline_ms = now + kAvatarGraceMs;
                item.kind = static_cast<uint8_t>(kind);
                item.channel = std::move(channel_copy);
                item.avatar_image_id = avatar_image_id;
                item.picture_resolved = (avatar_image_id == 0u);
                return true;
            }
            return false;
        } catch (...) {
            return false;
        }
    }

    void prepare_pictures(const pengvin_host_api_t* host, PictureRegistry& pictures,
                          ImageStore& images) {
        std::lock_guard<std::mutex> lock(mu_);
        if (stopped_) return;
        const uint64_t now = now_ms();
        for (auto& item : items_) {
            if (item.uid == 0 || item.avatar_image_id == 0 || item.picture_resolved) continue;
            uint64_t key = 0;
            const PictureResolveResult result =
                pictures.resolve(item.avatar_image_id, host, images, key);
            if (result == PictureResolveResult::ok) {
                item.picture_key = key;
                item.picture_resolved = true;
                item.expires_ms = now + item.duration_ms;
            } else if (result == PictureResolveResult::failed) {
                // Registry/vtable/creation failure already logged once via g_picture_warned.
                item.picture_key = 0;  // build() falls back to the stock picture key
                item.picture_resolved = true;
                item.expires_ms = now + item.duration_ms;
            } else if (now >= item.grace_deadline_ms) {
                // The image never arrived within the grace window: publish with the default.
                item.picture_key = 0;
                item.picture_resolved = true;
                item.expires_ms = now + item.duration_ms;
                log_once_cstr(g_avatar_timeout_warned, host, PENGVIN_LOG_WARN,
                              "native notification picture: avatar picture not available after "
                              "wait; using default picture");
            }
            // else: image not stored yet -> stay pending and retry on the next tick.
        }
    }

    void tick() {
        std::lock_guard<std::mutex> lock(mu_);
        if (stopped_ || !backend_) return;
        backend_->begin_tick();
        const uint64_t now = now_ms();

        if (backend_->faulted()) {
            removal_count_ = 0;
        } else {
            for (std::size_t i = 0; i < removal_count_;) {
                const PendingRemoval removal = removals_[i];
                bool drop = false;
                if (backend_->refresh()) {
                    if (backend_->remove(removal.uid, removal.header_hash)) {
                        drop = true;
                    } else if (!backend_->faulted() &&
                               !backend_->provider_bound_any_thread()) {
                        drop = true;
                    }
                } else if (!backend_->faulted() && !backend_->provider_bound_any_thread()) {
                    drop = true;
                }
                if (backend_->faulted()) {
                    removal_count_ = 0;
                    break;
                }
                if (drop) {
                    drop_removal_locked(i);
                    continue;
                }
                ++i;
            }
        }

        g_append_picture_key.store(0u, std::memory_order_release);
        for (auto& item : items_) {
            if (item.uid == 0) continue;
            // A pending item waiting for its avatar image must not expire yet and must not
            // publish with the stock icon while the grace window is open.
            if (!item.published && item.avatar_image_id != 0u && !item.picture_resolved)
                continue;
            const bool retiring = now >= item.expires_ms;
            if (retiring && !item.published) {
                backend_->on_unpublished_expiry();
                item = RuntimeItem{};
                continue;
            }
            if ((retiring || !item.published) && backend_->refresh()) {
                if (retiring) {
                    if (backend_->remove(item.uid, item.header_hash)) item = RuntimeItem{};
                } else if (!item.published) {
                    g_append_picture_key.store(item.picture_key, std::memory_order_release);
                    if (backend_->append(item.uid, item.kind, item.header_hash, item.body_hash)) {
                        item.published = true;
                        item.expires_ms = now + item.duration_ms;
                    } else {
                        item = RuntimeItem{};
                    }
                    g_append_picture_key.store(0u, std::memory_order_release);
                }
            }
            if (retiring && item.uid != 0) {
                if (!backend_->provider_bound_any_thread()) item = RuntimeItem{};
            }
        }
        g_append_picture_key.store(0u, std::memory_order_release);
        // AC26 handsfree: while the title's misleading ended-call text is suppressed, sweep any
        // matching title-ended notification row out of the HUD feed (Vicord rows are skipped).
        if (g_call_ended_suppress.load(std::memory_order_acquire)) {
            uint32_t hashes[kMaxCallEndedHashes] = {};
            const std::size_t count = call_ended_hashes_snapshot(hashes, kMaxCallEndedHashes);
            if (count > 0u && backend_->refresh()) {
                backend_->suppress_call_ended_rows(hashes, count);
            }
        }
        if (g_watch_title_banner.load(std::memory_order_acquire)) {
            const bool present =
                backend_->refresh() && backend_->title_call_banner_present();
            g_title_banner_present.store(present, std::memory_order_release);
        }
    }

    void shutdown() {
        std::lock_guard<std::mutex> lock(mu_);
        if (stopped_) {
            for (auto& item : items_) item = RuntimeItem{};
            removal_count_ = 0;
            available_ = false;
            return;
        }
        stopped_ = true;
        available_ = false;
        if (backend_) {
            backend_->begin_tick();
            for (std::size_t i = 0; i < removal_count_;) {
                const PendingRemoval removal = removals_[i];
                bool drop = false;
                if (backend_->refresh()) {
                    if (backend_->remove(removal.uid, removal.header_hash)) drop = true;
                    else if (!backend_->provider_bound_any_thread()) drop = true;
                } else if (!backend_->provider_bound_any_thread()) {
                    drop = true;
                }
                if (drop) {
                    drop_removal_locked(i);
                    continue;
                }
                ++i;
            }
            if (backend_->faulted()) removal_count_ = 0;
            for (auto& item : items_) {
                if (item.uid == 0) continue;
                if (!item.published) {
                    item = RuntimeItem{};
                    continue;
                }
                if (backend_->refresh()) {
                    if (backend_->remove(item.uid, item.header_hash)) {
                        item = RuntimeItem{};
                        continue;
                    }
                }
                if (item.uid != 0 && !backend_->provider_bound_any_thread())
                    item = RuntimeItem{};
            }
        }
        for (auto& item : items_) item = RuntimeItem{};
        removal_count_ = 0;
        g_append_picture_key.store(0u, std::memory_order_release);
    }

private:
    uint64_t now_ms() const noexcept {
        if (clock_) return clock_();
        return steady_now_ms();
    }

    void drop_removal_locked(std::size_t index) noexcept {
        removals_[index] = removals_[removal_count_ - 1u];
        --removal_count_;
    }

    mutable std::mutex mu_;
    FeedBackend* backend_ = nullptr;
    ClockFn clock_ = nullptr;
    std::array<RuntimeItem, kMaxItems> items_{};
    std::array<PendingRemoval, kMaxRemovals> removals_{};
    std::size_t removal_count_ = 0;
    uint32_t next_uid_ = kUidFirst;
    bool available_ = false;
    bool stopped_ = false;
};

Runtime g_runtime;
GameFeedBackend g_backend;
ImageStore g_images;
PictureRegistry g_pictures;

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

bool call_ended_suppression_active() noexcept {
    return g_call_ended_suppress.load(std::memory_order_acquire);
}

bool call_ended_capture_active() noexcept {
    if (!call_ended_suppression_active()) return false;
    const uint64_t until = g_call_ended_capture_until_ms.load(std::memory_order_acquire);
    return until != 0u && steady_now_ms() <= until;
}

bool call_ended_hash_known(uint32_t hash) noexcept {
    if (hash == 0u) return false;
    for (const auto& slot : g_call_ended_hashes) {
        if (slot.load(std::memory_order_acquire) == hash) return true;
    }
    return false;
}

void remember_call_ended_hash(uint32_t hash) noexcept {
    if (hash == 0u) return;
    for (const auto& slot : g_call_ended_hashes) {
        if (slot.load(std::memory_order_acquire) == hash) return;
    }
    for (auto& slot : g_call_ended_hashes) {
        uint32_t expected = 0u;
        if (slot.compare_exchange_strong(expected, hash, std::memory_order_acq_rel,
                                         std::memory_order_acquire)) {
            return;
        }
    }
}

std::size_t call_ended_hashes_snapshot(uint32_t* out, std::size_t cap) noexcept {
    if (!out || cap == 0u) return 0u;
    std::size_t n = 0u;
    for (const auto& slot : g_call_ended_hashes) {
        const uint32_t hash = slot.load(std::memory_order_acquire);
        if (hash == 0u) continue;
        if (n >= cap) break;
        out[n++] = hash;
    }
    return n;
}

const char* call_ended_replacement() noexcept {
    return kHandsfreeContinueText;
}

void set_clock_for_tests(Engine::ClockFn fn) noexcept {
    g_runtime.set_clock(fn);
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
    // AC26 handsfree: while the title's misleading ended-call text is suppressed, sweep any
    // matching title-ended notification row out of the HUD feed (Vicord rows are skipped).
    if (call_ended_suppression_active()) {
        uint32_t hashes[kMaxCallEndedHashes] = {};
        const std::size_t count = call_ended_hashes_snapshot(hashes, kMaxCallEndedHashes);
        if (count > 0u && backend_->refresh()) {
            backend_->suppress_call_ended_rows(hashes, count);
        }
    }
    if (g_watch_title_banner.load(std::memory_order_acquire)) {
        const bool present = backend_->refresh() && backend_->title_call_banner_present();
        g_title_banner_present.store(present, std::memory_order_release);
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

namespace testing {
void publish_picture_for_tests(uint64_t key, uint32_t texture_hash, uint32_t width,
                               uint32_t height) noexcept {
    (void)publish_picture_override_entry(key, texture_hash, width, height);
}
}  // namespace testing

}  // namespace game_notify

// ---------------------------------------------------------------------------
// Global mod API
// ---------------------------------------------------------------------------

bool call_ended_text_matches(const char* text) noexcept {
    if (!text) return false;
    char norm[96];
    std::size_t n = 0u;
    for (std::size_t i = 0; text[i] != '\0' && i < 128u && n + 1u < sizeof(norm); ++i) {
        unsigned char c = static_cast<unsigned char>(text[i]);
        if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
        if (c >= 'a' && c <= 'z') norm[n++] = static_cast<char>(c);
    }
    norm[n] = '\0';
    if (n == 0u) return false;
    if (n == 5u && std::memcmp(norm, "ended", 5u) == 0) return true;
    return std::strstr(norm, "callended") != nullptr;
}

bool call_ended_hash_known_for_tests(uint32_t hash) noexcept {
    return game_notify::call_ended_hash_known(hash);
}

void reset_call_ended_for_tests() noexcept {
    using namespace game_notify;
    g_call_ended_suppress.store(false, std::memory_order_release);
    g_call_ended_capture_until_ms.store(0u, std::memory_order_release);
    for (auto& slot : g_call_ended_hashes) slot.store(0u, std::memory_order_release);
}

extern "C" VICORD_MS_ABI const uint8_t* vicord_ctext_get(void* ctx, uint32_t hash,
                                                         uint32_t flag) noexcept {
    using namespace game_notify;
    if (const char* text = lookup_text(hash)) {
        return reinterpret_cast<const uint8_t*>(text);
    }
    const bool suppress = call_ended_suppression_active();
    if (suppress && call_ended_hash_known(hash)) {
        return reinterpret_cast<const uint8_t*>(kHandsfreeContinueText);
    }
    const uintptr_t original = __atomic_load_n(&g_ctext_original, __ATOMIC_ACQUIRE);
    if (!original) return nullptr;
    using OriginalFn = const uint8_t*(VICORD_MS_ABI*)(void*, uint32_t, uint32_t);
    OriginalFn fn = nullptr;
    static_assert(sizeof(fn) == sizeof(original), "function pointer size");
    std::memcpy(&fn, &original, sizeof(fn));
    const uint8_t* result = fn(ctx, hash, flag);
    if (result && suppress && call_ended_capture_active() &&
        call_ended_text_matches(reinterpret_cast<const char*>(result))) {
        remember_call_ended_hash(hash);
        return reinterpret_cast<const uint8_t*>(kHandsfreeContinueText);
    }
    return result;
}

bool game_notify_init(const pengvin_host_api_t* host) {
    using namespace game_notify;

    // Remove a prompt / detour links left over from a previous init in this process.
    const pengvin_host_api_t* const old_host = g_host.load(std::memory_order_acquire);
    try {
        delete_contextual_prompt(old_host);
    } catch (...) {
    }
    try {
        disable_ctext_detour_best_effort();
    } catch (...) {
    }
    try {
        disable_override_hooks(old_host);
    } catch (...) {
    }
    g_tick_needed.store(0u, std::memory_order_release);
    g_detour_warned.store(false, std::memory_order_release);
    g_verify_warned.store(false, std::memory_order_release);
    g_fault_warned.store(false, std::memory_order_release);
    g_pool_warned.store(false, std::memory_order_release);
    g_picture_warned.store(false, std::memory_order_release);
    g_avatar_image_logged.store(false, std::memory_order_release);
    g_picture_registered_logged.store(false, std::memory_order_release);
    g_avatar_timeout_warned.store(false, std::memory_order_release);
    g_override_warned.store(false, std::memory_order_release);
    g_prompt_warned.store(false, std::memory_order_release);
    g_prompt_disabled.store(false, std::memory_order_release);
    g_prompt_created.store(false, std::memory_order_release);
    g_prompt_handle.store(0u, std::memory_order_release);
    g_append_picture_key.store(0u, std::memory_order_release);
    g_call_ended_suppress.store(false, std::memory_order_release);
    g_call_ended_capture_until_ms.store(0u, std::memory_order_release);
    for (auto& slot : g_call_ended_hashes) slot.store(0u, std::memory_order_release);
    g_watch_title_banner.store(false, std::memory_order_release);
    g_title_banner_present.store(false, std::memory_order_release);
    g_host.store(nullptr, std::memory_order_release);
    g_backend.reset();
    g_pictures.reset();
    g_images.clear();
    g_runtime.configure(&g_backend, &steady_now_ms, kUidFirst);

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

bool game_notify_available() { return game_notify::g_runtime.available(); }

bool game_notify_push(int kind, const std::string& header, const std::string& body,
                      uint32_t duration_ms, const std::string& channel_id,
                      uint32_t avatar_image_id) {
    using namespace game_notify;
    if (kind != kKindSms && kind != kKindCall) return false;
    if (!g_runtime.available()) return false;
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
    const bool queued =
        g_runtime.enqueue(kind, header_hash, body_hash, duration_ms, channel_id, avatar_image_id);
    if (queued) g_tick_needed.store(1u, std::memory_order_release);
    return queued;
}

void game_notify_set_image(uint32_t image_id, uint16_t width, uint16_t height,
                           const std::vector<uint8_t>& rgba) {
    using namespace game_notify;
    bool stored = false;
    try {
        stored = g_images.set(image_id, width, height, rgba);
    } catch (...) {
        stored = false;
    }
    if (!stored) return;
    // Wake the next tick so a notification waiting for this image publishes promptly.
    g_tick_needed.store(1u, std::memory_order_release);
    const pengvin_host_api_t* const host = g_host.load(std::memory_order_acquire);
    if (!host) return;
    char line[96];
    std::snprintf(line, sizeof(line), "native notification picture: avatar image stored %ux%u",
                  static_cast<unsigned>(width), static_cast<unsigned>(height));
    log_once_cstr(g_avatar_image_logged, host, PENGVIN_LOG_INFO, line);
}

bool game_notify_has_message() { return game_notify::g_runtime.has_message(); }

void game_notify_set_call_ended_suppression(bool active) {
    using namespace game_notify;
    if (active) {
        if (!g_call_ended_suppress.exchange(true, std::memory_order_acq_rel)) {
            g_call_ended_capture_until_ms.store(steady_now_ms() + kCallEndedCaptureWindowMs,
                                                std::memory_order_release);
        }
        g_tick_needed.store(1u, std::memory_order_release);
    } else {
        if (g_call_ended_suppress.exchange(false, std::memory_order_acq_rel)) {
            g_call_ended_capture_until_ms.store(0u, std::memory_order_release);
            g_tick_needed.store(1u, std::memory_order_release);
        }
    }
}

bool game_notify_call_ended_suppression_active() {
    return game_notify::call_ended_suppression_active();
}

void game_notify_watch_title_call_banner(bool watch) {
    using namespace game_notify;
    if (g_watch_title_banner.exchange(watch, std::memory_order_acq_rel) != watch) {
        if (!watch) g_title_banner_present.store(false, std::memory_order_release);
        g_tick_needed.store(1u, std::memory_order_release);
    }
}

bool game_notify_title_call_banner_present() {
    return game_notify::g_title_banner_present.load(std::memory_order_acquire);
}

bool game_notify_take_message(std::string& channel_out) {
    if (!game_notify::g_runtime.take_message(channel_out)) return false;
    game_notify::g_tick_needed.store(1u, std::memory_order_release);
    return true;
}

void game_notify_tick(bool phone_up) {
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
                g_runtime.set_available(false);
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
                g_runtime.set_available(false);
                log_once(g_detour_warned, host, PENGVIN_LOG_WARN,
                         "native game notifications unavailable: " + error +
                             "; falling back to overlay toasts");
                g_tick_needed.store(0u, std::memory_order_release);
                return;
            }
            g_runtime.set_available(!g_runtime.stopped());
        }
        // Register avatars for pending items before the engine publishes them.
        g_runtime.prepare_pictures(host, g_pictures, g_images);
        g_runtime.tick();
        if (g_backend.faulted()) {
            g_runtime.set_available(false);
            if (!g_fault_warned.exchange(true, std::memory_order_acq_rel)) {
                log_line(host, PENGVIN_LOG_WARN,
                         std::string("native game notifications disabled: ") +
                             g_backend.fault_reason() + "; falling back to overlay toasts");
            }
        }
        const bool message_visible = g_runtime.has_visible_message();
        update_contextual_prompt(host, phone_up, message_visible);
        const uint32_t need =
            (g_runtime.has_work() || call_ended_suppression_active() ||
             g_watch_title_banner.load(std::memory_order_acquire))
                ? 1u
                : 0u;
        g_tick_needed.store(need, std::memory_order_release);
        // Close the race with a concurrent push that set the flag while we were storing 0:
        // any push whose flag store could be overwritten here already enqueued its item.
        if (need == 0u && g_runtime.has_work())
            g_tick_needed.store(1u, std::memory_order_release);
    } catch (...) {
        g_runtime.set_available(false);
        g_tick_needed.store(0u, std::memory_order_release);
    }
}

void game_notify_shutdown() {
    using namespace game_notify;
    g_call_ended_suppress.store(false, std::memory_order_release);
    g_call_ended_capture_until_ms.store(0u, std::memory_order_release);
    g_watch_title_banner.store(false, std::memory_order_release);
    g_title_banner_present.store(false, std::memory_order_release);
    const pengvin_host_api_t* const host = g_host.load(std::memory_order_acquire);
    // Delete the contextual prompt first, then remove feed rows, then disable the detour.
    try {
        delete_contextual_prompt(host);
    } catch (...) {
    }
    try {
        g_runtime.shutdown();
    } catch (...) {
    }
    try {
        disable_ctext_detour_best_effort();
    } catch (...) {
    }
    try {
        g_pictures.release_all();
    } catch (...) {
    }
    try {
        disable_override_hooks(host);
    } catch (...) {
    }
    try {
        g_pictures.reset();
    } catch (...) {
    }
    g_tick_needed.store(0u, std::memory_order_release);
    g_runtime.set_available(false);
}
