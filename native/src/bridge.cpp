#include "bridge.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace vicord {
namespace {

// Incoming frames (helper -> mod) may carry chat photos and animated GIF frames up to 4 MiB.
// Outgoing commands/PCM keep their original 512 KiB frame limit.
constexpr uint32_t kMaxFramePayload = 4u * 1024u * 1024u;
constexpr size_t kMaxOutgoingFramePayload = 512u * 1024u;
constexpr int64_t kRespawnBackoffMs = 1500;
constexpr size_t kMaxOutboxBytes = 256u * 1024u;
constexpr size_t kMaxWriteBufferBytes = 1024u * 1024u;
constexpr size_t kMaxErrorBufferBytes = 64u * 1024u;
// Read at least a full 4 MiB frame (plus the 5-byte frame header) per service() call so large
// animation frames are dispatched promptly instead of trickling in across many ticks.
constexpr size_t kReadBudgetPerService = 4u * 1024u * 1024u + 64u * 1024u;
constexpr char kHelloFrame[] =
    "{\"t\":\"hello\",\"proto\":1,\"mod\":\"vicord\",\"version\":\"0.1.0\"}";

void append_u32_le(std::string& dst, uint32_t v) {
    dst.push_back(static_cast<char>(v & 0xFFu));
    dst.push_back(static_cast<char>((v >> 8) & 0xFFu));
    dst.push_back(static_cast<char>((v >> 16) & 0xFFu));
    dst.push_back(static_cast<char>((v >> 24) & 0xFFu));
}

void append_frame(std::string& dst, uint8_t kind, const void* data, size_t len) {
    append_u32_le(dst, static_cast<uint32_t>(len));
    dst.push_back(static_cast<char>(kind));
    if (len != 0 && data != nullptr) dst.append(static_cast<const char*>(data), len);
}

uint32_t read_u32_le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint16_t read_u16_le(const uint8_t* p) {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                                 (static_cast<uint16_t>(p[1]) << 8));
}

float read_f32_le(const uint8_t* p) {
    const uint32_t bits = read_u32_le(p);
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

void write_f32_le(char* dst, float f) {
    uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    dst[0] = static_cast<char>(bits & 0xFFu);
    dst[1] = static_cast<char>((bits >> 8) & 0xFFu);
    dst[2] = static_cast<char>((bits >> 16) & 0xFFu);
    dst[3] = static_cast<char>((bits >> 24) & 0xFFu);
}

}  // namespace

Bridge::Bridge() = default;

Bridge::~Bridge() { shutdown(); }

void Bridge::init(const pengvin_host_api_t* host, const std::string& mod_dir,
                  const std::string& data_dir) {
    host_ = host;
    mod_dir_ = mod_dir;
    helper_path_ = mod_dir + "/vicord-helper";
    data_dir_ = data_dir.empty() ? mod_dir : data_dir;
}

void Bridge::set_callbacks(BridgeCallbacks callbacks) { callbacks_ = std::move(callbacks); }

void Bridge::log_line(uint8_t level, const std::string& text) const {
    if (!host_ || !host_->log) return;
    const std::string line = "Vicord: " + text;
    const pengvin_utf8_t view{reinterpret_cast<const uint8_t*>(line.data()), line.size()};
    host_->log(host_->ctx, level, view);
}

void Bridge::log_warn(const std::string& text) const { log_line(PENGVIN_LOG_WARN, text); }

void Bridge::log_error(const std::string& text) const { log_line(PENGVIN_LOG_ERROR, text); }

bool Bridge::spawn_helper() {
    if (!host_ || !host_->programs.run) {
        log_error("host has no program runner; cannot start vicord-helper");
        return false;
    }
    if (helper_path_.empty()) {
        log_error("helper path is empty");
        return false;
    }

    int fds[2];
    // A socket pair gives the helper's stdin a stream descriptor we send() to with MSG_NOSIGNAL
    // (a pipe would raise SIGPIPE in the game process if the helper went away).
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        log_error(std::string("socketpair failed: ") + std::strerror(errno));
        return false;
    }
    // Our write end: nonblocking and close-on-exec.
    int flags = ::fcntl(fds[1], F_GETFL, 0);
    if (flags >= 0) ::fcntl(fds[1], F_SETFL, flags | O_NONBLOCK);
    ::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    // The child end is lent to programs.run as the helper's stdin. It stays blocking (the helper
    // does blocking reads on it) and close-on-exec here so other children never inherit it.
    ::fcntl(fds[0], F_SETFD, FD_CLOEXEC);

    // VICORD_DEMO=1 in the mod process's environment starts the helper in its offline demo mode.
    const char* demo_env = std::getenv("VICORD_DEMO");
    const bool demo = demo_env != nullptr && demo_env[0] != '\0';
    const char* argv[4] = {helper_path_.c_str(), "--data-dir", data_dir_.c_str(), "--demo"};
    pengvin_program_run_t run{};
    run.size = sizeof(run);
    run.argc = demo ? 4 : 3;
    run.argv = argv;
    run.input = fds[0];
    run.extra = 0;
    run.flags = PENGVIN_PROGRAM_NETWORK;
    pengvin_program_started_t started{};
    started.size = sizeof(started);

    const int32_t rc = host_->programs.run(host_->programs.ctx, &run, &started);
    if (rc != 0) {
        const int err = rc > 0 ? rc : -rc;
        log_error("cannot start helper (" + helper_path_ + "): " + std::strerror(err));
        ::close(fds[0]);
        ::close(fds[1]);
        return false;
    }
    ::close(fds[0]);

    auto make_nonblock = [](int fd) {
        if (fd < 0) return;
        int fl = ::fcntl(fd, F_GETFL, 0);
        if (fl >= 0) ::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    };
    make_nonblock(started.output);
    make_nonblock(started.errors);

    helper_in_ = fds[1];
    helper_out_ = started.output;
    helper_err_ = started.errors;
    write_buf_.clear();
    write_off_ = 0;
    rx_buf_.clear();
    rx_off_ = 0;
    err_buf_.clear();
    protocol_error_ = false;

    // Handshake goes out first: flush_outgoing() appends queued commands after write_buf_.
    append_frame(write_buf_, 1, kHelloFrame, sizeof(kHelloFrame) - 1);
    running_.store(true, std::memory_order_release);
    log_line(PENGVIN_LOG_INFO, "helper started (pid " + std::to_string(started.pid) + ")");
    return true;
}

void Bridge::close_fds() {
    if (helper_in_ >= 0) ::close(helper_in_);
    if (helper_out_ >= 0) ::close(helper_out_);
    if (helper_err_ >= 0) ::close(helper_err_);
    helper_in_ = helper_out_ = helper_err_ = -1;
}

void Bridge::helper_died(int64_t now_ms) {
    const bool was_running = running_.exchange(false, std::memory_order_acq_rel);
    close_fds();
    write_buf_.clear();
    write_off_ = 0;
    rx_buf_.clear();
    rx_off_ = 0;
    err_buf_.clear();
    protocol_error_ = false;
    {
        std::lock_guard<std::mutex> lk(out_mu_);
        outbox_.clear();
    }
    last_spawn_ms_ = now_ms;
    if (was_running && callbacks_.on_down) callbacks_.on_down("helper_stopped");
}

void Bridge::read_output(bool& eof, bool& hard) {
    if (helper_out_ < 0) return;
    char tmp[16384];
    size_t budget = kReadBudgetPerService;
    while (budget > 0) {
        const ssize_t n = ::read(helper_out_, tmp, sizeof(tmp));
        if (n > 0) {
            rx_buf_.append(tmp, static_cast<size_t>(n));
            budget = static_cast<size_t>(n) >= budget ? 0 : budget - static_cast<size_t>(n);
        } else if (n == 0) {
            eof = true;
            break;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        } else {
            hard = true;
            break;
        }
    }
    // Dispatch complete frames already buffered, even when the pipe just reached EOF/error.
    parse_frames();
}

void Bridge::read_errors() {
    if (helper_err_ < 0) return;
    char tmp[4096];
    for (;;) {
        const ssize_t n = ::read(helper_err_, tmp, sizeof(tmp));
        if (n > 0) {
            err_buf_.append(tmp, static_cast<size_t>(n));
            if (err_buf_.size() > kMaxErrorBufferBytes * 2) err_buf_.clear();
        } else if (n == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        } else {
            break;
        }
    }
    split_error_lines();
}

void Bridge::split_error_lines() {
    size_t pos = 0;
    while ((pos = err_buf_.find('\n')) != std::string::npos) {
        std::string line = err_buf_.substr(0, pos);
        err_buf_.erase(0, pos + 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) log_warn("helper: " + line);
    }
    if (err_buf_.size() > kMaxErrorBufferBytes) err_buf_.clear();
}

void Bridge::parse_frames() {
    for (;;) {
        const size_t avail = rx_buf_.size() - rx_off_;
        if (avail < 5) break;
        const uint8_t* p = reinterpret_cast<const uint8_t*>(rx_buf_.data() + rx_off_);
        const uint32_t len = read_u32_le(p);
        const uint8_t kind = p[4];
        if (len > kMaxFramePayload) {
            log_error("helper frame too large (" + std::to_string(len) +
                      " bytes); restarting helper");
            protocol_error_ = true;
            break;
        }
        if (avail < 5 + static_cast<size_t>(len)) break;
        handle_frame(kind, p + 5, static_cast<size_t>(len));
        rx_off_ += 5 + static_cast<size_t>(len);
        if (protocol_error_) break;
    }
    if (rx_off_ == rx_buf_.size()) {
        rx_buf_.clear();
        rx_off_ = 0;
    } else if (rx_off_ > 65536) {
        rx_buf_.erase(0, rx_off_);
        rx_off_ = 0;
    }
}

void Bridge::handle_frame(uint8_t kind, const uint8_t* payload, size_t len) {
    switch (kind) {
        case 1: {  // JSON
            bool ok = false;
            const JsonValue ev =
                JsonValue::parse(std::string(reinterpret_cast<const char*>(payload), len), &ok);
            if (ok && ev.is_object()) {
                if (callbacks_.on_event) callbacks_.on_event(ev);
            } else {
                log_warn("ignored malformed JSON frame from helper");
            }
            break;
        }
        case 2: {  // voice PCM: f32 LE, 48 kHz mono
            const size_t samples = len / 4;
            if (samples == 0) break;
            pcm_scratch_.resize(samples);
            for (size_t i = 0; i < samples; ++i) {
                pcm_scratch_[i] = read_f32_le(payload + i * 4);
            }
            if (callbacks_.on_pcm) callbacks_.on_pcm(pcm_scratch_.data(), pcm_scratch_.size());
            break;
        }
        case 4: {  // image: [u32 id][u16 w][u16 h][RGBA]
            if (len < 8) {
                log_warn("ignored short image frame from helper");
                break;
            }
            const uint32_t id = read_u32_le(payload);
            const uint16_t width = read_u16_le(payload + 4);
            const uint16_t height = read_u16_le(payload + 6);
            if (width == 0 || height == 0) break;
            const size_t need = 8u + static_cast<size_t>(width) * height * 4u;
            if (len < need) {
                log_warn("ignored truncated image frame from helper");
                break;
            }
            std::vector<uint8_t> rgba(payload + 8, payload + need);
            if (callbacks_.on_image) callbacks_.on_image(id, width, height, std::move(rgba));
            break;
        }
        case 5: {  // animation: [u32 id][u16 w][u16 h][u16 frames][u16 reserved]
            if (len < 12) {
                log_warn("ignored short animation frame from helper");
                break;
            }
            const uint32_t id = read_u32_le(payload);
            const uint16_t width = read_u16_le(payload + 4);
            const uint16_t height = read_u16_le(payload + 6);
            const uint16_t frame_count = read_u16_le(payload + 8);
            if (width == 0 || height == 0) {
                log_warn("ignored animation frame with empty dimensions");
                break;
            }
            if (frame_count == 0 || frame_count > 32) {
                log_warn("ignored animation frame with invalid frame count (" +
                         std::to_string(frame_count) + ")");
                break;
            }
            const uint64_t frame_bytes = static_cast<uint64_t>(width) * height * 4u;
            const uint64_t need =
                12u + 2u * static_cast<uint64_t>(frame_count) +
                static_cast<uint64_t>(frame_count) * frame_bytes;
            if (static_cast<uint64_t>(len) != need) {
                log_warn("ignored malformed animation frame from helper (length mismatch)");
                break;
            }
            std::vector<uint16_t> durations(frame_count);
            for (uint16_t i = 0; i < frame_count; ++i) {
                durations[i] = read_u16_le(payload + 12 + static_cast<size_t>(i) * 2u);
            }
            const uint8_t* px = payload + 12 + static_cast<size_t>(frame_count) * 2u;
            std::vector<uint8_t> rgba(px, px + static_cast<size_t>(frame_count * frame_bytes));
            if (callbacks_.on_animation)
                callbacks_.on_animation(id, width, height, std::move(durations), std::move(rgba));
            break;
        }
        default:
            // Kind 3 (microphone, mod->helper) and unknown kinds are ignored on this side.
            break;
    }
}

void Bridge::collect_outbox() {
    if (write_off_ >= write_buf_.size()) {
        write_buf_.clear();
        write_off_ = 0;
    }
    bool overflow = false;
    {
        std::lock_guard<std::mutex> lk(out_mu_);
        if (outbox_.empty()) return;
        if (write_buf_.size() - write_off_ + outbox_.size() > kMaxWriteBufferBytes) {
            overflow = true;
        } else {
            write_buf_ += outbox_;
        }
        outbox_.clear();
    }
    if (overflow) log_warn("outgoing helper queue full; dropping commands");
}

void Bridge::flush_outgoing(bool& dead) {
    collect_outbox();
    if (helper_in_ < 0) return;
    while (write_off_ < write_buf_.size()) {
        const ssize_t n = ::send(helper_in_, write_buf_.data() + write_off_,
                                 write_buf_.size() - write_off_, MSG_NOSIGNAL);
        if (n > 0) {
            write_off_ += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        } else if (n == 0) {
            return;
        } else {
            dead = true;
            return;
        }
    }
    write_buf_.clear();
    write_off_ = 0;
}

void Bridge::service(int64_t now_ms, int poll_timeout_ms) {
    if (shutting_down_.load(std::memory_order_acquire)) return;

    if (respawn_requested_.exchange(false, std::memory_order_acq_rel)) {
        if (!running_.load(std::memory_order_acquire)) last_spawn_ms_ = 0;
    }

    if (!running_.load(std::memory_order_acquire)) {
        if (last_spawn_ms_ != 0 && now_ms - last_spawn_ms_ < kRespawnBackoffMs) return;
        last_spawn_ms_ = now_ms;
        if (!spawn_helper()) {
            if (callbacks_.on_down) callbacks_.on_down("helper_failed");
            return;
        }
    }

    collect_outbox();

    pollfd pfds[3];
    nfds_t nfds = 0;
    int idx_out = -1;
    int idx_err = -1;
    int idx_in = -1;
    if (helper_out_ >= 0) {
        idx_out = static_cast<int>(nfds);
        pfds[nfds++] = pollfd{helper_out_, POLLIN, 0};
    }
    if (helper_err_ >= 0) {
        idx_err = static_cast<int>(nfds);
        pfds[nfds++] = pollfd{helper_err_, POLLIN, 0};
    }
    if (helper_in_ >= 0 && write_off_ < write_buf_.size()) {
        idx_in = static_cast<int>(nfds);
        pfds[nfds++] = pollfd{helper_in_, POLLOUT, 0};
    }

    int pr = 0;
    if (nfds > 0) {
        pr = ::poll(pfds, nfds, poll_timeout_ms);
        if (pr < 0 && errno == EINTR) pr = 0;
    }

    bool dead = false;
    if (pr > 0) {
        if (idx_out >= 0 && (pfds[idx_out].revents & (POLLIN | POLLHUP | POLLERR))) {
            bool eof = false;
            bool hard = false;
            read_output(eof, hard);
            if (eof || hard) dead = true;
        }
        if (idx_err >= 0 && (pfds[idx_err].revents & (POLLIN | POLLHUP | POLLERR))) {
            read_errors();
        }
        if (idx_in >= 0 && (pfds[idx_in].revents & (POLLOUT | POLLERR | POLLHUP))) {
            bool wdead = false;
            flush_outgoing(wdead);
            if (wdead) dead = true;
        }
    }
    if (protocol_error_) dead = true;

    if (!dead) {
        // Flush anything queued after poll (for example a command sent from an event callback).
        bool wdead = false;
        flush_outgoing(wdead);
        if (wdead) dead = true;
    }

    if (dead) helper_died(now_ms);
}

bool Bridge::send_json(const std::string& json) {
    if (json.empty() || shutting_down_.load(std::memory_order_acquire)) return false;
    if (json.size() > kMaxOutgoingFramePayload) {
        log_warn("outgoing JSON command too large; dropped");
        return false;
    }
    std::string frame;
    frame.reserve(5 + json.size());
    append_frame(frame, 1, json.data(), json.size());
    bool dropped = false;
    {
        std::lock_guard<std::mutex> lk(out_mu_);
        if (outbox_.size() + frame.size() > kMaxOutboxBytes) {
            dropped = true;
        } else {
            outbox_ += frame;
        }
    }
    if (dropped) log_warn("outgoing helper queue full; command dropped");
    return !dropped;
}

bool Bridge::send_pcm(const float* samples, size_t count) {
    if (!samples || count == 0 || shutting_down_.load(std::memory_order_acquire)) return false;
    const size_t max_samples = kMaxOutgoingFramePayload / 4;
    if (count > max_samples) count = max_samples;
    std::string frame;
    frame.reserve(5 + count * 4);
    append_u32_le(frame, static_cast<uint32_t>(count * 4));
    frame.push_back(static_cast<char>(3));
    const size_t base = frame.size();
    frame.resize(base + count * 4);
    for (size_t i = 0; i < count; ++i) {
        write_f32_le(&frame[base + i * 4], samples[i]);
    }
    bool dropped = false;
    {
        std::lock_guard<std::mutex> lk(out_mu_);
        if (outbox_.size() + frame.size() > kMaxOutboxBytes) {
            dropped = true;
        } else {
            outbox_ += frame;
        }
    }
    if (dropped) log_warn("outgoing helper queue full; PCM frame dropped");
    return !dropped;
}

void Bridge::shutdown() {
    shutting_down_.store(true, std::memory_order_release);
    close_fds();
    running_.store(false, std::memory_order_release);
    write_buf_.clear();
    write_off_ = 0;
    rx_buf_.clear();
    rx_off_ = 0;
    err_buf_.clear();
    protocol_error_ = false;
    std::lock_guard<std::mutex> lk(out_mu_);
    outbox_.clear();
}

}  // namespace vicord
