#pragma once

// Helper supervisor and framed pipe client for the Vicord mod.
//
// Owns the `vicord-helper` child process started through PengVIn's host->programs.run with
// PENGVIN_PROGRAM_NETWORK. Wire format (specs/vicord/protocol.md):
//   [u32 payload_len LE][u8 kind][payload]
// kind 1 = UTF-8 JSON, 2 = voice PCM (f32 LE 48 kHz mono, helper->mod), 3 = mic PCM (mod->helper),
// 4 = RGBA image ([u32 id][u16 w][u16 h][width*height*4 RGBA]),
// 5 = animation ([u32 id][u16 w][u16 h][u16 frame_count][u16 reserved], frame_count*u16
//     duration_ms, then frame_count*w*h*4 RGBA frames). Incoming frames may be up to 4 MiB so a
//     full animated GIF frame (or a large chat photo) fits in one frame.
//
// Threading: service() runs on the mod's worker thread and dispatches callbacks there.
// send_json()/send_pcm()/request_respawn()/shutdown() may be called from any thread; outgoing frames
// are queued under a mutex and flushed by the worker. Call set_callbacks() before the worker starts.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "json.hpp"
#include "pengvin_mod.h"

namespace vicord {

struct BridgeCallbacks {
    // Parsed JSON event frame (kind 1).
    std::function<void(const JsonValue&)> on_event;
    // Decoded voice PCM frame (kind 2), 48 kHz mono f32, valid for the call only.
    std::function<void(const float*, size_t)> on_pcm;
    // Image frame (kind 4): id, width, height, top-down RGBA.
    std::function<void(uint32_t, uint16_t, uint16_t, std::vector<uint8_t>&&)> on_image;
    // Animation frame (kind 5): id, width, height, per-frame durations (ms), and
    // frame_count * width * height * 4 bytes of top-down RGBA frames stored contiguously.
    std::function<void(uint32_t, uint16_t, uint16_t, std::vector<uint16_t>&&,
                       std::vector<uint8_t>&&)>
        on_animation;
    // The helper died or could not be started. reason: "helper_stopped" or "helper_failed".
    std::function<void(const std::string& reason)> on_down;
};

class Bridge {
public:
    Bridge();
    ~Bridge();
    Bridge(const Bridge&) = delete;
    Bridge& operator=(const Bridge&) = delete;

    void init(const pengvin_host_api_t* host, const std::string& mod_dir,
              const std::string& data_dir);
    void set_callbacks(BridgeCallbacks callbacks);

    // Worker thread: spawns the helper when it is due (1.5 s backoff after death or failure),
    // polls its pipes, reads and dispatches frames, and flushes queued outgoing frames. Blocks at
    // most poll_timeout_ms when the helper is running.
    void service(int64_t now_ms, int poll_timeout_ms);

    // Any thread: queue a JSON command frame (kind 1) or microphone PCM frame (kind 3).
    bool send_json(const std::string& json);
    bool send_pcm(const float* samples, size_t count);

    bool running() const { return running_.load(std::memory_order_acquire); }

    // Any thread: skip the respawn backoff on the next service() call.
    void request_respawn() { respawn_requested_.store(true, std::memory_order_release); }

    // Closes the helper pipes (the helper exits on stdin EOF) and stops respawning. Call from the
    // worker teardown or after the worker has joined.
    void shutdown();

private:
    bool spawn_helper();
    void close_fds();
    void helper_died(int64_t now_ms);
    void read_output(bool& eof, bool& hard);
    void read_errors();
    void split_error_lines();
    void parse_frames();
    void handle_frame(uint8_t kind, const uint8_t* payload, size_t len);
    void collect_outbox();
    void flush_outgoing(bool& dead);
    void log_line(uint8_t level, const std::string& text) const;
    void log_warn(const std::string& text) const;
    void log_error(const std::string& text) const;

    const pengvin_host_api_t* host_ = nullptr;
    std::string mod_dir_;
    std::string helper_path_;
    std::string data_dir_;

    BridgeCallbacks callbacks_;

    std::atomic<bool> running_{false};
    std::atomic<bool> shutting_down_{false};
    std::atomic<bool> respawn_requested_{false};

    // Worker-only state.
    int helper_in_ = -1;
    int helper_out_ = -1;
    int helper_err_ = -1;
    int64_t last_spawn_ms_ = 0;
    bool protocol_error_ = false;
    std::string rx_buf_;
    size_t rx_off_ = 0;
    std::string err_buf_;
    std::string write_buf_;
    size_t write_off_ = 0;
    std::vector<float> pcm_scratch_;

    // Outgoing queue shared with other threads.
    mutable std::mutex out_mu_;
    std::string outbox_;
};

}  // namespace vicord
