#include "audio_out.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace vicord {
namespace {

constexpr uint32_t kRate = 48000;
// Stereo matches the game's shared 48 kHz stereo PengVIn native audio stream so the voice sink
// attaches to that existing stream (no extra PulseAudio/PipeWire stream or pump path). Mono voice
// is duplicated to both channels.
constexpr uint16_t kChannels = 2;
constexpr float kStreamGain = 1.0f;

// 2 seconds of 48 kHz mono f32 voice.
constexpr size_t kRingCapacity = static_cast<size_t>(kRate) * 2;
// PengVIn's per-stream ring holds ~200 ms; keep ~150 ms queued (frames) and leave headroom.
constexpr size_t kTargetQueuedFrames = 7200;
// Write at most 50 ms of stereo frames per stream_write call (well below the 1M-sample limit).
constexpr size_t kMaxWriteFrames = 2400;
// stream_write returning 0 while stream_queued is below target for ~2 s means the stream is stuck.
constexpr int kZeroWriteLimit = 120;
constexpr int64_t kOpenRetryBackoffMs = 1000;

constexpr uint32_t kNotifySlot = 7;
constexpr uint16_t kNotifyChannels = 1;
constexpr float kNotifyGain = 0.5f;

// ---------------------------------------------------------------------------
// Synthesized two-note notification chime (48 kHz mono), based on Pingu's verified chime.
// ---------------------------------------------------------------------------

std::vector<float> synth_note(double freq, double dur, double amp, double decay, double vibrato) {
    const int count = static_cast<int>(kRate * dur);
    std::vector<float> out(static_cast<size_t>(count), 0.0f);
    const double tau = 6.28318530717958647692;
    for (int i = 0; i < count; ++i) {
        const double t = static_cast<double>(i) / kRate;
        const double attack = std::min(1.0, t / 0.005);
        const double fade = std::min(1.0, (dur - t) / 0.02);
        const double env = attack * std::max(0.0, fade) * std::exp(-t / decay);
        const double f = freq * (1.0 + vibrato * std::sin(tau * 6.0 * t));
        out[static_cast<size_t>(i)] = static_cast<float>(amp * env * std::sin(tau * f * t) * 0.75);
    }
    return out;
}

void append_samples(std::vector<float>& dst, const std::vector<float>& src, double start_sec) {
    const size_t at = static_cast<size_t>(start_sec * kRate);
    if (dst.size() < at + src.size()) dst.resize(at + src.size(), 0.0f);
    for (size_t i = 0; i < src.size(); ++i) dst[at + i] += src[i];
}

std::vector<float> make_notify_chime() {
    std::vector<float> out;
    append_samples(out, synth_note(987.77, 0.11, 0.42, 0.08, 0.0), 0.0);
    append_samples(out, synth_note(1318.51, 0.20, 0.42, 0.10, 0.0), 0.10);
    return out;
}

}  // namespace

AudioOut::AudioOut() : ring_(kRingCapacity, 0.0f) {}

AudioOut::~AudioOut() { shutdown(); }

void AudioOut::log_warn(const std::string& text) const {
    if (!host_ || !host_->log) return;
    const std::string line = "Vicord: " + text;
    const pengvin_utf8_t view{reinterpret_cast<const uint8_t*>(line.data()), line.size()};
    host_->log(host_->ctx, PENGVIN_LOG_WARN, view);
}

void AudioOut::init(const pengvin_host_api_t* host) {
    host_ = host;
    stereo_scratch_.assign(kMaxWriteFrames * kChannels, 0.0f);
    stream_ = 0;
    call_active_ = false;
    chime_active_ = false;
    muted_ = false;
    paused_applied_ = false;
    open_fail_logged_ = false;
    shutdown_done_ = false;
    next_open_ms_ = 0;
    zero_writes_ = 0;
    ring_head_ = 0;
    ring_count_ = 0;
    chime_ = make_notify_chime();
}

void AudioOut::set_call_active(bool active) {
    if (call_active_ == active) return;
    call_active_ = active;
    if (!active) {
        close_stream();
    } else {
        // Fresh call: drop any stale buffered voice and let PCM open the stream again.
        ring_head_ = 0;
        ring_count_ = 0;
        zero_writes_ = 0;
        next_open_ms_ = 0;
    }
}

void AudioOut::push_pcm(const float* samples, size_t count) {
    if (!samples || count == 0 || !host_ || muted_ || !call_active_) return;
    if (count > kRingCapacity) {
        samples += count - kRingCapacity;
        count = kRingCapacity;
    }
    // Bounded ring: when full drop the oldest voice to keep latency bounded.
    if (ring_count_ + count > kRingCapacity) {
        const size_t drop = ring_count_ + count - kRingCapacity;
        ring_head_ = (ring_head_ + drop) % kRingCapacity;
        ring_count_ -= drop;
    }
    const size_t tail = (ring_head_ + ring_count_) % kRingCapacity;
    const size_t first = std::min(count, kRingCapacity - tail);
    for (size_t i = 0; i < first; ++i) {
        const float v = samples[i];
        ring_[tail + i] = std::isfinite(v) ? v : 0.0f;
    }
    for (size_t i = first; i < count; ++i) {
        const float v = samples[i];
        ring_[i - first] = std::isfinite(v) ? v : 0.0f;
    }
    ring_count_ += count;
}

void AudioOut::service(int64_t now_ms) {
    if (!host_) return;
    const pengvin_audio_api_t& audio = host_->audio;
    // Release finished chime clips so their PengVIn AudioSink/native stream is dropped instead
    // of lingering in slot 7 until the next chime or shutdown.
    if (chime_active_ && audio.clip_is_playing) {
        if (!audio.clip_is_playing(audio.ctx, kNotifySlot)) stop_chime();
    }
    if (!call_active_) {
        // Never keep (or reopen) a game audio stream while no call is active.
        if (stream_ != 0) close_stream();
        ring_head_ = 0;
        ring_count_ = 0;
        return;
    }

    if (muted_) {
        if (stream_ != 0 && !paused_applied_ && audio.stream_set_paused) {
            audio.stream_set_paused(audio.ctx, stream_, true);
            paused_applied_ = true;
        }
        return;
    }

    if (stream_ == 0) {
        if (ring_count_ == 0) return;
        if (!audio.stream_open || !audio.stream_write || !audio.stream_queued) return;
        if (now_ms < next_open_ms_) {
            // Stream unavailable right now: drop voice so backlog stays bounded.
            ring_head_ = 0;
            ring_count_ = 0;
            return;
        }
        stream_ = audio.stream_open(audio.ctx, kRate, kChannels, kStreamGain);
        if (stream_ == 0) {
            if (!open_fail_logged_) {
                log_warn("audio stream could not be opened; voice playback disabled");
                open_fail_logged_ = true;
            }
            next_open_ms_ = now_ms + kOpenRetryBackoffMs;
            ring_head_ = 0;
            ring_count_ = 0;
            return;
        }
        open_fail_logged_ = false;
        next_open_ms_ = 0;
        zero_writes_ = 0;
        paused_applied_ = false;
        if (audio.stream_set_paused) audio.stream_set_paused(audio.ctx, stream_, false);
        if (audio.stream_set_volume) audio.stream_set_volume(audio.ctx, stream_, 1.0f);
    }

    // Top up PengVIn's ~200 ms ring while keeping ~150 ms queued (queued is frames).
    while (ring_count_ > 0) {
        const size_t queued = audio.stream_queued(audio.ctx, stream_);
        if (queued >= kTargetQueuedFrames) break;
        size_t frames = std::min(ring_count_, kTargetQueuedFrames - queued);
        if (frames > kMaxWriteFrames) frames = kMaxWriteFrames;
        if (frames == 0) break;
        // Duplicate mono voice to interleaved stereo (L=R) for the shared game stream.
        for (size_t i = 0; i < frames; ++i) {
            const float v = ring_[(ring_head_ + i) % kRingCapacity];
            stereo_scratch_[i * 2u] = v;
            stereo_scratch_[i * 2u + 1u] = v;
        }
        size_t wrote = audio.stream_write(audio.ctx, stream_, stereo_scratch_.data(),
                                          frames * kChannels);
        if (wrote == 0) {
            ++zero_writes_;
            break;
        }
        if (wrote > frames * kChannels) wrote = frames * kChannels;
        const size_t wrote_frames = wrote / kChannels;
        if (wrote_frames == 0) {
            ++zero_writes_;
            break;
        }
        ring_head_ = (ring_head_ + wrote_frames) % kRingCapacity;
        ring_count_ -= wrote_frames;
        zero_writes_ = 0;
    }

    if (zero_writes_ >= kZeroWriteLimit && ring_count_ > 0) {
        // The stream claims room but refuses writes: close it and let the next PCM reopen it.
        log_warn("audio stream stopped accepting voice; reopening");
        close_stream();
    }
}

void AudioOut::close_stream() {
    if (stream_ != 0 && host_ && host_->audio.stream_close) {
        host_->audio.stream_close(host_->audio.ctx, stream_);
    }
    stream_ = 0;
    paused_applied_ = false;
    zero_writes_ = 0;
    ring_head_ = 0;
    ring_count_ = 0;
    open_fail_logged_ = false;
    next_open_ms_ = 0;
}

void AudioOut::set_muted(bool muted) {
    if (muted_ == muted) return;
    muted_ = muted;
    if (muted_) {
        ring_head_ = 0;
        ring_count_ = 0;
    }
    if (stream_ != 0 && host_ && host_->audio.stream_set_paused) {
        host_->audio.stream_set_paused(host_->audio.ctx, stream_, muted_);
        paused_applied_ = muted_;
    }
}

void AudioOut::play_notify_chime() {
    if (!host_ || !host_->audio.clip_play_pcm || chime_.empty()) return;
    chime_active_ = host_->audio.clip_play_pcm(host_->audio.ctx, kNotifySlot, kRate,
                                               kNotifyChannels, chime_.data(), chime_.size(),
                                               kNotifyGain);
}

void AudioOut::stop_chime() {
    chime_active_ = false;
    if (!host_ || !host_->audio.clip_stop) return;
    host_->audio.clip_stop(host_->audio.ctx, kNotifySlot);
}

void AudioOut::shutdown() {
    if (shutdown_done_) return;
    shutdown_done_ = true;
    call_active_ = false;
    close_stream();
    stop_chime();
}

}  // namespace vicord
