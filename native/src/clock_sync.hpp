#pragma once

// Clock-domain bridge between the helper's call events and the native UI.
//
// protocol.md defines `call.started_at` as Unix epoch milliseconds (the helper records when the
// call connected). The native UI's `now_ms` is a monotonic steady-clock value, so comparing the
// two directly made `now - started_at` negative and the call timer stuck at 00:00. Before the
// mod passes a `call` event to Ui::apply_event it converts `started_at` into the local monotonic
// clock domain: `local_now_ms - (unix_now_ms - started_at)`.

#include <cstdint>

#include "json.hpp"

namespace vicord {

// Returns true when the event's `started_at` was converted. Pure so it can be unit-tested
// without a game or helper. Non-connected / idle events and zero timestamps are left untouched.
inline bool normalize_call_event_clock(JsonValue& ev, int64_t local_now_ms, int64_t unix_now_ms) {
    if (ev.type != JsonValue::Type::Object) return false;
    if (ev.str("state") != "connected") return false;
    const int64_t started_at = static_cast<int64_t>(ev.integer("started_at", 0));
    if (started_at <= 0) return false;
    int64_t elapsed = unix_now_ms - started_at;
    if (elapsed < 0) elapsed = 0;
    int64_t local_started = local_now_ms - elapsed;
    if (local_started <= 0) local_started = 1;  // format_timer treats <= 0 as "no timer"
    for (auto& kv : ev.object) {
        if (kv.first == "started_at") {
            kv.second.type = JsonValue::Type::Number;
            kv.second.number = static_cast<double>(local_started);
            return true;
        }
    }
    return false;
}

}  // namespace vicord
