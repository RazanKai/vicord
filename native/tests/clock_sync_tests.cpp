// Offline tests for the helper -> UI clock-domain bridge (AC24).
// The helper sends call.started_at as Unix epoch ms; the native UI renders with monotonic
// steady-clock ms. Without conversion the call timer stays stuck at 00:00 in real calls.

#include <cstdint>
#include <cstdio>
#include <string>

#include "clock_sync.hpp"
#include "json.hpp"

using namespace vicord;

static int g_failed = 0;
static int g_checks = 0;

#define CHECK(cond)                                                                        \
    do {                                                                                   \
        ++g_checks;                                                                        \
        if (!(cond)) {                                                                     \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            ++g_failed;                                                                    \
        }                                                                                  \
    } while (0)

static JsonValue parse(const std::string& json) {
    bool ok = false;
    JsonValue v = JsonValue::parse(json, &ok);
    CHECK(ok);
    return v;
}

static std::string call_event(const char* state, long long started_at) {
    return std::string("{\"t\":\"call\",\"state\":\"") + state +
           "\",\"kind\":\"dm\",\"id\":\"c1\",\"title\":\"Alex\",\"subtitle\":\"Voice call\","
           "\"guild\":\"\",\"channel\":\"\",\"participants\":[],\"started_at\":" +
           std::to_string(started_at) + ",\"muted\":false,\"privacy_code\":\"\"}";
}

int main() {
    const int64_t unix_now = 1798590065000LL;  // helper wall clock (Unix epoch ms)
    const int64_t local_now = 500000LL;        // steady_clock ms since boot
    const int64_t connected_at = unix_now - 65000;  // connected 65 s ago

    // Connected call: started_at is converted into the monotonic UI clock domain.
    {
        JsonValue ev = parse(call_event("connected", connected_at));
        CHECK(normalize_call_event_clock(ev, local_now, unix_now));
        CHECK(ev.integer("started_at", 0) == local_now - 65000);
        CHECK(ev.str("t") == "call");
        CHECK(ev.str("state") == "connected");
    }

    // A fresh connection starts at ~0 s elapsed (local start == local now).
    {
        JsonValue ev = parse(call_event("connected", unix_now));
        CHECK(normalize_call_event_clock(ev, local_now, unix_now));
        CHECK(ev.integer("started_at", 0) == local_now);
    }

    // Repeated call events (mute toggle, participant updates) keep the same local start even as
    // both clocks advance, so the timer does not jump or restart.
    {
        JsonValue a = parse(call_event("connected", connected_at));
        JsonValue b = parse(call_event("connected", connected_at));
        CHECK(normalize_call_event_clock(a, local_now, unix_now));
        CHECK(normalize_call_event_clock(b, local_now + 7000, unix_now + 7000));
        CHECK(a.integer("started_at", 0) == b.integer("started_at", 0));
        CHECK(b.integer("started_at", 0) == local_now - 65000);
    }

    // A timestamp ahead of the helper wall clock (clock skew) clamps elapsed to 0.
    {
        JsonValue ev = parse(call_event("connected", unix_now + 5000));
        CHECK(normalize_call_event_clock(ev, local_now, unix_now));
        CHECK(ev.integer("started_at", 0) == local_now);
    }

    // Very long elapsed clamps the local start to >= 1 (format_timer only displays > 0).
    {
        JsonValue ev = parse(call_event("connected", unix_now - 999999999LL));
        CHECK(normalize_call_event_clock(ev, local_now, unix_now));
        CHECK(ev.integer("started_at", 0) == 1);
    }

    // Non-connected states (ringing/connecting/idle) and started_at=0 are untouched.
    {
        JsonValue ringing = parse(call_event("ringing_out", 0));
        CHECK(!normalize_call_event_clock(ringing, local_now, unix_now));
        CHECK(ringing.integer("started_at", 0) == 0);

        JsonValue connecting = parse(call_event("connecting", connected_at));
        CHECK(!normalize_call_event_clock(connecting, local_now, unix_now));
        CHECK(connecting.integer("started_at", 0) == connected_at);

        JsonValue idle = parse(call_event("idle", 0));
        CHECK(!normalize_call_event_clock(idle, local_now, unix_now));
        CHECK(idle.integer("started_at", 0) == 0);

        JsonValue connected_zero = parse(call_event("connected", 0));
        CHECK(!normalize_call_event_clock(connected_zero, local_now, unix_now));
        CHECK(connected_zero.integer("started_at", 0) == 0);
    }

    // Missing started_at member is ignored safely.
    {
        JsonValue ev = parse("{\"t\":\"call\",\"state\":\"connected\"}");
        CHECK(!normalize_call_event_clock(ev, local_now, unix_now));
        CHECK(!ev.has("started_at"));
    }

    if (g_failed) {
        std::fprintf(stderr, "clock_sync_tests: %d/%d checks failed\n", g_failed, g_checks);
        return 1;
    }
    std::printf("clock_sync_tests: %d checks passed\n", g_checks);
    return 0;
}
