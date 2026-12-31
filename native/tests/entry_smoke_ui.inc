// Included inside main() in entry_smoke.cpp. Drives the demo UI through the phone callbacks.
//
// UI controls (from native/src/ui.cpp):
//   Home:   home_col_=1, home_sel_=0 is the Friends pill; DOWN -> first DM; ACCEPT opens it.
//   Chat:   typing is active immediately; Enter sends; SECOND starts a DM/group call.
//           Tab cycles focus [Back, Call, Messages, Plus, Input, Kbd, Emoji, Send]; from Back
//           UP enters the call bar on Mute; RIGHT picks Hang up; ACCEPT confirms.
//   Incoming card: FIRST = Answer, SECOND = Decline.
//   Guild:  rail LEFT, DOWN to a server, ACCEPT opens it; ACCEPT on a text channel opens it,
//           on a voice channel joins it; BACK returns.
//
// The demo helper's own timeline (helper started just before entry): at +3 s it posts a DM from
// Sam (notify dm + unread), at +6 s an incoming call from Alex only while idle, at +9 s a
// @mention from Mia in #general. We keep the first call active past +6 s so the timed call is
// skipped, let the +9 s mention fire before the explicit incoming-call tests, and take fresh
// toast/chime baselines after that.

    auto toast_total = [&]() {
        std::lock_guard<std::mutex> lk(fake.mu);
        return static_cast<int>(fake.toasts.size());
    };
    auto toasts_copy = [&]() { return fake.toasts_copy(); };
    auto mark_history = [&]() {
        std::lock_guard<std::mutex> lk(fake.mu);
        return fake.mark_history;
    };
    auto mark_was_set_after = [&](size_t before) {
        auto h = mark_history();
        for (size_t i = before; i < h.size(); ++i)
            if ((h[i] & PENGVIN_PHONE_APP_MARK) != 0) return true;
        return false;
    };
    auto inject_demo = [&](const std::string& json) { return fake.inject_json(json); };
    auto count_cmd = [&](const std::function<bool(const vicord::JsonValue&)>& pred) {
        std::lock_guard<std::mutex> lk(fake.mu);
        int n = 0;
        for (const auto& js : fake.mod_commands) {
            bool ok = false;
            vicord::JsonValue v = vicord::JsonValue::parse(js, &ok);
            if (ok && v.is_object() && pred(v)) ++n;
        }
        return n;
    };
    auto open_dms_count = [&]() {
        return count_cmd([](const vicord::JsonValue& v) {
            return v.str("t") == "open" && v.str("view") == "dms";
        });
    };
    auto elapsed_ms = [&]() { return now_ms() - test_start_ms; };
    auto sleep_until_elapsed = [&](int64_t at_ms) {
        while (elapsed_ms() < at_ms) sleep_ms(10);
    };
    auto wait_for_toast_text = [&](const std::string& text, int timeout_ms,
                                   uint32_t* duration_out = nullptr) {
        return wait_until([&] { return count_toasts(fake, text, duration_out) >= 1; }, timeout_ms);
    };
    auto set_phone_away = [&](bool away) {
        std::lock_guard<std::mutex> lk(fake.mu);
        if (away) {
            fake.phone_flags = 0;
            fake.phone_open_app = 0;
            fake.phone_app_open = false;
        } else {
            fake.phone_flags = PENGVIN_PHONE_STATE_HOME | PENGVIN_PHONE_STATE_FREE;
            fake.phone_open_app = fake.app_id;
            fake.phone_app_open = true;
        }
    };
    auto prompt_active = [&]() {
        std::lock_guard<std::mutex> lk(fake.mu);
        return fake.active_prompt_handle != 0;
    };
    auto wait_prompt_active = [&](int timeout_ms) {
        const int64_t deadline = now_ms() + timeout_ms;
        while (now_ms() < deadline) {
            mh.tick();
            if (prompt_active()) return true;
            sleep_ms(20);
        }
        mh.tick();
        return prompt_active();
    };
    auto prompt_texts_contain = [&](const std::string& needle) {
        std::lock_guard<std::mutex> lk(fake.mu);
        for (const auto& t : fake.prompt_texts)
            if (t == needle) return true;
        return false;
    };

    // --- AC3/AC4: startup unread count sets the tile dot via phone.mark(MARK) -------------
    CHECK(wait_until([&] { return mark_was_set_after(0); }, 2500));

    // --- AC3: wait for the UI to reach Home with the demo data loaded ----------------------
    {
        const bool reached_home = wait_until([&] {
            return fake.has_command([](const vicord::JsonValue& v) {
                const std::string t = v.str("t");
                return (t == "open" && v.str("view") == "dms") || t == "refresh";
            });
        }, 5000);
        CHECK(reached_home);
        sleep_ms(400);  // demo helper's dms_home snapshot is local and immediate
        int blurple = 0;
        const bool ok = wait_until([&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return screen_has_blurple(fake.screen, &blurple) &&
                   screen_unique_colors(fake.screen) >= 8;
        }, 2000);
        CHECK(ok);
        std::printf("entry_smoke: home-with-data blurple pixels = %d\n", blurple);
    }

    // --- AC3/AC4: open the first demo DM (Alex), mark read, type with the keyboard, send ---
    mh.press(PENGVIN_PHONE_DOWN);    // Friends pill -> first DM row (Alex)
    mh.press(PENGVIN_PHONE_ACCEPT);  // open the DM conversation
    CHECK(fake.wait_command([](const vicord::JsonValue& v) {
        return v.str("t") == "open" && v.str("view") == "channel" && !v.str("id").empty();
    }, 3000));
    std::string dm_id;
    for (const auto& js : fake.commands()) {
        bool ok = false;
        vicord::JsonValue v = vicord::JsonValue::parse(js, &ok);
        if (ok && v.str("t") == "open" && v.str("view") == "channel") dm_id = v.str("id");
    }
    CHECK(!dm_id.empty());
    CHECK(fake.wait_command([&](const vicord::JsonValue& v) {
        return v.str("t") == "mark_read" && v.str("channel") == dm_id;
    }, 2000));
    CHECK(wait_until([&] {
        std::lock_guard<std::mutex> lk(fake.mu);
        return fake.want_text && fake.focus;
    }, 2500));
    sleep_ms(250);  // channel snapshot paints the chat

    {
        int paints_before = 0;
        {
            std::lock_guard<std::mutex> lk(fake.mu);
            paints_before = fake.paint_count;
        }
        mh.type_text("hello from vicord test");
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.paint_count > paints_before;
        }, 1500));
        mh.press_key(PENGVIN_VK_RETURN);
    }
    CHECK(fake.wait_command([&](const vicord::JsonValue& v) {
        return v.str("t") == "send" && v.str("channel") == dm_id &&
               v.str("text") == "hello from vicord test";
    }, 3000));
    sleep_ms(250);  // demo helper echoes the sent message into the open chat

    // --- AC5: outgoing DM call (SECOND), PCM stream; the demo's +3 s Sam DM arrives mid-call -
    int64_t call_start_ms = 0;
    {
        size_t opens_before = 0;
        {
            std::lock_guard<std::mutex> lk(fake.mu);
            opens_before = static_cast<size_t>(fake.stream_open_calls);
        }
        mh.press(PENGVIN_PHONE_SECOND);  // Y / Tab-style call shortcut in a DM chat
        CHECK(fake.wait_command([&](const vicord::JsonValue& v) {
            return v.str("t") == "call_start" && v.str("channel") == dm_id;
        }, 3000));
        call_start_ms = elapsed_ms();
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.stream_open_calls > static_cast<int>(opens_before) &&
                   fake.stream_total_written > 0;
        }, 8000));
        {
            std::lock_guard<std::mutex> lk(fake.mu);
            CHECK(fake.stream_open_calls >= 1);
            CHECK(fake.stream_total_written > 0);
            bool any_open = false;
            for (const auto& kv : fake.streams) {
                if (kv.second.open) {
                    any_open = true;
                    CHECK(kv.second.rate == 48000);
                    CHECK(kv.second.channels == 2);
                }
            }
            CHECK(any_open);
            // AC27 (revised): outgoing calls use the title's real call UI in DIALS mode (the
            // actual in-game call toast/pill with timer), not the incoming ring mode.
            CHECK(fake.game_calls.size() == 1);
            CHECK(fake.calls_start_calls == 1);
            CHECK(fake.game_calls[0].flags == PENGVIN_CALL_DIALS);
            CHECK(fake.game_calls[0].name == "Alex");
            CHECK(fake.game_calls[0].on_news != nullptr && fake.game_calls[0].user != 0);
        }

        // AC4/AC8: the demo's timed DM from Sam (at helper +3 s) raises one toast with
        // "Sam: are you coming online tonight? :video_game:" + the chime, while the call stays live.
        {
            // The toast may already have arrived while we waited for the call to connect, so
            // check absolute counts: this is the first notification of the session.
            const std::string dm_toast = "Sam: are you coming online tonight? :video_game:";
            const bool got = wait_for_toast_text(dm_toast, 5000);
            if (!got) {
                std::fprintf(stderr, "entry_smoke: toasts seen so far:\n");
                for (const auto& t : toasts_copy()) {
                    std::fprintf(stderr, "  [%ums] '%s'\n", t.second, t.first.c_str());
                }
            }
            CHECK(got);
            if (got) {
                uint32_t dur = 0;
                CHECK(count_toasts(fake, dm_toast, &dur) == 1);
                CHECK(dur >= 2500 && dur <= 8000);
                // The outgoing call uses the native title call UI (no synthesized message-style
                // call toast); this DM is the only toast and the only chime.
                CHECK(count_toasts(fake, "Calling Alex…") == 0);
                CHECK(toast_total() == 1);
                CHECK(count_chime_plays(fake) == 1);
                std::lock_guard<std::mutex> lk(fake.mu);
                CHECK(!fake.audio_plays.empty());
                bool slot7 = false;
                for (const auto& p : fake.audio_plays) {
                    if (p.slot == 7 && p.rate == 48000 && p.channels == 1) slot7 = true;
                }
                CHECK(slot7);
            }
        }

        // Focus the call bar: 4x Tab from the composer input reaches Back, then UP enters the
        // call bar on Mute (ACCEPT toggles mute).
        for (int i = 0; i < 4; ++i) mh.press_key(PENGVIN_VK_TAB);
        mh.press(PENGVIN_PHONE_UP);
        mh.press(PENGVIN_PHONE_ACCEPT);  // mute
        CHECK(fake.wait_command([](const vicord::JsonValue& v) {
            return v.str("t") == "mute" && v.has("muted") && v.flag("muted", false);
        }, 2000));
        mh.press(PENGVIN_PHONE_ACCEPT);  // unmute
        CHECK(fake.wait_command([](const vicord::JsonValue& v) {
            return v.str("t") == "mute" && v.has("muted") && !v.flag("muted", true);
        }, 2000));

        // AC24: the call bar timer ticks while connected. The helper reports started_at as Unix
        // epoch ms and the mod converts it to its monotonic UI clock before rendering.
        std::vector<uint8_t> timer_before;
        {
            std::lock_guard<std::mutex> lk(fake.mu);
            timer_before = fake.screen;
        }
        const int timer_green = screen_region_green(timer_before, 320, 10, 410, 55);
        CHECK(timer_green > 0);  // connected state shows the green timer text

        // Keep the call active past the demo's +6 s mark so its timed incoming-call preview
        // (which only fires while idle) is skipped.
        sleep_until_elapsed(6600);
        std::vector<uint8_t> timer_after;
        {
            std::lock_guard<std::mutex> lk(fake.mu);
            timer_after = fake.screen;
        }
        CHECK(screen_region_diff(timer_before, timer_after, 320, 10, 410, 55) > 0);

        const int closes_before = [&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.stream_close_calls;
        }();
        const int ends_before_outgoing = [&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.calls_end_calls;
        }();
        // RIGHT picks the red hang-up button, ACCEPT hangs up; the mod closes the audio stream
        // when the helper reports the call idle and takes the title DIALS call back via calls.end.
        mh.press(PENGVIN_PHONE_RIGHT);
        mh.press(PENGVIN_PHONE_ACCEPT);
        CHECK(fake.wait_command([](const vicord::JsonValue& v) {
            return v.str("t") == "call_hangup";
        }, 2000));
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            if (fake.stream_close_calls <= closes_before) return false;
            for (const auto& kv : fake.streams)
                if (kv.second.open) return false;
            return true;
        }, 4000));
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.calls_end_calls > ends_before_outgoing;
        }, 3000));
    }
    std::printf("entry_smoke: first call started at %lld ms, ended before %lld ms\n",
                static_cast<long long>(call_start_ms), static_cast<long long>(elapsed_ms()));

    // --- AC8: the demo's +9 s server @mention raises the exact mention toast + chime -------
    {
        const std::string mention_toast =
            "Mia mentioned you in #general: **Nazar** can you join the raid at 8? @Nazar";
        const int toasts_before = toast_total();
        const int chimes_before = count_chime_plays(fake);
        const bool got = wait_until([&] {
            return count_toasts(fake, mention_toast) == 1 &&
                   count_chime_plays(fake) == chimes_before + 1;
        }, 8000);
        if (!got) {
            std::fprintf(stderr, "entry_smoke: toasts seen so far:\n");
            for (const auto& t : toasts_copy()) {
                std::fprintf(stderr, "  [%ums] '%s'\n", t.second, t.first.c_str());
            }
        }
        CHECK(got);
        if (got) {
            uint32_t dur = 0;
            CHECK(count_toasts(fake, mention_toast, &dur) == 1);
            CHECK(dur >= 2500 && dur <= 8000);
            CHECK(toast_total() == toasts_before + 1);  // exactly one toast for the mention
            std::lock_guard<std::mutex> lk(fake.mu);
            bool slot7 = false;
            int slot7_plays = 0;
            for (const auto& p : fake.audio_plays) {
                if (p.slot == 7 && p.rate == 48000 && p.channels == 1) {
                    slot7 = true;
                    ++slot7_plays;
                }
            }
            CHECK(slot7);
            CHECK(slot7_plays >= 2);
        }
    }
    // Let the demo's timed previews finish before taking fresh toast/chime baselines.
    sleep_until_elapsed(10200);

    // --- AC7: incoming DM call starts the title's own incoming call (calls API, ABI 1.9) ----
    // With host->calls.start succeeding, the mod rings the title's native incoming-call UI
    // (name + caller picture + on_news) and suppresses the fallback toast/chime (the title's
    // ringtone owns the ring). Title call news is synced to the helper: ANSWERED -> call_answer,
    // HUNG_UP -> call_hangup. Outgoing calls use calls.start in DIALS mode (id 1 above, now ended).
    CHECK(fake.game_call_count() == 1);  // only the outgoing DIALS call above
    {
        const int toasts_before = toast_total();
        const int chimes_before = count_chime_plays(fake);
        const size_t marks_before = mark_history().size();
        const size_t gc_before = fake.game_call_count();
        const int starts_before = [&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.calls_start_calls;
        }();
        CHECK(inject_demo("{\"t\":\"demo_incoming\",\"kind\":\"dm\"}"));
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.game_calls.size() == gc_before + 1 &&
                   fake.calls_start_calls == starts_before + 1;
        }, 4000));
        FakeHost::GameCall gc;
        CHECK(fake.last_game_call(gc));
        const uint32_t dm_call_id = gc.id;
        CHECK(gc.id != 0);
        CHECK(gc.flags == 0);  // rings on the title incoming-call UI (not DIALS)
        CHECK(gc.name == "Alex");
        CHECK(gc.on_news != nullptr && gc.user != 0);
        CHECK(gc.picture_width == 48 && gc.picture_height == 48);
        CHECK(gc.picture.size() == 48u * 48u * 4u);
        sleep_ms(500);  // let the helper's call + notify frames settle
        // Native game call UI owns the ring: no fallback toast, no chime, no tile-dot change.
        CHECK(toast_total() == toasts_before);
        CHECK(count_chime_plays(fake) == chimes_before);
        CHECK(count_toasts(fake, "Alex is calling you") == 0);
        CHECK(mark_history().size() == marks_before);

        // Title call answered (on_news ANSWERED) -> call_answer; helper connects; audio stream
        // opens; the game call stays active (answered on the title UI, not in Vicord).
        const int opens_before = [&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.stream_open_calls;
        }();
        CHECK(fake.fire_call_news(dm_call_id, PENGVIN_CALL_ANSWERED));
        CHECK(fake.wait_command([](const vicord::JsonValue& v) {
            return v.str("t") == "call_answer";
        }, 2000));
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.stream_open_calls > opens_before && fake.stream_total_written > 0;
        }, 7000));
        {
            std::lock_guard<std::mutex> lk(fake.mu);
            CHECK(!fake.game_calls.back().ended);  // answered on title UI: game call kept
            bool ended = false;
            for (const auto& c : fake.game_calls)
                if (c.id == dm_call_id) ended = c.ended;
            CHECK(!ended);
        }
        // Incoming calls keep the title's own in-game call notification; no extra synthesized
        // call toast is pushed when answering.
        CHECK(toast_total() == toasts_before);
        // Title call hung up (on_news HUNG_UP) -> call_hangup; helper idle closes the stream.
        const int closes_before = [&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.stream_close_calls;
        }();
        CHECK(fake.fire_call_news(dm_call_id, PENGVIN_CALL_HUNG_UP));
        CHECK(fake.wait_command([](const vicord::JsonValue& v) {
            return v.str("t") == "call_hangup";
        }, 2000));
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            if (fake.stream_close_calls <= closes_before) return false;
            for (const auto& kv : fake.streams)
                if (kv.second.open) return false;
            return true;
        }, 4000));
        sleep_ms(150);
    }

    // --- AC26: handsfree — Y ends only the title call UI, Discord call keeps running ---------
    {
        const size_t gc_before = [&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.game_calls.size();
        }();
        inject_demo("{\"t\":\"demo_incoming\",\"kind\":\"dm\"}");
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.game_calls.size() == gc_before + 1;
        }, 4000));
        FakeHost::GameCall gc;
        CHECK(fake.last_game_call(gc));
        const uint32_t hf_call_id = gc.id;
        sleep_ms(150);
        // AC26 prompt: an unanswered incoming ring has no handsfree option, so no native game
        // prompt may be created even with the phone away.
        set_phone_away(true);
        mh.tick();
        {
            std::lock_guard<std::mutex> lk(fake.mu);
            CHECK(fake.active_prompt_handle == 0);
            CHECK(fake.prompt_begin_calls == 0);
        }
        const int opens_before = [&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.stream_open_calls;
        }();
        CHECK(fake.fire_call_news(hf_call_id, PENGVIN_CALL_ANSWERED));
        CHECK(fake.wait_command([](const vicord::JsonValue& v) {
            return v.str("t") == "call_answer";
        }, 2000));
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.stream_open_calls > opens_before && fake.stream_total_written > 0;
        }, 7000));
        // AC26 prompt: once answered with the phone away, the game's own prompt manager gets a
        // second native prompt button (INPUT_FRONTEND_Y = controller Y / keyboard Tab) with the
        // plain label "Handsfree". It waits for the actual title call toast (in this fake host the
        // notification feed is unavailable, so the 1.2 s detection fallback applies) and never
        // appears before the toast/answered call.
        mh.tick();
        {
            std::lock_guard<std::mutex> lk(fake.mu);
            CHECK(fake.active_prompt_handle == 0);
        }
        CHECK(wait_prompt_active(2500));
        {
            std::lock_guard<std::mutex> lk(fake.mu);
            CHECK(fake.active_prompt_handle != 0);
            CHECK(fake.prompt_begin_calls >= 1);
            CHECK(fake.prompt_delete_calls == 0);
            CHECK(fake.last_prompt_control_action == 0x7C0162C0u);  // INPUT_FRONTEND_Y
            CHECK(fake.prompt_lookup_calls >= 1);
            CHECK(fake.prompt_set_text_calls >= 1);
            CHECK(fake.prompt_lock_calls == fake.prompt_unlock_calls);
            CHECK(fake.prompt_valid_calls == 0);  // created in this tick; validity polled next
        }
        CHECK(prompt_texts_contain("Handsfree"));
        // The prompt is removed while the phone is open (the title call toast is not the active
        // context there), then recreated when the phone is put away again.
        const int begins_before_phone = [&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.prompt_begin_calls;
        }();
        const int deletes_before_phone = [&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.prompt_delete_calls;
        }();
        set_phone_away(false);
        mh.tick();
        {
            std::lock_guard<std::mutex> lk(fake.mu);
            CHECK(fake.active_prompt_handle == 0);
            CHECK(fake.prompt_delete_calls == deletes_before_phone + 1);
        }
        set_phone_away(true);
        mh.tick();
        {
            std::lock_guard<std::mutex> lk(fake.mu);
            CHECK(fake.active_prompt_handle != 0);
            CHECK(fake.prompt_begin_calls > begins_before_phone);
        }
        const int toasts_before_hf = toast_total();
        const int ends_before = [&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.calls_end_calls;
        }();
        const int hangup_cmds_before = count_cmd([](const vicord::JsonValue& v) {
            return v.str("t") == "call_hangup";
        });
        pengvin_pad_t pad{};
        pad.buttons = PENGVIN_PAD_Y;
        CHECK(mh.gamepad(0, true, &pad) == PENGVIN_PAD_Y);  // consumed: handsfree
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.calls_end_calls > ends_before;
        }, 2000));
        {
            auto ends = fake.game_call_end_ids();
            bool found = false;
            for (uint32_t id : ends)
                if (id == hf_call_id) found = true;
            CHECK(found);
        }
        pad.buttons = 0;
        CHECK(mh.gamepad(0, true, &pad) == 0);  // release is not consumed
        // Handsfree deletes the native prompt on the next tick and it stays gone.
        const int deletes_before_hf_tick = [&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.prompt_delete_calls;
        }();
        mh.tick();
        {
            std::lock_guard<std::mutex> lk(fake.mu);
            CHECK(fake.active_prompt_handle == 0);
            CHECK(fake.prompt_delete_calls > deletes_before_hf_tick);
        }
        sleep_ms(350);
        mh.tick();
        CHECK(!prompt_active());
        // Only the title call screen ended: no call_hangup was sent, helper audio keeps going.
        CHECK(count_cmd([](const vicord::JsonValue& v) {
            return v.str("t") == "call_hangup";
        }) == hangup_cmds_before);
        {
            std::lock_guard<std::mutex> lk(fake.mu);
            bool any_open = false;
            for (const auto& kv : fake.streams)
                if (kv.second.open) any_open = true;
            CHECK(any_open);
            CHECK(fake.stream_open_calls > opens_before);
        }
        // Handsfree is silent: no extra toast/UI of our own (the title call screen just closes).
        CHECK(toast_total() == toasts_before_hf);
        // Hang up from Vicord's call bar: chat focus is still on Back from earlier, so UP
        // enters the call bar on Mute; RIGHT picks Hang up (the Handsfree button is gone).
        mh.press(PENGVIN_PHONE_UP);
        mh.press(PENGVIN_PHONE_RIGHT);
        const int closes_before = [&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.stream_close_calls;
        }();
        mh.press(PENGVIN_PHONE_ACCEPT);
        CHECK(fake.wait_command([](const vicord::JsonValue& v) {
            return v.str("t") == "call_hangup";
        }, 2000));
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            if (fake.stream_close_calls <= closes_before) return false;
            for (const auto& kv : fake.streams)
                if (kv.second.open) return false;
            return true;
        }, 4000));
        set_phone_away(false);
        sleep_ms(150);
    }

    // --- AC7: calls.start refused -> fallback "Alex is calling you" toast + chime ------------
    {
        {
            std::lock_guard<std::mutex> lk(fake.mu);
            fake.calls_start_refused = true;
        }
        const int toasts_before = toast_total();
        const int chimes_before = count_chime_plays(fake);
        const int dm_count_before = count_toasts(fake, "Alex is calling you");
        const size_t game_calls_before = fake.game_call_count();
        inject_demo("{\"t\":\"demo_incoming\",\"kind\":\"dm\"}");
        CHECK(wait_until([&] {
            return count_toasts(fake, "Alex is calling you") == dm_count_before + 1 &&
                   count_chime_plays(fake) == chimes_before + 1;
        }, 4000));
        {
            uint32_t dur = 0;
            CHECK(count_toasts(fake, "Alex is calling you", &dur) == 1);
            CHECK(dur >= 2500 && dur <= 8000);
            CHECK(toast_total() == toasts_before + 1);
            CHECK(count_chime_plays(fake) == chimes_before + 1);
            std::lock_guard<std::mutex> lk(fake.mu);
            bool slot7 = false;
            for (const auto& p : fake.audio_plays) {
                if (p.slot == 7 && p.rate == 48000 && p.channels == 1) slot7 = true;
            }
            CHECK(slot7);
            CHECK(fake.game_calls.size() == game_calls_before);  // refused: no game call added
        }
        sleep_ms(150);
        // Decline in the in-app card -> call_decline; helper idle; never connects.
        mh.press(PENGVIN_PHONE_SECOND);
        CHECK(fake.wait_command([](const vicord::JsonValue& v) {
            return v.str("t") == "call_decline";
        }, 2000));
        sleep_ms(300);
        {
            std::lock_guard<std::mutex> lk(fake.mu);
            fake.calls_start_refused = false;
        }
    }

    // --- AC7: title DECLINED news; in-app decline of a native call ends the game call -------
    {
        // Third incoming DM call (calls.start succeeds): the title declines via on_news.
        const size_t gc_before = fake.game_call_count();
        inject_demo("{\"t\":\"demo_incoming\",\"kind\":\"dm\"}");
        CHECK(wait_until([&] { return fake.game_call_count() == gc_before + 1; }, 4000));
        FakeHost::GameCall gc;
        CHECK(fake.last_game_call(gc));
        const uint32_t id3 = gc.id;
        const int ends_before_declined = [&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.calls_end_calls;
        }();
        sleep_ms(150);
        CHECK(fake.fire_call_news(id3, PENGVIN_CALL_DECLINED));
        CHECK(fake.wait_command([](const vicord::JsonValue& v) {
            return v.str("t") == "call_decline";
        }, 2000));
        sleep_ms(200);
        {
            // Title already declined it: the mod must not call calls.end for this call.
            std::lock_guard<std::mutex> lk(fake.mu);
            CHECK(fake.calls_end_calls == ends_before_declined);
        }

        // Incoming group call: native game call uses the group name + group icon picture; no
        // fallback toast/chime; declining in the in-app card makes the helper go idle, which
        // takes the native game call back via calls.end.
        const int toasts_before = toast_total();
        const int chimes_before = count_chime_plays(fake);
        const int ends_before = [&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.calls_end_calls;
        }();
        const size_t gc_before_group = fake.game_call_count();
        inject_demo("{\"t\":\"demo_incoming\",\"kind\":\"group\"}");
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.game_calls.size() == gc_before_group + 1;
        }, 4000));
        FakeHost::GameCall gcall;
        CHECK(fake.last_game_call(gcall));
        CHECK(gcall.name == "Game Night");
        CHECK(gcall.flags == 0 && gcall.on_news != nullptr);
        CHECK(gcall.picture_width == 48 && gcall.picture_height == 48 &&
              gcall.picture.size() == 48u * 48u * 4u);
        sleep_ms(450);
        CHECK(toast_total() == toasts_before);  // native call UI owns the ring (no toast)
        CHECK(count_chime_plays(fake) == chimes_before);
        CHECK(count_toasts(fake, kNotifyGroupTitle) == 0);
        sleep_ms(150);
        mh.press(PENGVIN_PHONE_SECOND);  // decline the incoming group call in Vicord
        CHECK(fake.wait_command([](const vicord::JsonValue& v) {
            return v.str("t") == "call_decline";
        }, 2000));
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.calls_end_calls > ends_before;
        }, 3000));
        {
            auto ends = fake.game_call_end_ids();
            bool found = false;
            for (uint32_t id : ends)
                if (id == gcall.id) found = true;
            CHECK(found);
        }
        sleep_ms(200);
    }

    // --- AC6/AC27: own server voice join uses the title's real call UI (DIALS), no chime ------
    {
        const size_t game_calls_before_voice = fake.game_call_count();
        // Leaving the chat sends `open dms` so the helper knows no conversation is open on
        // screen (notifications are no longer suppressed for it).
        const int open_dms_before_leave = open_dms_count();
        // Chat -> Home -> server rail -> first server.
        mh.press(PENGVIN_PHONE_BACK);
        CHECK(wait_until([&] { return open_dms_count() > open_dms_before_leave; }, 2000));
        sleep_ms(200);
        mh.press(PENGVIN_PHONE_LEFT);   // pane -> rail (rail_sel_ 0 = Messages)
        mh.press(PENGVIN_PHONE_DOWN);   // -> first server
        mh.press(PENGVIN_PHONE_ACCEPT); // open guild
        CHECK(fake.wait_command([](const vicord::JsonValue& v) {
            return v.str("t") == "open" && v.str("view") == "guild" && !v.str("id").empty();
        }, 3000));
        std::string guild_id;
        for (const auto& js : fake.commands()) {
            bool ok = false;
            vicord::JsonValue v = vicord::JsonValue::parse(js, &ok);
            if (ok && v.str("t") == "open" && v.str("view") == "guild") guild_id = v.str("id");
        }
        CHECK(!guild_id.empty());
        sleep_ms(350);

        // Walk focusable channels until ACCEPT hits a voice channel (sends voice_join).
        bool joined_voice = false;
        int toasts_pre_voice = 0;
        int chimes_pre_voice = 0;
        for (int i = 0; i < 10 && !joined_voice; ++i) {
            toasts_pre_voice = toast_total();
            chimes_pre_voice = count_chime_plays(fake);
            const size_t cmds_before = fake.commands().size();
            mh.press(PENGVIN_PHONE_ACCEPT);
            const bool got_voice = wait_until([&] {
                return fake.has_command([&](const vicord::JsonValue& v) {
                    return v.str("t") == "voice_join" && v.str("guild") == guild_id &&
                           !v.str("channel").empty();
                });
            }, 700);
            if (got_voice) {
                joined_voice = true;
                break;
            }
            // Opened a text channel: go back to the channel list and move to the next channel.
            bool opened_channel = false;
            {
                auto cmds = fake.commands();
                for (size_t k = cmds_before; k < cmds.size(); ++k) {
                    bool ok = false;
                    vicord::JsonValue v = vicord::JsonValue::parse(cmds[k], &ok);
                    if (ok && v.str("t") == "open" && v.str("view") == "channel")
                        opened_channel = true;
                }
            }
            if (opened_channel) {
                sleep_ms(120);
                mh.press(PENGVIN_PHONE_BACK);
                sleep_ms(120);
            }
            mh.press(PENGVIN_PHONE_DOWN);
            sleep_ms(60);
        }
        CHECK(joined_voice);
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.game_calls.size() == game_calls_before_voice + 1;
        }, 3000));
        FakeHost::GameCall vgc;
        CHECK(fake.last_game_call(vgc));
        CHECK(vgc.flags == PENGVIN_CALL_DIALS);
        CHECK(!vgc.name.empty() && vgc.name[0] == '#');
        CHECK(vgc.on_news != nullptr && vgc.user != 0);
        // AC26 prompt timing: during an outgoing/voice-channel DIALS calling animation the native
        // prompt waits for the answered call toast (it never pops up early on its own).
        set_phone_away(true);
        mh.tick();
        {
            std::lock_guard<std::mutex> lk(fake.mu);
            CHECK(fake.active_prompt_handle == 0);
        }
        // Handsfree works immediately for an outgoing/voice-channel DIALS call even before the
        // title's auto-ANSWERED (during its calling animation): gamepad Y ends only the title
        // call UI via calls.end, leaves the Discord voice call running, and later helper events
        // (connected) do not restart the title call UI.
        const int vends_before_hf = [&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.calls_end_calls;
        }();
        const int vhangup_before_hf = count_cmd([](const vicord::JsonValue& v) {
            return v.str("t") == "call_hangup";
        });
        {
            pengvin_pad_t pad{};
            pad.buttons = PENGVIN_PAD_Y;
            CHECK(mh.gamepad(0, true, &pad) == PENGVIN_PAD_Y);
            pad.buttons = 0;
            CHECK(mh.gamepad(0, true, &pad) == 0);
        }
        mh.tick();
        CHECK(!prompt_active());
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.calls_end_calls > vends_before_hf;
        }, 2000));
        {
            auto ends = fake.game_call_end_ids();
            bool found = false;
            for (uint32_t id : ends)
                if (id == vgc.id) found = true;
            CHECK(found);
        }
        CHECK(count_cmd([](const vicord::JsonValue& v) {
            return v.str("t") == "call_hangup";
        }) == vhangup_before_hf);
        const size_t vcalls_after_hf = fake.game_call_count();
        std::string voice_channel_id;
        for (const auto& js : fake.commands()) {
            bool ok = false;
            vicord::JsonValue v = vicord::JsonValue::parse(js, &ok);
            if (ok && v.str("t") == "voice_join") voice_channel_id = v.str("channel");
        }
        CHECK(!voice_channel_id.empty());

        const int paints_before = [&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.paint_count;
        }();
        sleep_ms(900);  // helper reports the guild voice call (connecting -> connected)
        // Native title call UI owns the voice call toast/timer: no synthesized toast or chime.
        CHECK(toast_total() == toasts_pre_voice);
        CHECK(count_chime_plays(fake) == chimes_pre_voice);
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lk(fake.mu);
            return fake.paint_count > paints_before;
        }, 2000));
        // Helper's later connecting -> connected events must NOT restart the title call UI after
        // handsfree dismissed it.
        CHECK(fake.game_call_count() == vcalls_after_hf);

        // Hang up the (now handsfree) guild call from the call bar.
        for (int i = 0; i < 9; ++i) mh.press(PENGVIN_PHONE_UP);
        mh.press(PENGVIN_PHONE_UP);  // enters the call bar on Mute
        mh.press(PENGVIN_PHONE_RIGHT);
        mh.press(PENGVIN_PHONE_ACCEPT);
        CHECK(fake.wait_command([](const vicord::JsonValue& v) {
            return v.str("t") == "call_hangup";
        }, 2000));
        set_phone_away(false);
        sleep_ms(400);
    }
