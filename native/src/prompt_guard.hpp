// Hides the title's phone-home prompt-bar buttons while Vicord's app is open.
//
// PengVIn draws a mod's phone app over the title's phone home screen, so the title's own prompt bar
// keeps showing "Select", "Reminders" and "Exit" at the bottom-right of the screen. The bar is the
// title's UiPromptBar singleton, reached through the pointer at title image + 0x78AEEE0. Its prompt
// list (count u32 at +0x64, entries pointer at +0x68, entries 0x2F8 bytes each) is emptied while
// Vicord is open and put back when Vicord closes. Vicord already draws its own footer inside the phone.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace vicord {

// The two host memory calls this guard needs. Callbacks are plain functions so they can wrap
// PengVIn's memory API directly (and be faked in offline tests).
struct PromptMemoryApi {
    void* ctx = nullptr;
    bool (*read)(void* ctx, uintptr_t addr, uint8_t* out, size_t len) = nullptr;
    bool (*write)(void* ctx, uintptr_t addr, const uint8_t* data, size_t len) = nullptr;
};

class PromptGuard {
 public:
    // Called on the title's script thread. `open` is true while Vicord's phone app is open.
    // Returns log lines for state changes (empty on ordinary frames).
    std::vector<std::string> tick(bool open, uintptr_t title_base, uint32_t image_size,
                                  const PromptMemoryApi& memory);

    // A one-line diagnostic snapshot for Vicord's log (called once when the app opens).
    std::string diagnose(uintptr_t title_base, uint32_t image_size,
                         const PromptMemoryApi& memory) const;

    // True while the title prompt bar is being kept empty.
    bool hiding() const { return hiding_; }
    // Number of prompt-bar entries saved from before Vicord opened.
    size_t target_count() const { return saved_count_; }

 private:
    bool hiding_ = false;
    bool was_open_ = false;
    int capture_frames_left_ = 0;
    uintptr_t manager_ = 0;
    uint64_t data_ = 0;
    uint32_t saved_count_ = 0;
    std::vector<uint32_t> keys_;
};

}  // namespace vicord
