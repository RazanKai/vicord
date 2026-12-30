#pragma once

// Vicord phone UI: Discord-mobile-style screens drawn on the 512x1024 phone canvas.
// Pure state + rendering + input handling (no PengVIn APIs). Owns the canvas, text renderer,
// icon/emoji/image caches and the current view model received from the helper.
//
// Threading: NOT thread-safe. The mod serializes all calls under its own mutex.

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "json.hpp"

namespace vicord {

constexpr uint32_t PRESS_UP = 1u;
constexpr uint32_t PRESS_DOWN = 2u;
constexpr uint32_t PRESS_LEFT = 4u;
constexpr uint32_t PRESS_RIGHT = 8u;
constexpr uint32_t PRESS_ACCEPT = 16u;
constexpr uint32_t PRESS_BACK = 32u;
constexpr uint32_t PRESS_FIRST = 64u;
constexpr uint32_t PRESS_SECOND = 128u;

class Ui {
public:
    using SendFn = std::function<void(const std::string&)>;

    Ui();
    ~Ui();
    Ui(const Ui&) = delete;
    Ui& operator=(const Ui&) = delete;

    // Loads bundled fonts (fonts/Inter-*.ttf) and assets (assets/icons/atlas.png + index.tsv,
    // assets/emoji/) from mod_dir. Returns false and sets err when fonts cannot be loaded.
    bool init(const std::string& mod_dir, std::string& err);

    // Sink used to send JSON commands to the helper (see specs/vicord/protocol.md).
    void set_send(SendFn fn);

    // Helper JSON events: status, login, dms_home, dms, friends, guild, channel, message,
    // messages_more, call, typing, unread, error, toast, hello_ok. ("notify" is handled by mod.cpp
    // for toasts/chime; Ui may ignore it or use it for nothing.)
    void apply_event(const JsonValue& ev);

    // Kind-4 image frame (RGBA top-down, width*height*4 bytes). Cached by id (bounded LRU).
    void apply_image(uint32_t id, uint16_t width, uint16_t height, const std::vector<uint8_t>& rgba);

    // Kind-5 animation frame: width*height RGBA frames stored contiguously (frame_count = number
    // of durations), one duration in ms per frame. Cached in a bounded animation LRU; frames are
    // drawn at the current time when a message media item references the id.
    void apply_animation(uint32_t id, uint16_t width, uint16_t height,
                         const std::vector<uint16_t>& durations,
                         const std::vector<uint8_t>& frames);

    // Phone app lifecycle (called from the mod's callbacks / worker).
    void on_opened(int64_t now_ms);
    void on_closed(uint32_t why, int64_t now_ms);

    // Phone button press (PENGVIN_PHONE_* values above). May call send().
    void on_press(uint32_t press, bool again, int64_t now_ms);

    // Real keyboard text input.
    bool wants_text() const;                // true while a text field is being edited
    void on_text(const std::string& utf8);  // decoded typed characters
    // Editing keys while wants_text(): Backspace/Delete/Enter/Esc/Tab/arrows.
    // Returns true when consumed by the UI.
    bool on_edit_key(uint8_t vk, uint16_t repeats, uint8_t modifiers, int64_t now_ms);

    // Draws the current screen into the internal 512x1024 RGBA canvas. The mod calls this when
    // dirty() or a few times per second (for call timers/typing expiry). Safe to call repeatedly.
    void render(int64_t now_ms);
    const uint8_t* pixels() const;  // 512*1024*4 RGBA, valid after init()
    bool dirty() const;
    void mark_dirty();

    // True while the Chat screen shows a conversation with a multi-frame animation visible in the
    // animation cache (the mod worker uses this to redraw at ~12 fps). Cheap; no allocation.
    bool animating() const;

    // AC26: true while a call answered on the title's native call screen can be switched to
    // handsfree (the call bar shows a speaker Handsfree button and sends `call_handsfree`).
    void set_handsfree_available(bool available);

    // Unread indicator for the Vicord tile dot (driven by "unread" events; cleared at 0).
    bool unread_dot() const;

    // True while the phone app is open (between on_opened and on_closed).
    bool app_open() const;

    // Navigate directly to a conversation/channel from outside the UI (e.g. pressing Up on
    // a game notification). Switches to the Chat screen for channel_id and asks the helper
    // for it (`open channel` + `mark_read`). Safe to call while the app is closed; the next
    // on_opened re-sends the open for the current screen.
    void open_conversation(const std::string& channel_id);

private:
    struct Impl;
    Impl* impl_;
};

}  // namespace vicord
