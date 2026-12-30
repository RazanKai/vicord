#pragma once

// Voice playback and notification chime for Vicord.
//
// Voice from the helper arrives as 48 kHz mono f32 PCM (bridge kind-2 frames). It is buffered in a
// bounded ring and fed into one PengVIn audio stream (48 kHz mono) from the mod's worker thread:
// the stream's hardware ring holds ~200 ms, so we keep ~150 ms queued and refill in chunks,
// respecting partial writes. If the stream cannot be opened, voice is dropped and the UI keeps
// working (logged once).
//
// All audio host calls (stream_open/write/queued/set_paused/set_volume/close and clip_play_pcm /
// clip_stop) happen on the worker thread. init() only stores the host pointer and synthesizes the
// chime samples.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "pengvin_mod.h"

namespace vicord {

class AudioOut {
public:
    AudioOut();
    ~AudioOut();
    AudioOut(const AudioOut&) = delete;
    AudioOut& operator=(const AudioOut&) = delete;

    // Call before the worker starts (no audio host calls are made here).
    void init(const pengvin_host_api_t* host);

    // Worker thread only:
    // Appends decoded voice PCM (48 kHz mono) to the bounded ring buffer.
    void push_pcm(const float* samples, size_t count);
    // Opens/reopens the audio stream lazily, tops up the stream queue from the ring, and closes a
    // stalled stream. Call every worker loop iteration.
    void service(int64_t now_ms);
    // Tells AudioOut whether a call/voice channel is active right now (from the helper's call
    // events). Incoming PCM while idle is dropped and inactive service never opens/reopens the
    // stream, so a late frame after hangup cannot leave a game audio stream running.
    void set_call_active(bool active);
    bool call_active() const { return call_active_; }
    // Stops playback and closes the stream, dropping buffered voice (helper death / call idle).
    void close_stream();
    // Output mute/pause toggle (applies stream_set_paused and drops incoming/queued voice).
    void set_muted(bool muted);
    bool muted() const { return muted_; }

    void play_notify_chime();
    void stop_chime();
    // Closes the stream and stops the chime clip. Safe to call more than once.
    void shutdown();

    // Exposed for diagnostics/tests.
    uint32_t stream_handle() const { return stream_; }
    size_t buffered_samples() const { return ring_count_; }

private:
    const pengvin_host_api_t* host_ = nullptr;
    uint32_t stream_ = 0;
    bool call_active_ = false;
    bool muted_ = false;
    bool paused_applied_ = false;
    bool open_fail_logged_ = false;
    bool shutdown_done_ = false;
    bool chime_active_ = false;
    int64_t next_open_ms_ = 0;
    int zero_writes_ = 0;

    std::vector<float> ring_;
    size_t ring_head_ = 0;
    size_t ring_count_ = 0;
    std::vector<float> stereo_scratch_;

    std::vector<float> chime_;

    void log_warn(const std::string& text) const;
};

}  // namespace vicord
