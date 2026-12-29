#include "prompt_guard.hpp"

#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace vicord {
namespace {

// Verified against the title 1.0.2.1 image and live playtest:
//   title_base + 0x78AEEE0 -> UiPromptBar singleton pointer (0x6FAEB0 loads this slot)
//   manager + 0x48         -> embedded prompt list: u32 count at +0x64, pointer at +0x68
//   entry size 0x2F8, inline label at entry + 0x00, key (action hash) at entry + 0x2E0
// The phone home screen's entries are the three prompts Select / Reminders / Exit. Setting the
// list count to 0 hides all prompt-bar buttons immediately; writing the saved count back restores
// them.
constexpr uintptr_t kPromptBarSlot = 0x78AEEE0u;
constexpr uintptr_t kPromptCountOffset = 0x64u;
constexpr uintptr_t kPromptDataOffset = 0x68u;
constexpr uintptr_t kPromptEntrySize = 0x2F8u;
constexpr uintptr_t kPromptKeyOffset = 0x2E0u;
constexpr uint32_t kMaxPromptEntries = 64u;

bool read_u64(const PromptMemoryApi& memory, uintptr_t addr, uint64_t& out) {
    uint8_t bytes[8];
    if (!memory.read(memory.ctx, addr, bytes, sizeof(bytes))) return false;
    std::memcpy(&out, bytes, sizeof(out));
    return true;
}

bool read_u32(const PromptMemoryApi& memory, uintptr_t addr, uint32_t& out) {
    uint8_t bytes[4];
    if (!memory.read(memory.ctx, addr, bytes, sizeof(bytes))) return false;
    std::memcpy(&out, bytes, sizeof(out));
    return true;
}

bool write_u32(const PromptMemoryApi& memory, uintptr_t addr, uint32_t value) {
    uint8_t bytes[4];
    std::memcpy(bytes, &value, sizeof(bytes));
    return memory.write(memory.ctx, addr, bytes, sizeof(bytes));
}

std::string format(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
std::string format(const char* fmt, ...) {
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    return std::string(buf);
}

std::string key_list(const std::vector<uint32_t>& keys) {
    std::string out;
    char buf[16];
    for (size_t i = 0; i < keys.size(); ++i) {
        if (i) out += ", ";
        std::snprintf(buf, sizeof(buf), "0x%08x", keys[i]);
        out += buf;
    }
    return out;
}

bool read_manager(const PromptMemoryApi& memory, uintptr_t title_base, uint32_t image_size,
                  uintptr_t& manager) {
    manager = 0;
    if (!memory.read || !memory.write || title_base == 0) return false;
    if (title_base > UINTPTR_MAX - kPromptBarSlot - sizeof(uint64_t)) return false;
    if (image_size != 0 && image_size < kPromptBarSlot + sizeof(uint64_t)) return false;
    uint64_t raw = 0;
    if (!read_u64(memory, title_base + kPromptBarSlot, raw)) return false;
    if (raw < 0x10000u || raw > UINTPTR_MAX - kPromptDataOffset - sizeof(uint64_t)) return false;
    manager = static_cast<uintptr_t>(raw);
    return true;
}

}  // namespace

std::string PromptGuard::diagnose(uintptr_t title_base, uint32_t image_size,
                                  const PromptMemoryApi& memory) const {
    std::string out =
        format("base=0x%llx size=0x%x read=%d write=%d", static_cast<unsigned long long>(title_base),
               image_size, memory.read != nullptr, memory.write != nullptr);
    uintptr_t manager = 0;
    if (!read_manager(memory, title_base, image_size, manager)) return out + " (no prompt bar)";
    uint32_t count = 0;
    uint64_t data = 0;
    const bool count_ok = read_u32(memory, manager + kPromptCountOffset, count);
    const bool data_ok = read_u64(memory, manager + kPromptDataOffset, data);
    out += format(" bar=0x%llx count=%s:%u data=%s:0x%llx",
                  static_cast<unsigned long long>(manager), count_ok ? "ok" : "err", count,
                  data_ok ? "ok" : "err", static_cast<unsigned long long>(data));
    if (count_ok && data_ok && count > 0 && count <= kMaxPromptEntries && data >= 0x10000u) {
        const uint32_t shown = count < 6 ? count : 6;
        for (uint32_t i = 0; i < shown; ++i) {
            const uintptr_t e =
                static_cast<uintptr_t>(data + static_cast<uint64_t>(i) * kPromptEntrySize);
            uint8_t label[16] = {};
            uint32_t key = 0;
            if (!memory.read(memory.ctx, e, label, sizeof(label)) ||
                !read_u32(memory, e + kPromptKeyOffset, key))
                continue;
            char text[17];
            size_t n = 0;
            for (; n < sizeof(label) && label[n] >= 32 && label[n] < 127; ++n) text[n] = label[n];
            text[n] = 0;
            out += format(" [%u:'%s'=0x%08x]", i, text, key);
        }
    }
    return out;
}

std::vector<std::string> PromptGuard::tick(bool open, uintptr_t title_base, uint32_t image_size,
                                           const PromptMemoryApi& memory) {
    std::vector<std::string> notes;
    if (!memory.read || !memory.write) {
        hiding_ = false;
        was_open_ = open;
        capture_frames_left_ = 0;
        manager_ = 0;
        data_ = 0;
        saved_count_ = 0;
        keys_.clear();
        return notes;
    }

    if (open && !was_open_) {
        capture_frames_left_ = 30;
    } else if (!open) {
        capture_frames_left_ = 0;
    }
    was_open_ = open;

    if (!open) {
        if (!hiding_) return notes;
        uint32_t restored = 0;
        uintptr_t current_manager = 0;
        if (read_manager(memory, title_base, image_size, current_manager) &&
            current_manager == manager_) {
            uint32_t count = 0;
            uint64_t data = 0;
            if (read_u32(memory, manager_ + kPromptCountOffset, count) &&
                read_u64(memory, manager_ + kPromptDataOffset, data) && data == data_ &&
                count == 0 && saved_count_ != 0 &&
                write_u32(memory, manager_ + kPromptCountOffset, saved_count_)) {
                restored = saved_count_;
            }
        }
        hiding_ = false;
        manager_ = 0;
        data_ = 0;
        saved_count_ = 0;
        keys_.clear();
        if (restored != 0) {
            notes.push_back("restored " + std::to_string(restored) +
                            " title prompt-bar prompts after Vicord closed");
        }
        return notes;
    }

    if (!hiding_) {
        if (capture_frames_left_ <= 0) return notes;
        --capture_frames_left_;
        uintptr_t manager = 0;
        if (!read_manager(memory, title_base, image_size, manager)) return notes;
        uint32_t count = 0;
        if (!read_u32(memory, manager + kPromptCountOffset, count)) return notes;
        if (count == 0 || count > kMaxPromptEntries) return notes;
        uint64_t data = 0;
        if (!read_u64(memory, manager + kPromptDataOffset, data) || data < 0x10000u) return notes;
        std::vector<uint32_t> keys;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t key = 0;
            const uintptr_t e =
                static_cast<uintptr_t>(data + static_cast<uint64_t>(i) * kPromptEntrySize);
            if (read_u32(memory, e + kPromptKeyOffset, key)) keys.push_back(key);
        }
        if (!write_u32(memory, manager + kPromptCountOffset, 0)) return notes;
        hiding_ = true;
        manager_ = manager;
        data_ = data;
        saved_count_ = count;
        keys_ = keys;
        std::string labels = key_list(keys_);
        if (labels.empty()) labels = "(unread)";
        notes.push_back("hid " + std::to_string(saved_count_) +
                        " title prompt-bar prompts while Vicord is open (keys " + labels + ")");
        return notes;
    }

    // Keep the prompt bar empty if the title rebuilds or re-adds prompts while Vicord is open.
    uint32_t count = 0;
    if (!read_u32(memory, manager_ + kPromptCountOffset, count)) return notes;
    if (count == 0) return notes;
    uint64_t data = 0;
    if (!read_u64(memory, manager_ + kPromptDataOffset, data)) return notes;
    if (data != data_ && data >= 0x10000u) {
        // A rebuilt list; remember its size so closing Vicord puts back what the title expects.
        data_ = data;
        saved_count_ = count <= kMaxPromptEntries ? count : 0;
        keys_.clear();
        for (uint32_t i = 0; i < count && i < kMaxPromptEntries; ++i) {
            uint32_t key = 0;
            const uintptr_t e =
                static_cast<uintptr_t>(data + static_cast<uint64_t>(i) * kPromptEntrySize);
            if (read_u32(memory, e + kPromptKeyOffset, key)) keys_.push_back(key);
        }
    }
    if (write_u32(memory, manager_ + kPromptCountOffset, 0)) {
        notes.push_back("re-hid " + std::to_string(count) +
                        " title prompt-bar prompt(s) while Vicord is open");
    }
    return notes;
}

}  // namespace vicord
