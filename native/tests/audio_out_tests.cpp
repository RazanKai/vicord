// Offline tests for Vicord's voice audio output (native/src/audio_out.*).
//
// Regression guard for the post-call FPS drop: the game audio stream must only exist while a
// call is active. Leaving a call closes the stream and any late helper PCM frame arriving after
// the call-idle event must be dropped rather than reopening a silent game audio stream forever.

#include "audio_out.hpp"

#include <cstdio>
#include <cstring>
#include <map>

using namespace vicord;

static int g_checks = 0;
static int g_failed = 0;

#define CHECK(cond)                                                                        \
    do {                                                                                   \
        ++g_checks;                                                                        \
        if (!(cond)) {                                                                     \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            ++g_failed;                                                                    \
        }                                                                                  \
    } while (0)

namespace {

struct FakeStream {
    bool open = false;
    size_t queued_frames = 0;
    size_t written_frames = 0;
};

struct FakeAudio {
    std::map<uint32_t, FakeStream> streams;
    uint32_t next_handle = 1;
    int open_calls = 0;
    int close_calls = 0;
    int clip_stops = 0;
    bool chime_playing = false;
    size_t total_written = 0;
};

FakeAudio* fake_from(uintptr_t ctx) { return reinterpret_cast<FakeAudio*>(ctx); }

uint32_t f_stream_open(uintptr_t ctx, uint32_t rate, uint16_t channels, float gain) {
    FakeAudio* f = fake_from(ctx);
    if (rate != 48000 || channels != 2 || gain < 0.0f) return 0;
    FakeStream s;
    s.open = true;
    const uint32_t handle = f->next_handle++;
    f->streams[handle] = s;
    ++f->open_calls;
    return handle;
}

size_t f_stream_write(uintptr_t ctx, uint32_t handle, const float* samples, size_t count) {
    FakeAudio* f = fake_from(ctx);
    if (!samples || count == 0) return 0;
    auto it = f->streams.find(handle);
    if (it == f->streams.end() || !it->second.open) return 0;
    // Stereo interleaved samples; queue measured in frames like PengVIn's stream_queued.
    const size_t capacity_frames = 9600;  // 200 ms at 48 kHz
    const size_t frames = count / 2;
    const size_t space = it->second.queued_frames < capacity_frames
        ? capacity_frames - it->second.queued_frames : 0;
    const size_t take = frames < space ? frames : space;
    it->second.queued_frames += take;
    it->second.written_frames += take;
    f->total_written += take;
    return take * 2;
}

size_t f_stream_queued(uintptr_t ctx, uint32_t handle) {
    FakeAudio* f = fake_from(ctx);
    auto it = f->streams.find(handle);
    if (it == f->streams.end() || !it->second.open) return 0;
    // Drain at 48 kHz mono: 48 samples per elapsed ms; the tests call service back-to-back so
    // keep the queue below target except when explicitly testing top-up.
    return it->second.queued_frames;
}

bool f_stream_flush(uintptr_t ctx, uint32_t handle) {
    FakeAudio* f = fake_from(ctx);
    auto it = f->streams.find(handle);
    if (it == f->streams.end()) return false;
    it->second.queued_frames = 0;
    return true;
}

void f_stream_set_volume(uintptr_t, uint32_t, float) {}
bool f_stream_paused(uintptr_t, uint32_t, bool) { return true; }
void f_stream_close(uintptr_t ctx, uint32_t handle) {
    FakeAudio* f = fake_from(ctx);
    auto it = f->streams.find(handle);
    if (it == f->streams.end() || !it->second.open) return;
    it->second.open = false;
    ++f->close_calls;
}

bool f_clip_play(uintptr_t ctx, uint32_t slot, uint32_t, uint16_t, const float*, size_t, float) {
    FakeAudio* f = fake_from(ctx);
    if (slot == 7) f->chime_playing = true;
    return true;
}
void f_clip_stop(uintptr_t ctx, uint32_t slot) {
    FakeAudio* f = fake_from(ctx);
    if (slot == 7) {
        ++f->clip_stops;
        f->chime_playing = false;
    }
}
bool f_clip_is_playing(uintptr_t ctx, uint32_t slot) {
    FakeAudio* f = fake_from(ctx);
    return slot == 7 && f->chime_playing;
}

}  // namespace

int main() {
    FakeAudio fake;
    pengvin_host_api_t host{};
    host.audio.ctx = reinterpret_cast<uintptr_t>(&fake);
    host.audio.stream_open = &f_stream_open;
    host.audio.stream_write = &f_stream_write;
    host.audio.stream_queued = &f_stream_queued;
    host.audio.stream_set_volume = &f_stream_set_volume;
    host.audio.stream_set_paused = &f_stream_paused;
    host.audio.stream_flush = &f_stream_flush;
    host.audio.stream_close = &f_stream_close;
    host.audio.clip_play_pcm = &f_clip_play;
    host.audio.clip_stop = &f_clip_stop;
    host.audio.clip_is_playing = &f_clip_is_playing;

    AudioOut out;
    out.init(&host);
    float frame[960];
    for (float& v : frame) v = 0.25f;

    // Idle: PCM is ignored and no game audio stream is opened.
    CHECK(!out.call_active());
    out.push_pcm(frame, 960);
    CHECK(out.buffered_samples() == 0);
    out.service(1000);
    CHECK(fake.open_calls == 0);
    CHECK(fake.streams.empty());

    // Active call: PCM opens the stream and is written; stream stays open during the call.
    out.set_call_active(true);
    CHECK(out.call_active());
    out.push_pcm(frame, 960);
    CHECK(out.buffered_samples() == 960);
    out.service(1010);
    CHECK(fake.open_calls == 1);
    CHECK(fake.total_written == 960);
    CHECK(out.stream_handle() != 0);
    CHECK(out.buffered_samples() == 0);
    CHECK(out.stream_handle() != 0);

    // Leaving the call closes the stream immediately.
    out.set_call_active(false);
    CHECK(!out.call_active());
    CHECK(out.stream_handle() == 0);
    CHECK(fake.close_calls == 1);
    CHECK(!fake.streams.empty() && !fake.streams.begin()->second.open);

    // Late PCM frame arriving after the call-idle event (helper playback race) is dropped and
    // must NOT reopen a silent audio stream while idle.
    out.push_pcm(frame, 960);
    CHECK(out.buffered_samples() == 0);
    out.service(2000);
    out.service(2100);
    CHECK(fake.open_calls == 1);
    CHECK(fake.close_calls == 1);
    CHECK(out.stream_handle() == 0);

    // A second call opens the stream again and streams audio normally.
    out.set_call_active(true);
    out.push_pcm(frame, 480);
    out.service(3000);
    CHECK(fake.open_calls == 2);
    CHECK(fake.total_written == 960 + 480);
    CHECK(out.stream_handle() != 0);

    // Mute drops incoming PCM while active; unmute resumes; idle still closes.
    out.set_muted(true);
    out.push_pcm(frame, 960);
    CHECK(out.buffered_samples() == 0);
    out.set_muted(false);
    out.push_pcm(frame, 240);
    out.service(3100);
    CHECK(fake.total_written == 960 + 480 + 240);
    out.set_call_active(false);
    CHECK(fake.close_calls == 2);
    CHECK(out.stream_handle() == 0);

    // Helper death path: set_call_active(false) is idempotent and shutdown closes only once.
    out.set_call_active(false);
    CHECK(fake.close_calls == 2);
    out.shutdown();
    CHECK(fake.close_calls == 2);
    CHECK(fake.clip_stops == 1);
    out.shutdown();
    CHECK(fake.clip_stops == 1);

    // Re-initialising resets the active gate.
    out.init(&host);
    CHECK(!out.call_active());
    out.push_pcm(frame, 960);
    out.service(4000);
    CHECK(fake.open_calls == 2);

    // Finished chime clips are released promptly (so their game AudioSink is dropped too).
    fake.clip_stops = 0;
    out.play_notify_chime();
    CHECK(fake.chime_playing);
    CHECK(fake.clip_stops == 0);
    out.service(4100);
    CHECK(fake.clip_stops == 0);
    fake.chime_playing = false;
    out.service(4200);
    CHECK(fake.clip_stops == 1);
    out.service(4300);
    CHECK(fake.clip_stops == 1);

    std::printf("audio_out_tests: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
