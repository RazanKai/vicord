// Offline tests for PromptGuard: empties the title's UiPromptBar prompt list when Vicord opens,
// keeps it empty while open (remembering a rebuilt list), and restores the saved count on close.

#include "prompt_guard.hpp"

#include <cstdio>
#include <cstring>
#include <map>
#include <string>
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

namespace {

constexpr uintptr_t kBase = 0x100000000ull;
constexpr uint32_t kImageSize = 0xB000000u;
constexpr uintptr_t kManager = 0x200000000ull;
constexpr uintptr_t kDataA = 0x200010000ull;
constexpr uintptr_t kDataB = 0x200020000ull;
constexpr uint32_t kKeySelect = 0x43dbf61fu;
constexpr uint32_t kKeyRemind = 0xfbd7b3e6u;
constexpr uint32_t kKeyExit = 0x308588e6u;
constexpr uintptr_t kEntrySize = 0x2f8u;
constexpr uintptr_t kKeyOffset = 0x2e0u;

struct Mem {
    std::map<uintptr_t, uint8_t> bytes;
    int writes = 0;

    void put(uintptr_t addr, const void* data, size_t len) {
        const auto* p = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < len; ++i) bytes[addr + i] = p[i];
    }
    void put_u32(uintptr_t addr, uint32_t v) { put(addr, &v, sizeof(v)); }
    uint32_t u32(uintptr_t addr) const {
        auto it = bytes.find(addr);
        if (it == bytes.end()) return 0xFFFFFFFFu;
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            auto b = bytes.find(addr + i);
            if (b == bytes.end()) return 0xFFFFFFFFu;
            v |= static_cast<uint32_t>(b->second) << (8 * i);
        }
        return v;
    }
    void add_entry(uintptr_t data, uint32_t index, const char* label, uint32_t key) {
        const uintptr_t e = data + static_cast<uintptr_t>(index) * kEntrySize;
        for (size_t i = 0; i < 16; ++i) bytes[e + i] = 0;
        for (size_t i = 0; label[i] != 0 && i < 15; ++i) bytes[e + i] = static_cast<uint8_t>(label[i]);
        put_u32(e + kKeyOffset, key);
    }
    void set_list(uint64_t data, uint32_t count) {
        put_u32(kManager + 0x64u, count);
        put(kManager + 0x68u, &data, 8);
    }
};

bool mem_read(void* ctx, uintptr_t addr, uint8_t* out, size_t len) {
    auto* mem = static_cast<Mem*>(ctx);
    for (size_t i = 0; i < len; ++i) {
        auto it = mem->bytes.find(addr + i);
        if (it == mem->bytes.end()) return false;
        out[i] = it->second;
    }
    return true;
}

bool mem_write(void* ctx, uintptr_t addr, const uint8_t* data, size_t len) {
    auto* mem = static_cast<Mem*>(ctx);
    for (size_t i = 0; i < len; ++i) {
        if (mem->bytes.find(addr + i) == mem->bytes.end()) return false;
    }
    for (size_t i = 0; i < len; ++i) mem->bytes[addr + i] = data[i];
    ++mem->writes;
    return true;
}

vicord::PromptMemoryApi api_for(Mem& mem) {
    vicord::PromptMemoryApi api;
    api.ctx = &mem;
    api.read = &mem_read;
    api.write = &mem_write;
    return api;
}

void setup_three(Mem& mem) {
    mem.bytes.clear();
    mem.writes = 0;
    uint64_t manager = kManager;
    mem.put(kBase + 0x78AEEE0u, &manager, 8);
    mem.set_list(kDataA, 3);
    mem.add_entry(kDataA, 0, "Exit", kKeyExit);
    mem.add_entry(kDataA, 1, "Reminders", kKeyRemind);
    mem.add_entry(kDataA, 2, "Select", kKeySelect);
}

}  // namespace

int main() {
    Mem mem;
    setup_three(mem);
    vicord::PromptGuard guard;
    auto api = api_for(mem);

    // Before Vicord opens nothing changes.
    auto notes = guard.tick(false, kBase, kImageSize, api);
    CHECK(notes.empty() && !guard.hiding());
    CHECK(mem.u32(kManager + 0x64u) == 3 && mem.writes == 0);

    // Opening empties the prompt-bar list and remembers its count and keys.
    notes = guard.tick(true, kBase, kImageSize, api);
    CHECK(guard.hiding() && guard.target_count() == 3 && notes.size() == 1);
    CHECK(mem.u32(kManager + 0x64u) == 0);
    CHECK(notes[0].find("hid 3 title prompt-bar prompts") != std::string::npos);
    CHECK(notes[0].find("0x308588e6") != std::string::npos &&
          notes[0].find("0xfbd7b3e6") != std::string::npos &&
          notes[0].find("0x43dbf61f") != std::string::npos);
    CHECK(guard.diagnose(kBase, kImageSize, api).find("bar=") != std::string::npos);

    // Ordinary frames while open do nothing once the list is empty.
    notes = guard.tick(true, kBase, kImageSize, api);
    CHECK(notes.empty() && mem.u32(kManager + 0x64u) == 0);

    // If the title re-adds a prompt while open, the next tick empties it again.
    mem.put_u32(kManager + 0x64u, 1);
    notes = guard.tick(true, kBase, kImageSize, api);
    CHECK(notes.size() == 1 && notes[0].find("re-hid 1") != std::string::npos);
    CHECK(mem.u32(kManager + 0x64u) == 0 && guard.target_count() == 3);

    // Closing restores the original prompt count.
    notes = guard.tick(false, kBase, kImageSize, api);
    CHECK(!guard.hiding() && guard.target_count() == 0 && notes.size() == 1);
    CHECK(mem.u32(kManager + 0x64u) == 3);
    CHECK(notes[0].find("restored 3 title prompt-bar prompts") != std::string::npos);

    // A rebuilt prompt list while open replaces the saved count/data; closing restores that.
    setup_three(mem);
    guard.tick(true, kBase, kImageSize, api);
    CHECK(guard.hiding() && mem.u32(kManager + 0x64u) == 0);
    mem.set_list(kDataB, 2);
    mem.add_entry(kDataB, 0, "Exit", kKeyExit);
    mem.add_entry(kDataB, 1, "Select", kKeySelect);
    notes = guard.tick(true, kBase, kImageSize, api);
    CHECK(notes.size() == 1 && notes[0].find("re-hid 2") != std::string::npos);
    CHECK(guard.target_count() == 2);
    notes = guard.tick(false, kBase, kImageSize, api);
    CHECK(mem.u32(kManager + 0x64u) == 2 && notes.size() == 1);
    CHECK(notes[0].find("restored 2") != std::string::npos);

    // If the title changes its list before Vicord closes, closing leaves the new state alone.
    setup_three(mem);
    guard.tick(true, kBase, kImageSize, api);
    mem.set_list(kDataB, 1);
    notes = guard.tick(false, kBase, kImageSize, api);  // data mismatch, count 1 -> no restore
    CHECK(mem.u32(kManager + 0x64u) == 1);

    // An empty bar at open is not captured; prompts added after the capture window stay.
    mem.bytes.clear();
    uint64_t manager = kManager;
    mem.put(kBase + 0x78AEEE0u, &manager, 8);
    mem.set_list(kDataA, 0);
    for (int i = 0; i < 31; ++i) CHECK(guard.tick(true, kBase, kImageSize, api).empty());
    mem.set_list(kDataA, 1);
    mem.add_entry(kDataA, 0, "Select", kKeySelect);
    for (int i = 0; i < 5; ++i) CHECK(guard.tick(true, kBase, kImageSize, api).empty());
    CHECK(!guard.hiding() && mem.u32(kManager + 0x64u) == 1);
    guard.tick(false, kBase, kImageSize, api);

    // Bad manager / missing memory API fails safely.
    {
        Mem bad;
        setup_three(bad);
        uint64_t zero = 0;
        bad.put(kBase + 0x78AEEE0u, &zero, 8);
        auto bad_api = api_for(bad);
        vicord::PromptGuard g;
        CHECK(g.tick(true, kBase, kImageSize, bad_api).empty() && !g.hiding());
        vicord::PromptMemoryApi none;
        CHECK(g.tick(true, kBase, kImageSize, none).empty() && !g.hiding());
        CHECK(g.tick(true, 0, 0, bad_api).empty() && !g.hiding());
    }

    if (g_failed == 0) {
        std::printf("prompt_guard_tests: %d checks passed\n", g_checks);
        return 0;
    }
    std::fprintf(stderr, "prompt_guard_tests: %d of %d checks failed\n", g_failed, g_checks);
    return 1;
}
