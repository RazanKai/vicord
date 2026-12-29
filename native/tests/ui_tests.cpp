// Offline UI logic tests for Vicord (no PengVIn APIs, no display). Covers the sign-in flow,
// home/server/friends navigation, DM/chat open + snapshot + mark_read + history, send/trimming,
// emoji picker insertion, on-screen keyboard + real keyboard editing, call bar + incoming call
// card + call state surviving app close/reopen, profile/settings commands, toast/error flashes,
// the image LRU cache + image_need, unread dot and flash/dirty behaviour.
//
// Shortcut contract documented here (see also ui.cpp header):
//   Chat: typing is active immediately. Enter = send (non-empty draft) / toggle keyboard (empty).
//         FIRST = emoji picker. SECOND = start call in DM/group. Esc = close overlay / back.
//         Backspace/Delete delete a codepoint. Tab cycles focus.
//         Composer: + | input | keyboard | emoji | send with LEFT/RIGHT; UP = messages (scroll,
//         history at top, then top bar), UP again from top bar = call bar; DOWN returns.
//   OSK:  arrows move, ACCEPT types, FIRST deletes, SECOND/DONE/BACK closes.
//   Picker: arrows move, ACCEPT inserts, BACK/SECOND closes.
//   Incoming card: LEFT/RIGHT + ACCEPT, FIRST = Answer, SECOND = Decline.
//   Call bar: UP from the top of a screen focuses it, LEFT/RIGHT picks mute/hang-up, ACCEPT
//         toggles / hangs up, DOWN/BACK leaves.
//   Sign-in: UP/DOWN selects [open page | token field | sign in with token | cancel].
//   Home: LEFT/RIGHT switches rail <-> list; DOWN past last DM = You Bar; ACCEPT opens.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "icons.hpp"
#include "json.hpp"
#include "ui.hpp"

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

static const int64_t T0 = 1798500000000LL;

static std::string kAccountJson() {
    return "\"account\":{\"id\":\"1001\",\"name\":\"nazar\",\"display\":\"Nazar\",\"avatar\":0,"
           "\"status\":\"online\",\"color\":0}";
}

struct Rig {
    Ui ui;
    std::vector<std::string> sent;

    bool init(const std::string& mod_dir) {
        std::string err;
        if (!ui.init(mod_dir, err)) {
            std::fprintf(stderr, "init failed: %s\n", err.c_str());
            return false;
        }
        ui.set_send([this](const std::string& s) { sent.push_back(s); });
        ui.on_opened(T0);
        return true;
    }
    void ev(const std::string& json) {
        bool ok = false;
        JsonValue v = JsonValue::parse(json, &ok);
        if (!ok) {
            std::fprintf(stderr, "bad test JSON: %s\n", json.c_str());
            ++g_failed;
            return;
        }
        ui.apply_event(v);
    }
    void press(uint32_t p, int64_t t = T0 + 1000) { ui.on_press(p, false, t); }
    void key(uint8_t vk, int64_t t = T0 + 1000) { ui.on_edit_key(vk, 0, 0, t); }
    void text(const std::string& s) { ui.on_text(s); }
    void render(int64_t t = T0 + 1000) { ui.render(t); }
    void clear() { sent.clear(); }
    int count(const std::string& type) const {
        std::string needle = "\"t\":\"" + type + "\"";
        int n = 0;
        for (const auto& s : sent)
            if (s.find(needle) != std::string::npos) ++n;
        return n;
    }
    std::string last(const std::string& type) const {
        std::string needle = "\"t\":\"" + type + "\"";
        for (auto it = sent.rbegin(); it != sent.rend(); ++it)
            if (it->find(needle) != std::string::npos) return *it;
        return "";
    }
    static JsonValue parse(const std::string& s) { return JsonValue::parse(s); }
};

static void status_online(Rig& r, bool expect_open = true) {
    r.ev("{\"t\":\"status\",\"state\":\"online\",\"reason\":\"\"," + kAccountJson() + "}");
    if (expect_open) CHECK(r.count("open") >= 1);
}

static const char* kDmsHome2 = R"({"t":"dms_home",
  "you":{"id":"1001","name":"nazar","display":"Nazar","avatar":0,"status":"online","unread":0},
  "servers":[{"id":"g1","name":"Vice City","icon":0,"color":0,"unread":0,"mention":0},
             {"id":"g2","name":"Rockers","icon":0,"color":0,"unread":2,"mention":0}],
  "items":[
    {"id":"c1","name":"Alex","is_group":false,"icon":0,"color":0,"status":"online","preview":"hey","time":"14:32","unread":2,"mention":false},
    {"id":"c2","name":"Sam","is_group":false,"icon":0,"color":0,"status":"idle","preview":"gg","time":"13:05","unread":0,"mention":false}
  ]})";

static const char* kGuildG1 = R"({"t":"guild","id":"g1","name":"Vice City","icon":0,"color":0,"channels":[
  {"id":"cat1","name":"TEXT","type":"category","unread":0,"mention":0,"members":[]},
  {"id":"ch1","name":"general","type":"text","unread":3,"mention":1,"members":[]},
  {"id":"ch2","name":"memes","type":"text","unread":0,"mention":0,"members":[]},
  {"id":"ch3","name":"Lobby","type":"voice","unread":0,"mention":0,"members":["Alex"]},
  {"id":"ch4","name":"Chill","type":"voice","unread":0,"mention":0,"members":[]}
]})";

static std::string channel_c1_json(int unread = 1, bool has_more = false) {
    return "{\"t\":\"channel\",\"kind\":\"dm\",\"id\":\"c1\",\"title\":\"Alex\",\"subtitle\":\"online\","
           "\"icon\":0,\"color\":0,\"voice_members\":[],\"can_call\":true,\"has_more\":" +
           std::string(has_more ? "true" : "false") + ",\"unread\":" + std::to_string(unread) +
           ",\"typing\":[\"Alex\"],\"messages\":["
           "{\"id\":\"m1\",\"author\":\"Alex\",\"author_id\":\"u1\",\"avatar\":0,\"color\":0,"
           "\"time\":\"Today at 2:12 PM\",\"text\":\"hello there\",\"own\":false,\"system\":false,"
           "\"mentions\":[],\"reply\":\"\",\"attachment\":\"\",\"edited\":false},"
           "{\"id\":\"m2\",\"author\":\"Alex\",\"author_id\":\"u1\",\"avatar\":0,\"color\":0,"
           "\"time\":\"Today at 2:13 PM\",\"text\":\"second one\",\"own\":false,\"system\":false,"
           "\"mentions\":[],\"reply\":\"\",\"attachment\":\"\",\"edited\":false}]}";
}

// Open c1 from Home: DOWN (first DM) + ACCEPT, then deliver the channel snapshot.
static void open_c1(Rig& r, int unread = 1, bool has_more = false) {
    r.press(PRESS_DOWN);
    r.press(PRESS_ACCEPT);
    r.ev(channel_c1_json(unread, has_more));
}

static void test_signin_flow(const std::string& mod_dir) {
    Rig r;
    CHECK(r.init(mod_dir));
    r.ev(R"({"t":"status","state":"signed_out","reason":""})");
    r.render();
    CHECK(!r.ui.wants_text());

    r.press(PRESS_ACCEPT);  // Open sign-in page
    CHECK(r.last("login_open") == "{\"t\":\"login_open\"}");
    r.ev(R"({"t":"login","state":"opened","url":"http://127.0.0.1:48123/login","message":""})");

    // Move to the token field and type with the real keyboard.
    r.press(PRESS_DOWN);
    CHECK(r.ui.wants_text());
    r.text("mfa.abcDEF123456");
    r.render();
    // Submit via the focused "Sign in with token" button.
    r.press(PRESS_DOWN);
    r.press(PRESS_ACCEPT);
    CHECK(r.last("token_set") == "{\"t\":\"token_set\",\"token\":\"mfa.abcDEF123456\"}");
    // Optimistic waiting state exposes the Cancel button -> login_cancel.
    r.press(PRESS_DOWN);
    r.press(PRESS_ACCEPT);
    CHECK(r.last("login_cancel") == "{\"t\":\"login_cancel\"}");

    // Empty token: submit does nothing, empty Enter opens the on-screen keyboard.
    Rig q;
    CHECK(q.init(mod_dir));
    q.ev(R"({"t":"status","state":"signed_out","reason":""})");
    q.press(PRESS_DOWN);  // token field
    q.press(PRESS_DOWN);  // submit button
    q.clear();
    q.press(PRESS_ACCEPT);
    CHECK(q.count("token_set") == 0);
    CHECK(!q.ui.wants_text());
    q.press(PRESS_UP);  // token field
    CHECK(q.ui.wants_text());
    q.key(0x0D);        // Enter on empty token -> keyboard
    // OSK starts at row 1, col 0 = 'q'.
    q.press(PRESS_ACCEPT);              // q
    q.press(PRESS_DOWN);                // row 2 col 0 = 'a'
    q.press(PRESS_ACCEPT);              // a
    q.press(PRESS_DOWN);                // row 3 col 0 = Shift
    q.press(PRESS_ACCEPT);              // shift on
    q.press(PRESS_RIGHT);               // z
    q.press(PRESS_ACCEPT);              // Z (shift resets)
    q.press(PRESS_FIRST);               // delete Z
    q.press(PRESS_SECOND);              // close OSK
    CHECK(q.ui.wants_text());
    // Real keyboard editing in parallel: append, backspace (UTF-8 aware), Enter submits.
    q.text("X");
    q.key(0x08);
    q.text("z");
    q.key(0x08);  // remove z
    q.text("9");
    q.key(0x0D);
    CHECK(q.last("token_set") == "{\"t\":\"token_set\",\"token\":\"qa9\"}");

    // Esc closes the keyboard without leaving the token field; status online leaves SignIn.
    Rig s;
    CHECK(s.init(mod_dir));
    s.ev(R"({"t":"status","state":"signed_out","reason":""})");
    s.press(PRESS_DOWN);
    s.press(PRESS_ACCEPT);  // open OSK
    s.press(PRESS_ACCEPT);  // type 'q'
    s.key(0x1B);            // Esc closes OSK
    s.text("w");            // still in token field
    s.key(0x0D);            // Enter submits "qw"
    CHECK(s.last("token_set") == "{\"t\":\"token_set\",\"token\":\"qw\"}");
    s.clear();
    status_online(s);
    CHECK(s.last("open") == "{\"t\":\"open\",\"view\":\"dms\"}");
    CHECK(!s.ui.wants_text());

    // auth_required shows sign-in again.
    Rig a;
    CHECK(a.init(mod_dir));
    a.ev(R"({"t":"status","state":"auth_required","reason":"Session expired"})");
    a.press(PRESS_ACCEPT);
    CHECK(a.last("login_open") == "{\"t\":\"login_open\"}");
    a.render();
}

static void test_home_server_friends_navigation(const std::string& mod_dir) {
    Rig r;
    CHECK(r.init(mod_dir));
    CHECK(!r.ui.unread_dot());
    status_online(r);
    r.ev(kDmsHome2);
    r.ev(R"({"t":"unread","total":7})");
    CHECK(r.ui.unread_dot());
    r.ev(R"({"t":"unread","total":0})");
    CHECK(!r.ui.unread_dot());

    // Friends entry is focused by default on Home.
    r.clear();
    r.press(PRESS_ACCEPT);
    CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"friends\"}");
    r.ev(R"({"t":"friends","items":[{"id":"u1","name":"Alex","avatar":0,"status":"online","activity":"Playing GTA VI"}]})");
    r.render();
    r.clear();
    r.press(PRESS_ACCEPT);  // friend row -> hint only, no command
    CHECK(r.sent.empty());
    r.press(PRESS_BACK);
    CHECK(r.sent.empty());

    // Rail: LEFT -> Messages button (rail_sel_ 0), DOWN -> server 1, ACCEPT -> open guild.
    r.press(PRESS_UP);   // from Friends pill to first item -> rail
    r.press(PRESS_DOWN); // first server
    r.clear();
    r.press(PRESS_ACCEPT);
    CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"guild\",\"id\":\"g1\"}");
    r.ev(kGuildG1);
    r.render();

    // Switch server via rail (g2) then back to Messages.
    r.press(PRESS_LEFT);
    r.press(PRESS_DOWN);
    r.clear();
    r.press(PRESS_ACCEPT);
    CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"guild\",\"id\":\"g2\"}");
    r.press(PRESS_LEFT);  // back to rail (g2 selected)
    r.press(PRESS_UP);    // rail_sel_ 1
    r.press(PRESS_UP);    // rail_sel_ 0 (Messages)
    r.clear();
    r.press(PRESS_ACCEPT);
    CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"dms\"}");

    // Re-select g1: channels focusable = general(0), memes(1), Lobby(2), Chill(3).
    r.press(PRESS_LEFT);
    r.press(PRESS_DOWN);
    r.press(PRESS_ACCEPT);
    r.ev(kGuildG1);
    r.press(PRESS_DOWN);
    r.press(PRESS_DOWN);  // Lobby
    r.clear();
    r.press(PRESS_ACCEPT);
    CHECK(r.last("voice_join") == "{\"t\":\"voice_join\",\"guild\":\"g1\",\"channel\":\"ch3\"}");
    // Connected voice channel: tapping it again does not re-join.
    r.ev("{\"t\":\"call\",\"state\":\"connected\",\"kind\":\"guild\",\"id\":\"ch3\",\"title\":\"#Lobby\","
         "\"subtitle\":\"Vice City\",\"guild\":\"Vice City\",\"channel\":\"Lobby\",\"participants\":[\"Alex\"],"
         "\"started_at\":" + std::to_string(T0) + ",\"muted\":false,\"privacy_code\":\"\"}");
    r.press(PRESS_ACCEPT);
    CHECK(r.count("voice_join") == 1);
    r.render();

    // BACK in the guild pane returns to Messages; open general (text) channel.
    r.clear();
    r.press(PRESS_BACK);
    CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"dms\"}");
    r.press(PRESS_DOWN);  // first DM (home_sel_ 1) since we returned to Messages
    r.press(PRESS_ACCEPT);
    CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"channel\",\"id\":\"c1\"}");
    CHECK(r.count("mark_read") == 1);
    CHECK(r.last("mark_read") == "{\"t\":\"mark_read\",\"channel\":\"c1\"}");
    r.ev(channel_c1_json());
    r.render();
}

static void test_guild_text_and_voice(const std::string& mod_dir) {
    Rig r;
    CHECK(r.init(mod_dir));
    status_online(r);
    r.ev(kDmsHome2);
    r.press(PRESS_LEFT);    // rail
    r.press(PRESS_DOWN);    // g1
    r.press(PRESS_ACCEPT);
    r.ev(kGuildG1);
    r.clear();
    r.press(PRESS_ACCEPT);  // general (text channel)
    CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"channel\",\"id\":\"ch1\"}");
    CHECK(r.last("mark_read") == "{\"t\":\"mark_read\",\"channel\":\"ch1\"}");
    r.ev(R"({"t":"channel","kind":"text","id":"ch1","title":"#general","subtitle":"Vice City","icon":0,"color":0,
      "voice_members":[],"can_call":false,"has_more":false,"unread":0,"typing":[],"messages":[
      {"id":"g1","author":"Alex","author_id":"u1","avatar":0,"color":0,"time":"Today at 4:02 PM","text":"hi","own":false,"system":false,"mentions":[],"reply":"","attachment":"","edited":false}]})");
    r.render();
    // SECOND on a text channel does not start a call.
    r.clear();
    r.press(PRESS_SECOND);
    CHECK(r.count("call_start") == 0);
    // BACK returns to the guild view; ACCEPT voice channel joins.
    r.press(PRESS_BACK);
    r.press(PRESS_DOWN);
    r.press(PRESS_ACCEPT);  // memes (text) -> would open; go back and pick Lobby instead
    CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"channel\",\"id\":\"ch2\"}");
    r.press(PRESS_BACK);
    r.press(PRESS_DOWN);    // Lobby (voice)
    r.clear();
    r.press(PRESS_ACCEPT);
    CHECK(r.last("voice_join") == "{\"t\":\"voice_join\",\"guild\":\"g1\",\"channel\":\"ch3\"}");
    r.clear();
    // BACK from guild pane -> messages; BACK again at root does nothing.
    r.press(PRESS_BACK);
    r.press(PRESS_BACK);
    CHECK(r.ui.wants_text() == false);
}

static void test_send_typing_and_keys(const std::string& mod_dir) {
    Rig r;
    CHECK(r.init(mod_dir));
    status_online(r);
    r.ev(kDmsHome2);
    open_c1(r);
    CHECK(r.ui.wants_text());
    r.clear();

    // Real typing + Enter sends trimmed text.
    r.text("  hello **world**  ");
    r.render();
    r.key(0x0D);
    CHECK(r.last("send") == "{\"t\":\"send\",\"channel\":\"c1\",\"text\":\"hello **world**\"}");
    CHECK(r.count("send") == 1);

    // Empty Enter toggles the on-screen keyboard.
    r.clear();
    r.key(0x0D);
    r.press(PRESS_ACCEPT);  // q
    r.press(PRESS_RIGHT);
    r.press(PRESS_ACCEPT);  // w
    r.press(PRESS_FIRST);   // delete w
    r.press(PRESS_SECOND);  // close OSK
    r.clear();
    r.press(PRESS_ACCEPT);  // ACCEPT on input with text sends
    CHECK(r.last("send") == "{\"t\":\"send\",\"channel\":\"c1\",\"text\":\"q\"}");

    // Whitespace-only draft is treated as empty (opens keyboard, sends nothing).
    r.clear();
    r.text("   \t ");
    r.key(0x0D);
    CHECK(r.count("send") == 0);
    r.key(0x1B);  // Esc closes OSK
    r.key(0x08);

    // UTF-8 backspace removes a whole codepoint.
    r.text("a\U0001F600");
    r.key(0x08);
    r.text("b");
    r.clear();
    r.key(0x0D);
    CHECK(r.last("send") == "{\"t\":\"send\",\"channel\":\"c1\",\"text\":\"ab\"}");

    // 2000-codepoint truncation.
    r.clear();
    std::string longtext(2100, 'a');
    r.text(longtext);
    r.key(0x0D);
    CHECK(r.count("send") == 1);
    JsonValue sent = Rig::parse(r.last("send"));
    CHECK(sent.str("text").size() == 2000);
    CHECK(sent.str("channel") == "c1");

    // Tab cycles focus: Input -> Kbd -> Emoji -> Send; ACCEPT on Send sends.
    r.clear();
    r.text("yo");
    r.key(0x09);
    r.key(0x09);
    r.key(0x09);
    r.press(PRESS_ACCEPT);
    CHECK(r.last("send") == "{\"t\":\"send\",\"channel\":\"c1\",\"text\":\"yo\"}");

    // Esc leaves chat back to Home (draft preserved per conversation).
    r.text("draft for alex");
    r.key(0x1B);
    CHECK(!r.ui.wants_text());
    r.render();
    r.clear();
    r.press(PRESS_ACCEPT);  // Home still has c1 selected -> reopen
    CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"channel\",\"id\":\"c1\"}");
    r.ev(channel_c1_json());
    r.clear();
    r.press(PRESS_ACCEPT);  // ACCEPT on input with preserved draft sends it
    CHECK(r.last("send") == "{\"t\":\"send\",\"channel\":\"c1\",\"text\":\"draft for alex\"}");

    // Plus button shows a hint and emits nothing; emoji button opens the picker via navigation.
    r.clear();
    r.press(PRESS_LEFT);  // Send -> Emoji? focus was Input -> LEFT -> Plus
    r.press(PRESS_ACCEPT);
    CHECK(r.sent.empty());
    r.press(PRESS_RIGHT); // Plus -> Input
    r.press(PRESS_LEFT);  // wraparound Input -> Plus? no: Input idx1 -> LEFT -> Plus idx0
    r.press(PRESS_RIGHT);
    r.press(PRESS_RIGHT); // Input -> Kbd
    r.press(PRESS_RIGHT); // Kbd -> Emoji
    r.press(PRESS_ACCEPT);
    r.press(PRESS_BACK);  // close picker
    r.render();
}

static void test_emoji_picker(const std::string& mod_dir) {
    // Read expected sequences straight from the bundled index.
    std::vector<std::string> seqs;
    std::ifstream idx(mod_dir + "/assets/emoji/index.tsv");
    std::string line;
    while (std::getline(idx, line)) {
        size_t tab = line.find('\t');
        if (tab != std::string::npos) seqs.push_back(line.substr(0, tab));
    }
    CHECK(seqs.size() > 800);

    Rig r;
    CHECK(r.init(mod_dir));
    status_online(r);
    r.ev(kDmsHome2);
    open_c1(r);
    r.clear();
    r.press(PRESS_FIRST);  // open picker, selection 0
    r.press(PRESS_RIGHT);
    r.press(PRESS_RIGHT);  // selection 2
    r.press(PRESS_ACCEPT);
    r.press(PRESS_DOWN);   // selection 10
    r.press(PRESS_ACCEPT);
    r.press(PRESS_BACK);   // close picker
    CHECK(r.ui.wants_text());
    r.text("!");
    r.clear();
    r.press(PRESS_ACCEPT);  // send draft
    CHECK(r.last("send") == "{\"t\":\"send\",\"channel\":\"c1\",\"text\":\"" + seqs[2] + seqs[10] + "!\"}");
    // SECOND also closes the picker without starting a call.
    r.press(PRESS_FIRST);
    r.press(PRESS_SECOND);
    CHECK(r.count("call_start") == 0);
}

static void test_call_bar_incoming_and_survive(const std::string& mod_dir) {
    // Incoming DM call: LEFT/RIGHT + ACCEPT, FIRST = Answer, SECOND = Decline.
    {
        Rig r;
        CHECK(r.init(mod_dir));
        status_online(r);
        r.ev(kDmsHome2);
        r.ev(R"({"t":"call","state":"ringing_in","kind":"dm","id":"c1","title":"Alex","subtitle":"Voice call","guild":"","channel":"","participants":[],"started_at":0,"muted":false,"privacy_code":""})");
        r.render();
        r.press(PRESS_LEFT);  // default Answer -> Decline
        r.press(PRESS_ACCEPT);
        CHECK(r.last("call_decline") == "{\"t\":\"call_decline\"}");
        r.clear();
        r.press(PRESS_FIRST);
        CHECK(r.last("call_answer") == "{\"t\":\"call_answer\"}");
        r.clear();
        r.ev(R"({"t":"call","state":"ringing_in","kind":"group","id":"c3","title":"Design Squad","subtitle":"3 people","guild":"","channel":"","participants":["Alex","Sam","Jo"],"started_at":0,"muted":false,"privacy_code":""})");
        r.press(PRESS_SECOND);
        CHECK(r.last("call_decline") == "{\"t\":\"call_decline\"}");
        r.ev(R"({"t":"call","state":"idle","kind":"none","id":"","title":"","subtitle":"","guild":"","channel":"","participants":[],"started_at":0,"muted":false,"privacy_code":""})");
        r.render();
    }
    // Incoming card over an open chat captures input and pauses typing until resolved.
    {
        Rig c;
        CHECK(c.init(mod_dir));
        status_online(c);
        c.ev(kDmsHome2);
        open_c1(c);
        CHECK(c.ui.wants_text());
        c.ev(R"({"t":"call","state":"ringing_in","kind":"dm","id":"c1","title":"Alex","subtitle":"Voice call","guild":"","channel":"","participants":[],"started_at":0,"muted":false,"privacy_code":""})");
        CHECK(!c.ui.wants_text());
        c.render();
        c.press(PRESS_FIRST);
        CHECK(c.last("call_answer") == "{\"t\":\"call_answer\"}");
        c.ev(R"({"t":"call","state":"connecting","kind":"dm","id":"c1","title":"Alex","subtitle":"Voice call","guild":"","channel":"","participants":[],"started_at":0,"muted":false,"privacy_code":""})");
        CHECK(c.ui.wants_text());
        c.render();
    }
    // Call bar on Home: UP focuses it, ACCEPT toggles mute, RIGHT + ACCEPT hangs up.
    {
        Rig r;
        CHECK(r.init(mod_dir));
        status_online(r);
        r.ev(kDmsHome2);
        std::string call_dm =
            "{\"t\":\"call\",\"state\":\"connected\",\"kind\":\"dm\",\"id\":\"c1\",\"title\":\"Alex\","
            "\"subtitle\":\"Voice call\",\"guild\":\"\",\"channel\":\"\",\"participants\":[],"
            "\"started_at\":" + std::to_string(T0 - 65000) + ",\"muted\":false,\"privacy_code\":\"\"}";
        r.ev(call_dm);
        r.clear();
        r.press(PRESS_UP);    // Home main first item -> call bar
        r.press(PRESS_ACCEPT);
        CHECK(r.last("mute") == "{\"t\":\"mute\",\"muted\":true}");
        r.render();
        r.press(PRESS_ACCEPT);
        CHECK(r.last("mute") == "{\"t\":\"mute\",\"muted\":false}");
        r.press(PRESS_RIGHT);
        r.press(PRESS_ACCEPT);
        CHECK(r.last("call_hangup") == "{\"t\":\"call_hangup\"}");
        // Idle hides the bar.
        r.ev(R"({"t":"call","state":"idle","kind":"none","id":"","title":"","subtitle":"","guild":"","channel":"","participants":[],"started_at":0,"muted":false,"privacy_code":""})");
        r.render();
        // Bar persists across screens while active.
        r.ev(call_dm);
        r.press(PRESS_DOWN);
        r.press(PRESS_ACCEPT);  // open Alex chat
        r.ev(channel_c1_json());
        r.press(PRESS_BACK);    // Home
        r.press(PRESS_ACCEPT);  // friends
        r.ev(R"({"t":"friends","items":[]})");
        r.render();
        r.press(PRESS_BACK);
        r.press(PRESS_DOWN); r.press(PRESS_DOWN);  // You Bar -> Profile
        r.press(PRESS_ACCEPT);
        r.render();
    }
    // Call state survives closing/reopening the app (call controls still reachable).
    {
        Rig r;
        CHECK(r.init(mod_dir));
        status_online(r);
        r.ev(kDmsHome2);
        open_c1(r);
        r.ev("{\"t\":\"call\",\"state\":\"connected\",\"kind\":\"dm\",\"id\":\"c1\",\"title\":\"Alex\","
             "\"subtitle\":\"Voice call\",\"guild\":\"\",\"channel\":\"\",\"participants\":[],"
             "\"started_at\":" + std::to_string(T0 - 12000) + ",\"muted\":false,\"privacy_code\":\"\"}");
        r.clear();
        r.ui.on_closed(1 /*away*/, T0 + 5000);
        CHECK(!r.ui.app_open());
        CHECK(r.count("app_closed") == 1);
        CHECK(r.last("app_closed") == "{\"t\":\"app_closed\"}");
        r.clear();
        r.ui.on_opened(T0 + 60000);
        CHECK(r.ui.app_open());
        // Reopening while a chat is showing re-sends the channel open (+ mark_read) and keeps it.
        CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"channel\",\"id\":\"c1\"}");
        CHECK(r.last("mark_read") == "{\"t\":\"mark_read\",\"channel\":\"c1\"}");
        r.render(T0 + 60000);
        CHECK(r.ui.wants_text());
        r.clear();
        r.press(PRESS_UP, T0 + 61000);  // composer -> messages
        r.press(PRESS_UP, T0 + 62000);  // at top -> top bar (Call button)
        r.press(PRESS_UP, T0 + 63000);  // top bar -> call bar (mute)
        r.press(PRESS_ACCEPT, T0 + 64000);
        CHECK(r.last("mute") == "{\"t\":\"mute\",\"muted\":true}");
        r.press(PRESS_RIGHT, T0 + 65000);
        r.press(PRESS_ACCEPT, T0 + 66000);
        CHECK(r.last("call_hangup") == "{\"t\":\"call_hangup\"}");
    }
    // SECOND starts a DM/group call.
    {
        Rig r;
        CHECK(r.init(mod_dir));
        status_online(r);
        r.ev(kDmsHome2);
        open_c1(r);
        r.clear();
        r.press(PRESS_SECOND);
        CHECK(r.last("call_start") == "{\"t\":\"call_start\",\"channel\":\"c1\"}");
        // A text channel has no call shortcut.
        r.press(PRESS_BACK);
    }
}

static void test_mark_read_history_and_messages(const std::string& mod_dir) {
    Rig r;
    CHECK(r.init(mod_dir));
    status_online(r);
    r.ev(kDmsHome2);
    open_c1(r, 1, false);
    // Opening sent open + mark_read.
    CHECK(r.count("mark_read") == 1);
    r.clear();
    // Incoming message in open conversation -> mark_read + typing cleanup.
    r.ev(R"({"t":"message","channel":"c1","message":{"id":"m3","author":"Alex","author_id":"u1","avatar":0,"color":0,"time":"Today at 2:14 PM","text":"ping","own":false,"system":false,"mentions":[],"reply":"","attachment":"","edited":false}})");
    CHECK(r.last("mark_read") == "{\"t\":\"mark_read\",\"channel\":\"c1\"}");
    // Own message does not trigger mark_read.
    r.clear();
    r.ev(R"({"t":"message","channel":"c1","message":{"id":"m4","author":"Nazar","author_id":"1001","avatar":0,"color":0,"time":"Today at 2:15 PM","text":"pong","own":true,"system":false,"mentions":[],"reply":"","attachment":"","edited":false}})");
    CHECK(r.count("mark_read") == 0);
    // Updated message (same id, edited) is replaced, not duplicated.
    r.ev(R"j({"t":"message","channel":"c1","message":{"id":"m3","author":"Alex","author_id":"u1","avatar":0,"color":0,"time":"Today at 2:14 PM","text":"ping (edited)","own":false,"system":false,"mentions":[],"reply":"","attachment":"","edited":true}})j");
    r.render();
    // Message for another channel doesn't mark read.
    r.clear();
    r.ev(R"({"t":"message","channel":"c2","message":{"id":"x1","author":"Sam","author_id":"u2","avatar":0,"color":0,"time":"14:00","text":"hi","own":false,"system":false,"mentions":[],"reply":"","attachment":"","edited":false}})");
    CHECK(r.count("mark_read") == 0);
    // Typing event.
    r.ev(R"({"t":"typing","channel":"c1","names":["Alex","Sam"]})");
    r.render();
    r.ev(R"({"t":"typing","channel":"c1","names":[]})");

    // History request when scrolling to the top of a long conversation.
    Rig h;
    CHECK(h.init(mod_dir));
    status_online(h);
    h.ev(kDmsHome2);
    h.press(PRESS_DOWN);
    h.press(PRESS_ACCEPT);
    {
        std::string snap = "{\"t\":\"channel\",\"kind\":\"dm\",\"id\":\"c1\",\"title\":\"Alex\",\"subtitle\":\"online\","
                           "\"icon\":0,\"color\":0,\"voice_members\":[],\"can_call\":true,\"has_more\":true,"
                           "\"unread\":0,\"typing\":[],\"messages\":[";
        for (int i = 1; i <= 40; ++i) {
            if (i > 1) snap += ",";
            snap += "{\"id\":\"m" + std::to_string(i) +
                    "\",\"author\":\"Alex\",\"author_id\":\"u1\",\"avatar\":0,\"color\":0,\"time\":\"Today at 2:00 PM\","
                    "\"text\":\"message number " + std::to_string(i) +
                    " with a little bit of text\",\"own\":false,\"system\":false,\"mentions\":[],\"reply\":\"\","
                    "\"attachment\":\"\",\"edited\":false}";
        }
        snap += "]}";
        h.ev(snap);
    }
    h.clear();
    h.press(PRESS_UP);  // composer -> messages
    for (int i = 0; i < 14; ++i) h.press(PRESS_UP);
    CHECK(h.count("history") == 1);
    CHECK(h.last("history") == "{\"t\":\"history\",\"channel\":\"c1\",\"before\":\"m1\"}");
    // Extra UP while pending does nothing; go back to messages from top bar then load more.
    h.press(PRESS_DOWN);  // top bar -> messages
    h.ev(R"({"t":"messages_more","channel":"c1","messages":[{"id":"m0","author":"Alex","author_id":"u1","avatar":0,"color":0,"time":"Today at 1:59 PM","text":"older one","own":false,"system":false,"mentions":[],"reply":"","attachment":"","edited":false}],"has_more":true})");
    for (int i = 0; i < 6; ++i) h.press(PRESS_UP);
    CHECK(h.count("history") == 2);
    CHECK(h.last("history") == "{\"t\":\"history\",\"channel\":\"c1\",\"before\":\"m0\"}");
    // messages_more with has_more=false and duplicate id is ignored.
    h.ev(R"({"t":"messages_more","channel":"c1","messages":[{"id":"m0","author":"Alex","author_id":"u1","avatar":0,"color":0,"time":"Today at 1:59 PM","text":"older one","own":false,"system":false,"mentions":[],"reply":"","attachment":"","edited":false}],"has_more":false})");
    h.press(PRESS_DOWN);
    for (int i = 0; i < 6; ++i) h.press(PRESS_UP);
    CHECK(h.count("history") == 2);
    h.render();
}

static void test_profile_status_flash_and_misc(const std::string& mod_dir) {
    // Initial offline status screen with Retry.
    Rig r;
    CHECK(r.init(mod_dir));
    r.ev(R"({"t":"status","state":"offline","reason":"network unreachable"})");
    r.render();
    r.press(PRESS_ACCEPT);
    CHECK(r.last("reconnect") == "{\"t\":\"reconnect\"}");
    r.clear();
    status_online(r);
    CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"dms\"}");
    r.ev(kDmsHome2);

    // Offline after online keeps cached UI (banner shows); navigation still works.
    r.ev(R"({"t":"status","state":"offline","reason":"gateway closed"})");
    r.render();
    r.clear();
    r.press(PRESS_DOWN);
    r.press(PRESS_ACCEPT);
    CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"channel\",\"id\":\"c1\"}");
    r.ev(channel_c1_json());
    r.press(PRESS_BACK);

    // Profile/Settings via You Bar.
    Rig p;
    CHECK(p.init(mod_dir));
    status_online(p);
    p.ev(kDmsHome2);
    p.press(PRESS_DOWN);  // c1
    p.press(PRESS_DOWN);  // c2
    p.press(PRESS_DOWN);  // You Bar
    p.clear();
    p.press(PRESS_ACCEPT);  // Profile
    p.render();
    p.press(PRESS_ACCEPT);  // Reconnect
    CHECK(p.last("reconnect") == "{\"t\":\"reconnect\"}");
    p.press(PRESS_DOWN);
    p.press(PRESS_ACCEPT);  // Sign in again
    CHECK(p.last("login_open") == "{\"t\":\"login_open\"}");
    p.press(PRESS_DOWN);
    p.press(PRESS_ACCEPT);  // Sign out
    CHECK(p.last("sign_out") == "{\"t\":\"sign_out\"}");
    p.press(PRESS_DOWN);
    p.clear();
    p.press(PRESS_ACCEPT);  // Back
    CHECK(p.sent.empty());
    // Signed out clears data + unread and returns to SignIn; online afterwards loads Home.
    p.ev(R"({"t":"unread","total":4})");
    CHECK(p.ui.unread_dot());
    p.ev(R"({"t":"status","state":"signed_out","reason":""})");
    CHECK(!p.ui.unread_dot());
    p.render();
    p.clear();
    status_online(p);
    CHECK(p.count("open") == 1);

    // Toasts / errors / unknown events + dirty flag.
    Rig d;
    CHECK(d.init(mod_dir));
    status_online(d);
    d.ev(kDmsHome2);
    d.clear();
    d.render(T0 + 1000);
    CHECK(!d.ui.dirty());
    d.ev(R"({"t":"unknown_event","x":1})");
    CHECK(!d.ui.dirty());
    d.ev(R"({"t":"hello_ok","proto":1})");
    d.ev(R"({"t":"pong"})");
    d.ev(R"({"t":"notify","kind":"dm","title":"Alex","text":"hi"})");
    d.ev(R"({"t":"toast","text":"Session restored","duration_ms":2000})");
    CHECK(d.ui.dirty());
    d.render(T0 + 1200);
    CHECK(!d.ui.dirty());
    d.ev(R"({"t":"error","message":"Could not send message"})");
    CHECK(d.ui.dirty());
    d.render(T0 + 1300);
    d.render(T0 + 9000);  // flashes expired
    d.ui.mark_dirty();
    CHECK(d.ui.dirty());
    d.render(T0 + 9100);
    CHECK(!d.ui.dirty());
}

static void test_chat_leave_and_app_lifecycle(const std::string& mod_dir) {
    // Leaving a DM chat (BACK) tells the helper the open view is Messages again.
    {
        Rig r;
        CHECK(r.init(mod_dir));
        status_online(r);
        r.ev(kDmsHome2);
        open_c1(r);
        r.clear();
        r.press(PRESS_BACK);
        CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"dms\"}");
        CHECK(!r.ui.wants_text());
        // Home is showing with c1 still selected: ACCEPT reopens it.
        r.clear();
        r.press(PRESS_ACCEPT);
        CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"channel\",\"id\":\"c1\"}");
        r.ev(channel_c1_json());
        // Esc from the composer leaves the chat the same way as BACK.
        r.clear();
        r.key(0x1B);
        CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"dms\"}");
        CHECK(!r.ui.wants_text());
        // Closing the phone on Messages sends app_closed; reopening re-sends open dms.
        r.clear();
        r.ui.on_closed(1 /* away */, T0 + 5000);
        CHECK(!r.ui.app_open());
        CHECK(r.count("app_closed") == 1);
        CHECK(r.last("app_closed") == "{\"t\":\"app_closed\"}");
        CHECK(r.count("open") == 0);
        r.ui.on_opened(T0 + 9000);
        CHECK(r.ui.app_open());
        CHECK(r.count("open") == 1);
        CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"dms\"}");
        r.render(T0 + 9000);
    }
    // Leaving a server text channel returns to that server's channel list (open guild <id>).
    {
        Rig r;
        CHECK(r.init(mod_dir));
        status_online(r);
        r.ev(kDmsHome2);
        r.press(PRESS_LEFT);
        r.press(PRESS_DOWN);
        r.press(PRESS_ACCEPT);
        CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"guild\",\"id\":\"g1\"}");
        r.ev(kGuildG1);
        r.press(PRESS_ACCEPT);  // general (ch1)
        CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"channel\",\"id\":\"ch1\"}");
        r.ev(R"({"t":"channel","kind":"text","id":"ch1","title":"general","subtitle":"Vice City","icon":0,"color":0,"voice_members":[],"can_call":false,"has_more":false,"unread":0,"typing":[],"messages":[]})");
        r.clear();
        r.press(PRESS_BACK);
        CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"guild\",\"id\":\"g1\"}");
        CHECK(!r.ui.wants_text());
        // Still on the guild screen: ACCEPT reopens the focused text channel.
        r.clear();
        r.press(PRESS_ACCEPT);
        CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"channel\",\"id\":\"ch1\"}");
        r.ev(R"({"t":"channel","kind":"text","id":"ch1","title":"general","subtitle":"Vice City","icon":0,"color":0,"voice_members":[],"can_call":false,"has_more":false,"unread":0,"typing":[],"messages":[]})");
        CHECK(r.ui.wants_text());
        // Closing the phone on a server chat sends app_closed; reopening resumes the channel.
        r.clear();
        r.ui.on_closed(3 /* menu */, T0 + 2000);
        CHECK(r.count("app_closed") == 1);
        r.ui.on_opened(T0 + 3000);
        CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"channel\",\"id\":\"ch1\"}");
        CHECK(r.ui.wants_text());
        r.render(T0 + 3000);
        // Leaving again goes back to the server channel list, then BACK to Messages.
        r.clear();
        r.press(PRESS_BACK);
        CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"guild\",\"id\":\"g1\"}");
        r.clear();
        r.press(PRESS_BACK);
        CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"dms\"}");
    }
}

static void test_image_cache_and_image_need(const std::string& mod_dir) {
    // LRU by count.
    {
        ImageCache cache(4, 1024);
        std::vector<uint8_t> px(2 * 2 * 4, 200);
        for (uint32_t id = 1; id <= 4; ++id) CHECK(cache.put(id, 2, 2, px));
        CHECK(cache.count() == 4);
        CHECK(cache.ids_lru_order() == std::vector<uint32_t>({4, 3, 2, 1}));
        CHECK(cache.get(1) != nullptr);  // touch 1 -> MRU
        CHECK(cache.ids_lru_order() == std::vector<uint32_t>({1, 4, 3, 2}));
        CHECK(cache.put(5, 2, 2, px));
        CHECK(cache.count() == 4);
        CHECK(!cache.contains(2));       // 2 was least recently used
        CHECK(cache.contains(1));
        CHECK(cache.contains(5));
        CHECK(cache.bytes() == 4u * 16u);
        // Invalid payloads are rejected.
        std::vector<uint8_t> tiny(3, 0);
        CHECK(!cache.put(6, 2, 2, tiny));
        CHECK(!cache.put(7, 0, 2, px));
        CHECK(cache.count() == 4);
    }
    // LRU by bytes + oversized rejection.
    {
        ImageCache cache(128, 128);  // 2 x 64-byte images
        std::vector<uint8_t> px64(64, 1), px_over(140, 2);
        CHECK(cache.put(1, 4, 4, px64));
        CHECK(cache.put(2, 4, 4, px64));
        CHECK(cache.bytes() == 128);
        CHECK(cache.count() == 2);
        CHECK(!cache.put(3, 7, 5, px_over));  // 140 bytes > whole cache: rejected
        CHECK(cache.count() == 2);
        CHECK(cache.put(4, 4, 4, px64));
        CHECK(cache.count() == 2);
        CHECK(cache.bytes() <= 128);
        CHECK(!cache.contains(1));  // oldest evicted
        CHECK(cache.contains(2));
        CHECK(cache.contains(4));
        cache.set_limits(1, 128);
        CHECK(cache.count() == 1);
        cache.clear();
        CHECK(cache.count() == 0 && cache.bytes() == 0);
    }
    // Ui requests missing images once and stops after apply_image.
    {
        Rig r;
        CHECK(r.init(mod_dir));
        status_online(r);
        r.ev(R"({"t":"dms_home","you":{"id":"1","name":"n","display":"N","avatar":0,"status":"online","unread":0},
          "servers":[],"items":[{"id":"c1","name":"Alex","is_group":false,"icon":777,"color":0,"status":"online","preview":"hi","time":"1","unread":0,"mention":false}]})");
        r.clear();
        r.render();
        CHECK(r.count("image_need") == 1);
        CHECK(r.last("image_need") == "{\"t\":\"image_need\",\"id\":777}");
        r.render();
        CHECK(r.count("image_need") == 1);
        std::vector<uint8_t> tiny(4 * 4 * 4, 255);
        r.ui.apply_image(777, 4, 4, tiny);
        r.render();
        CHECK(r.count("image_need") == 1);
        // Invalid image frame ignored.
        std::vector<uint8_t> bad(10, 0);
        r.ui.apply_image(888, 8, 8, bad);
        r.render();
    }
}

int main(int argc, char** argv) {
    std::string mod_dir = argc > 1 ? argv[1] : ".";
    test_signin_flow(mod_dir);
    test_home_server_friends_navigation(mod_dir);
    test_guild_text_and_voice(mod_dir);
    test_send_typing_and_keys(mod_dir);
    test_emoji_picker(mod_dir);
    test_call_bar_incoming_and_survive(mod_dir);
    test_mark_read_history_and_messages(mod_dir);
    test_profile_status_flash_and_misc(mod_dir);
    test_chat_leave_and_app_lifecycle(mod_dir);
    test_image_cache_and_image_need(mod_dir);

    if (g_failed) {
        std::fprintf(stderr, "ui_tests: %d/%d checks failed\n", g_failed, g_checks);
        return 1;
    }
    std::printf("ui_tests: all %d checks passed\n", g_checks);
    return 0;
}
