// Offline UI logic tests for Vicord (no PengVIn APIs, no display). Covers the sign-in flow,
// home/server/friends navigation, DM/chat open + snapshot + mark_read + history, send/trimming,
// emoji picker insertion, on-screen keyboard + real keyboard editing, call bar + incoming call
// card + call state surviving app close/reopen, profile/settings commands, toast/error flashes,
// the image LRU cache + image_need, unread dot and flash/dirty behaviour.
//
// Shortcut contract documented here (see also ui.cpp header):
//   Chat: typing is active immediately. Enter = send (non-empty draft) / toggle keyboard (empty).
//         FIRST = emoji picker. SECOND (Y) = send the draft directly when it has text (closing
//         the OSK if open); with an empty draft it starts a DM/group call (ignored in a server
//         text channel). Esc = close overlay / back. Backspace/Delete delete a codepoint. Tab
//         cycles focus.
//         Composer: + | input | keyboard | emoji | send with LEFT/RIGHT; UP = messages (scroll,
//         history at top, then top bar), UP again from top bar = call bar; DOWN returns.
//   OSK:  arrows move, ACCEPT types, FIRST deletes, DONE/BACK closes; SECOND sends a non-empty
//         chat draft and closes the keyboard (empty draft / sign-in: just closes). The number
//         row includes the @ key ("1234567890@").
//   Picker: arrows move, ACCEPT inserts, BACK/SECOND closes.
//   Incoming card: LEFT/RIGHT + ACCEPT, FIRST = Answer, SECOND = Decline.
//   Call bar: UP from the top of a screen focuses it, LEFT/RIGHT picks mute/hang-up, ACCEPT
//         toggles / hangs up, DOWN/BACK leaves.
//   Sign-in: UP/DOWN selects [open page | token field | sign in with token | cancel].
//   Home: LEFT/RIGHT switches rail <-> list; the rail column's top component is the call bar
//         (when active, UP from the top rail icon) and its bottom component is the You Bar
//         (DOWN past the last server focuses the You Bar; UP from the You Bar returns to the
//         last server); DOWN past the last DM also focuses the You Bar; ACCEPT opens.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "icons.hpp"
#include "json.hpp"
#include "render.hpp"
#include "ui.hpp"

using namespace vicord;

// Test-only helper defined in ui.cpp: wraps text through the real markdown-lite layout.
namespace vicord {
namespace ui_test {
bool wrap_for_test(const std::string& mod_dir, const std::string& text, float max_w,
                   std::vector<std::vector<std::string>>& rows, std::vector<float>& widths);
}
}  // namespace vicord

static int g_failed = 0;
static int g_checks = 0;

static int count_substr(const std::vector<std::string>& sent, const std::string& needle) {
    int n = 0;
    for (const auto& s : sent)
        if (s.find(needle) != std::string::npos) ++n;
    return n;
}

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
    r.press(PRESS_FIRST);   // delete w -> draft "q"
    // With draft text, SECOND (Y) sends directly and closes the keyboard in one press.
    r.clear();
    r.press(PRESS_SECOND);
    CHECK(r.last("send") == "{\"t\":\"send\",\"channel\":\"c1\",\"text\":\"q\"}");
    CHECK(r.count("send") == 1);
    // ACCEPT on the now-empty input opens the keyboard again without sending; SECOND with an
    // empty draft just closes it.
    r.press(PRESS_ACCEPT);
    r.press(PRESS_SECOND);
    CHECK(r.count("send") == 1);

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

    // Plus button opens the PC media picker (attach_open for the current conversation) and
    // flashes an info hint; emoji button opens the picker via navigation.
    r.clear();
    r.render();
    std::vector<uint8_t> before_flash(r.ui.pixels(), r.ui.pixels() + SCREEN_W * SCREEN_H * 4);
    r.press(PRESS_LEFT);  // focus was Input -> LEFT -> Plus
    r.press(PRESS_ACCEPT);
    CHECK(r.last("attach_open") == "{\"t\":\"attach_open\",\"channel\":\"c1\"}");
    CHECK(r.count("attach_open") == 1);
    r.render();
    int flash_diff = 0;
    {
        const uint8_t* p = r.ui.pixels();
        for (size_t i = 0; i < before_flash.size(); i += 4) {
            if (std::abs(int(p[i]) - int(before_flash[i])) +
                    std::abs(int(p[i + 1]) - int(before_flash[i + 1])) +
                    std::abs(int(p[i + 2]) - int(before_flash[i + 2])) >
                24)
                ++flash_diff;
        }
    }
    CHECK(flash_diff > 150);  // the info flash is drawn over the composer area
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
        r.press(PRESS_UP, T0 + 61000);  // composer -> messages (newest selected)
        r.press(PRESS_UP, T0 + 61500);  // older message selected
        r.press(PRESS_UP, T0 + 62000);  // at oldest -> top bar (Call button)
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
    h.press(PRESS_UP);  // composer -> messages (newest selected)
    for (int i = 0; i < 40; ++i) h.press(PRESS_UP);  // walk to oldest then request history
    CHECK(h.count("history") == 1);
    CHECK(h.last("history") == "{\"t\":\"history\",\"channel\":\"c1\",\"before\":\"m1\"}");
    // AC31: loading older history at the oldest message keeps focus in the message list
    // (extra UP while pending does not leave or resend); messages_more shifts the selection to
    // keep the same message highlighted so another UP continues into the older page.
    h.press(PRESS_UP);
    CHECK(h.count("history") == 1);
    h.ev(R"({"t":"messages_more","channel":"c1","messages":[{"id":"m0","author":"Alex","author_id":"u1","avatar":0,"color":0,"time":"Today at 1:59 PM","text":"older one","own":false,"system":false,"mentions":[],"reply":"","attachment":"","edited":false}],"has_more":true})");
    h.press(PRESS_UP);  // selection shifted to m1 -> move to newly loaded older m0
    CHECK(h.count("history") == 1);
    h.press(PRESS_UP);  // at m0 (oldest) with has_more -> request next older page, stay in list
    CHECK(h.count("history") == 2);
    CHECK(h.last("history") == "{\"t\":\"history\",\"channel\":\"c1\",\"before\":\"m0\"}");
    // messages_more with has_more=false and duplicate id is ignored.
    h.ev(R"({"t":"messages_more","channel":"c1","messages":[{"id":"m0","author":"Alex","author_id":"u1","avatar":0,"color":0,"time":"Today at 1:59 PM","text":"older one","own":false,"system":false,"mentions":[],"reply":"","attachment":"","edited":false}],"has_more":false})");
    // No more history: UP at the oldest leaves the message list for the top bar/call bar.
    h.press(PRESS_UP);
    CHECK(h.count("history") == 2);
    h.press(PRESS_DOWN);  // top bar -> messages (oldest selected)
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

static void test_osk_at_and_y_send(const std::string& mod_dir) {
    // OSK '@' key: it exists at row 0, col 10 ("1234567890@") and inserts '@' into the draft.
    {
        Rig r;
        CHECK(r.init(mod_dir));
        status_online(r);
        r.ev(kDmsHome2);
        open_c1(r);
        r.clear();
        r.press(PRESS_ACCEPT);  // empty draft -> open OSK (row 1 col 0 = q)
        r.press(PRESS_UP);      // row 0 col 0 = '1'
        for (int i = 0; i < 10; ++i) r.press(PRESS_RIGHT);  // row 0 col 10 = '@'
        r.press(PRESS_ACCEPT);
        r.press(PRESS_BACK);    // closes OSK, never sends
        CHECK(r.count("send") == 0);
        r.press(PRESS_ACCEPT);  // draft "@" is non-empty -> send
        CHECK(r.last("send") == "{\"t\":\"send\",\"channel\":\"c1\",\"text\":\"@\"}");
        CHECK(r.count("send") == 1);
    }
    // Shift/caps unaffected for letters: shifted letter is uppercase (shift resets); '@' and the
    // following letter are not shifted; Y sends the mixed draft directly.
    {
        Rig r;
        CHECK(r.init(mod_dir));
        status_online(r);
        r.ev(kDmsHome2);
        open_c1(r);
        r.clear();
        r.press(PRESS_ACCEPT);  // OSK opens at row 1 col 0 ('q')
        r.press(PRESS_DOWN);    // row 2 col 0 ('a')
        r.press(PRESS_DOWN);    // row 3 col 0 (Shift)
        r.press(PRESS_ACCEPT);  // shift on
        r.press(PRESS_RIGHT);   // row 3 col 1 ('z')
        r.press(PRESS_ACCEPT);  // 'Z' (shift resets)
        r.press(PRESS_UP);      // row 2 col 1 ('s')
        r.press(PRESS_UP);      // row 1 col 1 ('w')
        r.press(PRESS_UP);      // row 0 col 1 ('2')
        for (int i = 0; i < 9; ++i) r.press(PRESS_RIGHT);  // row 0 col 10 ('@')
        r.press(PRESS_ACCEPT);  // '@'
        r.press(PRESS_DOWN);    // row 1 col 10 clamps to col 9 ('p')
        r.press(PRESS_ACCEPT);  // lowercase 'p' (shift already reset)
        CHECK(r.count("send") == 0);
        r.press(PRESS_SECOND);  // Y sends directly + closes OSK
        CHECK(r.last("send") == "{\"t\":\"send\",\"channel\":\"c1\",\"text\":\"Z@p\"}");
        CHECK(r.count("send") == 1);
        CHECK(r.count("call_start") == 0);
    }
    // '@' key also works on the sign-in token field's on-screen keyboard; SECOND there just
    // closes the keyboard (never sends a token).
    {
        Rig s;
        CHECK(s.init(mod_dir));
        s.ev(R"({"t":"status","state":"signed_out","reason":""})");
        s.press(PRESS_DOWN);    // token field
        s.press(PRESS_ACCEPT);  // open OSK
        s.press(PRESS_UP);      // row 0 col 0
        for (int i = 0; i < 10; ++i) s.press(PRESS_RIGHT);
        s.press(PRESS_ACCEPT);  // '@'
        s.press(PRESS_SECOND);  // closes OSK, does not submit
        CHECK(s.count("token_set") == 0);
        s.ui.on_text("x");
        s.key(0x0D);  // Enter submits the token
        CHECK(s.last("token_set") == "{\"t\":\"token_set\",\"token\":\"@x\"}");
    }
    // Y with OSK open and draft text: one send command, draft cleared, OSK closed, no call.
    {
        Rig r;
        CHECK(r.init(mod_dir));
        status_online(r);
        r.ev(kDmsHome2);
        open_c1(r);
        r.clear();
        r.press(PRESS_ACCEPT);     // open OSK on the empty draft
        r.ui.on_text("hi @Alex");  // real typing while the OSK is open
        r.press(PRESS_SECOND);     // Y sends directly
        CHECK(r.last("send") == "{\"t\":\"send\",\"channel\":\"c1\",\"text\":\"hi @Alex\"}");
        CHECK(r.count("send") == 1);
        CHECK(r.count("call_start") == 0);
        // OSK is closed and the draft is empty: ACCEPT on the input opens the keyboard (no send),
        // and Y with the empty draft closes it without sending or calling.
        r.clear();
        r.press(PRESS_ACCEPT);
        CHECK(r.count("send") == 0);
        r.press(PRESS_SECOND);
        CHECK(r.count("send") == 0);
        CHECK(r.count("call_start") == 0);
    }
    // Y with a draft typed on the real keyboard (OSK closed) sends directly, no call; a second
    // Y with the now-empty draft starts the DM call as before.
    {
        Rig r;
        CHECK(r.init(mod_dir));
        status_online(r);
        r.ev(kDmsHome2);
        open_c1(r);
        r.clear();
        r.ui.on_text("direct send");
        r.press(PRESS_SECOND);
        CHECK(r.last("send") == "{\"t\":\"send\",\"channel\":\"c1\",\"text\":\"direct send\"}");
        CHECK(r.count("send") == 1);
        CHECK(r.count("call_start") == 0);
        r.press(PRESS_SECOND);  // draft is now empty -> DM call shortcut
        CHECK(r.last("call_start") == "{\"t\":\"call_start\",\"channel\":\"c1\"}");
    }
    // BACK with OSK open + draft closes the keyboard without sending and keeps the draft.
    {
        Rig r;
        CHECK(r.init(mod_dir));
        status_online(r);
        r.ev(kDmsHome2);
        open_c1(r);
        r.clear();
        r.press(PRESS_ACCEPT);  // OSK
        r.ui.on_text("keep this draft");
        r.press(PRESS_BACK);
        CHECK(r.count("send") == 0);
        r.press(PRESS_ACCEPT);  // OSK closed, draft non-empty -> ACCEPT sends it
        CHECK(r.last("send") == "{\"t\":\"send\",\"channel\":\"c1\",\"text\":\"keep this draft\"}");
    }
    // Server text channel: empty-draft Y does nothing (no send, no call_start); with draft text
    // Y sends the message directly.
    {
        Rig r;
        CHECK(r.init(mod_dir));
        status_online(r);
        r.ev(kDmsHome2);
        r.press(PRESS_LEFT);
        r.press(PRESS_DOWN);
        r.press(PRESS_ACCEPT);
        r.ev(kGuildG1);
        r.press(PRESS_ACCEPT);  // general (text, can_call false)
        r.ev(R"({"t":"channel","kind":"text","id":"ch1","title":"#general","subtitle":"Vice City","icon":0,"color":0,"voice_members":[],"can_call":false,"has_more":false,"unread":0,"typing":[],"messages":[]})");
        r.clear();
        r.press(PRESS_SECOND);  // empty draft -> nothing
        CHECK(r.sent.empty());
        r.ui.on_text("in general");
        r.press(PRESS_SECOND);  // draft -> send directly
        CHECK(r.last("send") == "{\"t\":\"send\",\"channel\":\"ch1\",\"text\":\"in general\"}");
        CHECK(r.count("call_start") == 0);
        r.clear();
        r.press(PRESS_SECOND);  // empty again -> nothing
        CHECK(r.sent.empty());
    }
    // ACCEPT on Send and FIRST emoji picker still work as before.
    {
        Rig r;
        CHECK(r.init(mod_dir));
        status_online(r);
        r.ev(kDmsHome2);
        open_c1(r);
        r.clear();
        r.ui.on_text("via send button");
        r.key(0x09);  // Input -> Kbd
        r.key(0x09);  // Kbd -> Emoji
        r.key(0x09);  // Emoji -> Send
        r.press(PRESS_ACCEPT);
        CHECK(r.last("send") == "{\"t\":\"send\",\"channel\":\"c1\",\"text\":\"via send button\"}");
        r.press(PRESS_FIRST);   // emoji picker still opens
        r.press(PRESS_SECOND);  // closes the picker without sending or calling
        CHECK(r.count("call_start") == 0);
        r.press(PRESS_ACCEPT);  // empty draft -> opens OSK (picker closed)
        r.press(PRESS_BACK);    // closes OSK
        CHECK(r.count("send") == 1);
    }
}

static void test_long_word_and_url_wrapping(const std::string& mod_dir) {
    const float kMaxW = 426.0f;  // chat text column width (CHAT_TEXT_W)
    auto concat_rows = [](const std::vector<std::vector<std::string>>& rows) {
        std::string s;
        for (const auto& r : rows)
            for (const auto& it : r) s += it;
        return s;
    };

    // A long URL token wraps into >= 2 lines; concatenating row item texts in order reproduces
    // the URL exactly (no prefix accumulation / duplication) and each line fits the column.
    std::string url = "https://example.com/" + std::string(64, 'a');
    std::vector<std::vector<std::string>> rows;
    std::vector<float> widths;
    CHECK(vicord::ui_test::wrap_for_test(mod_dir, url, kMaxW, rows, widths));
    CHECK(rows.size() >= 2);
    CHECK(concat_rows(rows) == url);
    for (size_t i = 0; i < rows.size(); ++i) {
        CHECK(!rows[i].empty());
        CHECK(widths[i] <= kMaxW + 0.75f);
        CHECK(widths[i] > 100.0f);  // lines are reasonably full, not tiny growing prefixes
    }
    if (rows.size() >= 2) CHECK(rows[1].front() != rows[0].front());

    // A 70-char unbroken word behaves the same.
    std::string word(70, 'W');
    CHECK(vicord::ui_test::wrap_for_test(mod_dir, word, kMaxW, rows, widths));
    CHECK(rows.size() >= 2);
    CHECK(concat_rows(rows) == word);
    for (size_t i = 0; i < rows.size(); ++i) CHECK(widths[i] <= kMaxW + 0.75f);

    // Mixed words + long URL + following word: text before/after stays intact, the URL appears
    // once and every line fits.
    std::string url2 = "https://example.com/" + std::string(52, 'z') + "/clip.mp4";
    std::string mixed = "look at this " + url2 + " right now";
    CHECK(vicord::ui_test::wrap_for_test(mod_dir, mixed, kMaxW, rows, widths));
    CHECK(rows.size() >= 2);
    for (size_t i = 0; i < rows.size(); ++i) CHECK(widths[i] <= kMaxW + 0.75f);
    std::string all = concat_rows(rows);
    CHECK(all.compare(0, 12, "look at this") == 0);
    CHECK(all.find(url2) != std::string::npos);
    CHECK(all.find(url2, all.find(url2) + 1) == std::string::npos);  // exactly once
    CHECK(count_substr({all}, "https://") == 1);
    CHECK(all.size() >= 9 && all.compare(all.size() - 9, 9, "right now") == 0);
    CHECK(rows.front().front().find("look") != std::string::npos);

    // Short text stays on one line.
    CHECK(vicord::ui_test::wrap_for_test(mod_dir, "hello world", kMaxW, rows, widths));
    CHECK(rows.size() == 1);
    CHECK(concat_rows(rows) == "hello world");
}

static void test_voice_member_avatars_and_badge(const std::string& mod_dir) {
    // member_details with avatar image ids: parsed and requested via image_need once; avatar 0
    // and name-only members fall back without requesting an image.
    Rig r;
    CHECK(r.init(mod_dir));
    status_online(r);
    r.ev(kDmsHome2);
    r.press(PRESS_LEFT);
    r.press(PRESS_DOWN);
    r.press(PRESS_ACCEPT);
    r.ev(R"({"t":"guild","id":"g1","name":"Vice City","icon":0,"color":0,"channels":[
      {"id":"ch1","name":"general","type":"text","unread":0,"mention":0,"members":[]},
      {"id":"ch2","name":"Lobby","type":"voice","unread":0,"mention":0,"members":["Alex","Sam"],
       "member_details":[{"name":"Alex","avatar":555},{"name":"Sam","avatar":0}]},
      {"id":"ch3","name":"Legacy","type":"voice","unread":0,"mention":0,"members":["Old"]}
    ]})");
    r.clear();
    r.render();
    CHECK(count_substr(r.sent, "{\"t\":\"image_need\",\"id\":555}") == 1);
    CHECK(count_substr(r.sent, "\"id\":0}") == 0);
    std::vector<uint8_t> img(4 * 4 * 4, 200);
    r.ui.apply_image(555, 4, 4, img);
    r.clear();
    r.render();
    CHECK(r.count("image_need") == 0);  // cached now, no further requests

    // Server rail voice badge: voice_active=true draws a green badge with a white speaker
    // glyph at the server icon's top-right; voice_active=false does not.
    Rig b;
    CHECK(b.init(mod_dir));
    status_online(b);
    b.ev(R"({"t":"dms_home","you":{"id":"1","name":"n","display":"N","avatar":0,"status":"online","unread":0},
      "servers":[{"id":"g1","name":"Voice","icon":0,"color":0,"unread":0,"mention":0,"voice_active":true},
                 {"id":"g2","name":"Quiet","icon":0,"color":0,"unread":0,"mention":0,"voice_active":false}],
      "items":[]})");
    b.render();
    auto px = [&](int x, int y, int& r_, int& g_, int& bl_) {
        const uint8_t* p = b.ui.pixels() + (static_cast<size_t>(y) * SCREEN_W + x) * 4;
        r_ = p[0];
        g_ = p[1];
        bl_ = p[2];
    };
    int green = 0, white = 0, white2 = 0;
    for (int y = 86; y < 112; ++y) {
        for (int x = 52; x < 76; ++x) {
            int rr, gg, bb;
            px(x, y, rr, gg, bb);
            if (gg > 110 && rr < 110 && bb < 140) ++green;
            if (rr > 210 && gg > 210 && bb > 210) ++white;
        }
    }
    for (int y = 153; y < 179; ++y) {
        for (int x = 52; x < 76; ++x) {
            int rr, gg, bb;
            px(x, y, rr, gg, bb);
            if (rr > 210 && gg > 210 && bb > 210) ++white2;
        }
    }
    CHECK(green > 40);
    CHECK(white > 4);
    CHECK(white2 == 0);
}

static void test_open_conversation_public_api(const std::string& mod_dir) {
    // From Home while online: open_conversation sends open channel + mark_read, focuses the
    // composer with an empty draft, and a channel event populates the screen.
    Rig r;
    CHECK(r.init(mod_dir));
    status_online(r);
    r.ev(kDmsHome2);
    r.clear();
    r.ui.open_conversation("c42");
    CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"channel\",\"id\":\"c42\"}");
    CHECK(r.last("mark_read") == "{\"t\":\"mark_read\",\"channel\":\"c42\"}");
    CHECK(r.ui.dirty());
    CHECK(r.ui.wants_text());
    r.ui.on_text("hi there");
    r.render();
    r.ev(R"({"t":"channel","kind":"text","id":"c42","title":"#secret","subtitle":"Vice City","icon":0,"color":0,"voice_members":[],"can_call":false,"has_more":false,"unread":2,"typing":[],"messages":[{"id":"s1","author":"Alex","author_id":"u1","avatar":0,"color":0,"time":"Today at 5:00 PM","text":"**fresh** channel message","own":false,"system":false,"mentions":[],"reply":"","attachment":"","edited":false}]})");
    r.render();
    r.clear();
    r.ui.on_edit_key(0x0D, 0, 0, T0 + 1000);
    CHECK(r.last("send") == "{\"t\":\"send\",\"channel\":\"c42\",\"text\":\"hi there\"}");
    // BACK returns to Messages (opened from Home) and sends open dms.
    r.clear();
    r.press(PRESS_BACK);
    CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"dms\"}");

    // Draft is cleared when opening via the public API.
    r.clear();
    r.ui.open_conversation("c1");
    CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"channel\",\"id\":\"c1\"}");
    r.ui.on_text("stale draft");
    r.press(PRESS_BACK);
    CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"dms\"}");
    r.clear();
    r.ui.open_conversation("c1");
    r.clear();
    r.press(PRESS_ACCEPT);  // ACCEPT on input: empty draft opens the keyboard, sends nothing
    CHECK(r.count("send") == 0);
    r.press(PRESS_SECOND);  // close OSK
    // on_closed + on_opened still re-sends open channel for the chat on screen.
    r.clear();
    r.ui.on_closed(1 /* away */, T0 + 2000);
    CHECK(r.count("app_closed") == 1);
    r.clear();
    r.ui.on_opened(T0 + 3000);
    CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"channel\",\"id\":\"c1\"}");
    CHECK(r.last("mark_read") == "{\"t\":\"mark_read\",\"channel\":\"c1\"}");
    CHECK(r.ui.wants_text());

    // Called from a closed state (app_open false after on_closed): switches + sends, and the
    // following on_opened re-sends the open channel.
    {
        Rig c;
        CHECK(c.init(mod_dir));
        status_online(c);
        c.ev(kDmsHome2);
        c.ui.on_closed(1 /* away */, T0 + 5000);
        CHECK(!c.ui.app_open());
        c.clear();
        c.ui.open_conversation("c77");
        CHECK(c.last("open") == "{\"t\":\"open\",\"view\":\"channel\",\"id\":\"c77\"}");
        CHECK(c.last("mark_read") == "{\"t\":\"mark_read\",\"channel\":\"c77\"}");
        CHECK(c.ui.wants_text());
        c.clear();
        c.ui.on_opened(T0 + 6000);
        CHECK(c.ui.app_open());
        CHECK(c.last("open") == "{\"t\":\"open\",\"view\":\"channel\",\"id\":\"c77\"}");
        CHECK(c.last("mark_read") == "{\"t\":\"mark_read\",\"channel\":\"c77\"}");
        c.ev(R"({"t":"channel","kind":"dm","id":"c77","title":"Nova","subtitle":"online","icon":0,"color":0,"voice_members":[],"can_call":true,"has_more":false,"unread":0,"typing":[],"messages":[]})");
        c.render();
        c.ui.on_text("hey nova");
        c.ui.on_edit_key(0x0D, 0, 0, T0 + 6100);
        CHECK(c.last("send") == "{\"t\":\"send\",\"channel\":\"c77\",\"text\":\"hey nova\"}");
    }

    // Not online: screen/id still switch (dirty, no commands); the next online status resyncs.
    {
        Rig o;
        CHECK(o.init(mod_dir));
        o.clear();
        o.ui.open_conversation("c99");
        CHECK(o.sent.empty());
        CHECK(o.ui.dirty());
        CHECK(o.ui.wants_text());
        o.clear();
        status_online(o, false);
        CHECK(o.last("open") == "{\"t\":\"open\",\"view\":\"channel\",\"id\":\"c99\"}");
        CHECK(o.last("mark_read") == "{\"t\":\"mark_read\",\"channel\":\"c99\"}");
    }

    // Opened from a server channel list: BACK returns to that guild view (open guild id).
    {
        Rig g;
        CHECK(g.init(mod_dir));
        status_online(g);
        g.ev(kDmsHome2);
        g.press(PRESS_LEFT);
        g.press(PRESS_DOWN);
        g.press(PRESS_ACCEPT);
        g.ev(kGuildG1);
        g.clear();
        g.ui.open_conversation("ch7");
        CHECK(g.last("open") == "{\"t\":\"open\",\"view\":\"channel\",\"id\":\"ch7\"}");
        g.clear();
        g.press(PRESS_BACK);
        CHECK(g.last("open") == "{\"t\":\"open\",\"view\":\"guild\",\"id\":\"g1\"}");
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

static void test_media_messages_and_animations(const std::string& mod_dir) {
    Rig r;
    CHECK(r.init(mod_dir));
    status_online(r);
    r.ev(kDmsHome2);
    r.press(PRESS_DOWN);
    r.press(PRESS_ACCEPT);
    // Synthetic channel snapshot with a photo message and a media-only GIF message.
    r.ev(R"({"t":"channel","kind":"dm","id":"c1","title":"Alex","subtitle":"online","icon":0,"color":0,
      "voice_members":[],"can_call":true,"has_more":false,"unread":0,"typing":[],
      "messages":[
        {"id":"mm1","author":"Alex","author_id":"u1","avatar":0,"color":0,"time":"Today at 2:12 PM","text":"look at this","own":false,"system":false,"mentions":[],"reply":"","attachment":"","media":[{"id":601,"kind":"photo","width":400,"height":300}],"edited":false},
        {"id":"mm2","author":"Alex","author_id":"u1","avatar":0,"color":0,"time":"Today at 2:13 PM","text":"","own":false,"system":false,"mentions":[],"reply":"","attachment":"","media":[{"id":602,"kind":"gif","width":300,"height":300}],"edited":false}
      ]})");
    r.clear();
    r.render();
    // Photo/GIF placeholders request their images once each via image_need.
    CHECK(r.count("image_need") >= 1);
    CHECK(count_substr(r.sent, "\"t\":\"image_need\",\"id\":601") == 1);
    CHECK(count_substr(r.sent, "\"t\":\"image_need\",\"id\":602") == 1);
    CHECK(count_substr(r.sent, "\"t\":\"image_need\",\"id\":0") == 0);
    r.render();
    CHECK(count_substr(r.sent, "\"t\":\"image_need\",\"id\":601") == 1);

    // More than 4 media items are tolerated; layout/render only use the first 4.
    {
        Rig m;
        CHECK(m.init(mod_dir));
        status_online(m);
        m.ev(kDmsHome2);
        m.press(PRESS_DOWN);
        m.press(PRESS_ACCEPT);
        m.ev(R"({"t":"channel","kind":"dm","id":"c1","title":"Alex","subtitle":"online","icon":0,"color":0,
          "voice_members":[],"can_call":true,"has_more":false,"unread":0,"typing":[],
          "messages":[{"id":"mm3","author":"Alex","author_id":"u1","avatar":0,"color":0,"time":"Today at 2:14 PM","text":"five media","own":false,"system":false,"mentions":[],"reply":"","attachment":"","media":[{"id":604,"width":100,"height":200},{"id":605,"kind":"photo"},{"id":606,"kind":"photo"},{"id":607,"kind":"gif"},{"id":608,"kind":"gif"}],"edited":false}]})");
        m.clear();
        m.render();
        CHECK(count_substr(m.sent, "\"t\":\"image_need\",\"id\":608") == 0);
        m.render();
    }

    // Before any animation arrives, animating() is false.
    CHECK(!r.ui.animating());

    // Apply a synthetic 4x4 red photo: render still works and colored pixels appear in chat.
    std::vector<uint8_t> red(4 * 4 * 4);
    for (size_t i = 0; i < 16; ++i) {
        red[i * 4 + 0] = 235;
        red[i * 4 + 1] = 50;
        red[i * 4 + 2] = 45;
        red[i * 4 + 3] = 255;
    }
    r.ui.apply_image(601, 4, 4, red);
    r.render();
    int red_px = 0;
    {
        const uint8_t* p = r.ui.pixels();
        for (int y = 72; y < 912; ++y) {
            for (int x = 60; x < 504; ++x) {
                const uint8_t* q = p + (static_cast<size_t>(y) * SCREEN_W + x) * 4;
                if (q[0] > 180 && q[1] < 100 && q[2] < 100) ++red_px;
            }
        }
    }
    CHECK(red_px > 500);
    // The photo image was requested once and not again after apply_image.
    CHECK(count_substr(r.sent, "\"t\":\"image_need\",\"id\":601") == 1);

    // Apply an animation (3 frames, distinct colors) for the GIF media item.
    std::vector<uint8_t> frames(3 * 4 * 4 * 4);
    const uint8_t colors[3][3] = {{240, 40, 40}, {40, 220, 60}, {50, 70, 240}};
    for (int f = 0; f < 3; ++f) {
        for (int i = 0; i < 16; ++i) {
            size_t at = (static_cast<size_t>(f) * 16 + i) * 4;
            frames[at + 0] = colors[f][0];
            frames[at + 1] = colors[f][1];
            frames[at + 2] = colors[f][2];
            frames[at + 3] = 255;
        }
    }
    std::vector<uint16_t> durations = {200, 200, 200};
    r.ui.apply_animation(602, 4, 4, durations, frames);
    CHECK(r.ui.animating());
    r.render(T0 + 1000);
    r.render(T0 + 1200);
    // Scrolling with media rows doesn't crash and contributes height.
    r.press(PRESS_UP);
    r.press(PRESS_UP);
    r.render(T0 + 1300);
    r.press(PRESS_DOWN);
    r.render(T0 + 1400);
    r.press(PRESS_DOWN);
    r.render(T0 + 1500);

    // Invalid animation payloads are ignored (existing animation stays active).
    r.ui.apply_animation(602, 4, 4, {100}, std::vector<uint8_t>(10, 0));
    r.ui.apply_animation(0, 4, 4, {100}, frames);
    r.ui.apply_animation(609, 4, 4, {}, frames);
    CHECK(r.ui.animating());
    // A static image for the same id supersedes the animation; re-applying animation supersedes
    // the static image again.
    std::vector<uint8_t> yellow(4 * 4 * 4, 255);
    for (int i = 0; i < 16; ++i) {
        yellow[i * 4 + 0] = 240;
        yellow[i * 4 + 1] = 220;
        yellow[i * 4 + 2] = 40;
    }
    r.ui.apply_image(602, 4, 4, yellow);
    CHECK(!r.ui.animating());
    r.ui.apply_animation(602, 4, 4, durations, frames);
    CHECK(r.ui.animating());
    // apply_animation erased requested_images_ / static cache for that id and does not re-request.
    r.clear();
    r.render(T0 + 1600);
    CHECK(count_substr(r.sent, "\"t\":\"image_need\",\"id\":602") == 0);

    // Leaving Chat (Esc) makes animating() false even while the animation remains cached.
    r.key(0x1B);
    CHECK(!r.ui.animating());
    r.render(T0 + 1700);
    // Reopen c1 with only text: animating() stays false.
    r.press(PRESS_ACCEPT);
    r.ev(R"({"t":"channel","kind":"dm","id":"c1","title":"Alex","subtitle":"online","icon":0,"color":0,
      "voice_members":[],"can_call":true,"has_more":false,"unread":0,"typing":[],
      "messages":[{"id":"t1","author":"Alex","author_id":"u1","avatar":0,"color":0,"time":"Today at 2:12 PM","text":"just text","own":false,"system":false,"mentions":[],"reply":"","attachment":"","edited":false}]})");
    r.render();
    CHECK(!r.ui.animating());

    // Plus in a fresh chat (focus defaults to Input -> LEFT -> Plus) emits attach_open.
    r.key(0x1B);
    r.press(PRESS_ACCEPT);
    r.ev(R"({"t":"channel","kind":"text","id":"c1","title":"general","subtitle":"Vice City","icon":0,"color":0,
      "voice_members":[],"can_call":false,"has_more":false,"unread":0,"typing":[],
      "messages":[{"id":"t2","author":"Alex","author_id":"u1","avatar":0,"color":0,"time":"Today at 2:12 PM","text":"hi","own":false,"system":false,"mentions":[],"reply":"","attachment":"","edited":false}]})");
    r.clear();
    r.press(PRESS_LEFT);
    r.press(PRESS_ACCEPT);
    CHECK(r.last("attach_open") == "{\"t\":\"attach_open\",\"channel\":\"c1\"}");

    // Animation cache is bounded to 16 entries (LRU eviction drops the oldest animation).
    {
        Rig e;
        CHECK(e.init(mod_dir));
        status_online(e);
        e.ev(kDmsHome2);
        e.press(PRESS_DOWN);
        e.press(PRESS_ACCEPT);
        e.ev(R"({"t":"channel","kind":"dm","id":"c1","title":"Alex","subtitle":"online","icon":0,"color":0,
          "voice_members":[],"can_call":true,"has_more":false,"unread":0,"typing":[],
          "messages":[{"id":"a1","author":"Alex","author_id":"u1","avatar":0,"color":0,"time":"Today at 2:12 PM","text":"","own":false,"system":false,"mentions":[],"reply":"","attachment":"","media":[{"id":700,"kind":"gif","width":4,"height":4}],"edited":false}]})");
        std::vector<uint8_t> f(2 * 4 * 4 * 4, 200);
        e.ui.apply_animation(700, 4, 4, {100, 100}, f);
        CHECK(e.ui.animating());
        for (uint32_t id = 800; id < 815; ++id) e.ui.apply_animation(id, 4, 4, {100, 100}, f);
        CHECK(e.ui.animating());  // 700 is still among the 16 newest entries
        e.ui.apply_animation(815, 4, 4, {100, 100}, f);
        CHECK(!e.ui.animating());  // 700 is now the evicted 17th-oldest entry
        e.render();
    }
}

// AC25: the call bar (when active) and the You Bar are the top and bottom components of the
// server rail column — reachable from the rail without walking/scrolling the DM or channel list.
static void test_rail_components_navigation(const std::string& mod_dir) {
    Rig r;
    CHECK(r.init(mod_dir));
    status_online(r);
    r.ev(kDmsHome2);
    r.ev("{\"t\":\"call\",\"state\":\"connected\",\"kind\":\"dm\",\"id\":\"c1\",\"title\":\"Alex\","
         "\"subtitle\":\"Voice call\",\"guild\":\"\",\"channel\":\"\",\"participants\":[],"
         "\"started_at\":" + std::to_string(T0) + ",\"muted\":false,\"privacy_code\":\"\"}");
    r.render();

    // Rail top = call bar when a call is active: pane -> LEFT (rail, Messages icon) -> UP.
    r.press(PRESS_LEFT);
    r.press(PRESS_UP);
    r.press(PRESS_RIGHT);   // mute -> hang up
    r.clear();
    r.press(PRESS_ACCEPT);
    CHECK(r.last("call_hangup") == "{\"t\":\"call_hangup\"}");
    // hangup leaves the call bar focus; ACCEPT now activates the rail item (Messages icon).
    r.clear();
    r.press(PRESS_ACCEPT);
    CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"dms\"}");  // still on rail_sel_ 0, not pane

    // Rail bottom = You Bar: LEFT to rail, DOWN through 2 servers, one more DOWN -> You Bar.
    r.press(PRESS_LEFT);
    r.press(PRESS_DOWN);  // g1
    r.press(PRESS_DOWN);  // g2 (last server)
    r.press(PRESS_DOWN);  // You Bar (no DM-list traversal)
    r.clear();
    r.press(PRESS_ACCEPT);  // Profile
    r.render();
    r.press(PRESS_ACCEPT);  // Profile row 0 = Reconnect
    CHECK(r.last("reconnect") == "{\"t\":\"reconnect\"}");

    // BACK returns to the You Bar; UP from there goes to the last rail server (g2), not the pane.
    r.clear();
    r.press(PRESS_BACK);
    r.press(PRESS_UP);
    r.clear();
    r.press(PRESS_ACCEPT);
    CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"guild\",\"id\":\"g2\"}");
    r.ev(R"({"t":"guild","id":"g2","name":"Rockers","icon":0,"color":0,"channels":[]})");
    r.render();

    // Guild screen: rail UP at top enters the call bar; DOWN past the last server enters You Bar;
    // UP from You Bar returns to the bottom rail item.
    r.press(PRESS_LEFT);    // pane -> rail (g2 selected)
    r.press(PRESS_UP);      // g1
    r.press(PRESS_UP);      // Messages icon (rail_sel_ 0)
    r.press(PRESS_UP);      // call bar
    r.press(PRESS_DOWN);    // leave call bar back to rail
    r.press(PRESS_DOWN);    // g1
    r.press(PRESS_DOWN);    // g2 (last)
    r.press(PRESS_DOWN);    // You Bar
    r.press(PRESS_UP);      // back to g2
    r.clear();
    r.press(PRESS_ACCEPT);
    CHECK(r.last("open") == "{\"t\":\"open\",\"view\":\"guild\",\"id\":\"g2\"}");

    // Existing pane path still works: DOWN past the last DM reaches the You Bar.
    Rig p;
    CHECK(p.init(mod_dir));
    status_online(p);
    p.ev(kDmsHome2);
    p.press(PRESS_DOWN);  // c1
    p.press(PRESS_DOWN);  // c2
    p.press(PRESS_DOWN);  // You Bar
    p.clear();
    p.press(PRESS_ACCEPT);  // Profile
    p.press(PRESS_ACCEPT);  // Reconnect
    CHECK(p.last("reconnect") == "{\"t\":\"reconnect\"}");
}

// AC28-AC30: reactions toggle, reply banner/send/cancel, forward picker/send, custom emoji
// insertion + Server tab in the picker.
static void test_reactions_reply_forward_custom_emoji(const std::string& mod_dir) {
    Rig r;
    CHECK(r.init(mod_dir));
    status_online(r);
    r.ev(kDmsHome2);
    r.press(PRESS_DOWN);  // c1
    r.press(PRESS_ACCEPT);
    const std::string rich_channel =
        R"({"t":"channel","kind":"dm","id":"c1","title":"Alex","subtitle":"online","icon":0,"color":0,)"
        R"("voice_members":[],"can_call":true,"has_more":false,"unread":0,"typing":[],)"
        R"("emojis":[{"id":"9001","name":"party","animated":true,"image":701}],)"
        R"("messages":[)"
        R"({"id":"m1","author":"Alex","author_id":"u1","avatar":0,"color":0,"time":"Today at 2:12 PM",)"
        R"("text":"hello <a:party:9001> there","own":false,"system":false,"mentions":[],"reply":"",)"
        R"("reply_id":"","reply_text":"","attachment":"","edited":false,)"
        R"("custom_emojis":[{"id":"9001","name":"party","animated":true,"image":701}],)"
        R"("reactions":[{"emoji":{"name":"👍"},"count":2,"me":false,"me_burst":false,"image":0,"animated":false}]},)"
        R"({"id":"m2","author":"Alex","author_id":"u1","avatar":0,"color":0,"time":"Today at 2:13 PM",)"
        R"("text":"second <a:party:9001>","own":false,"system":false,"mentions":[],"reply":"Alex",)"
        R"("reply_id":"m1","reply_text":"hello","attachment":"","edited":false,)"
        R"("reactions":[{"emoji":{"id":"9001","name":"party"},"count":1,"me":true,"me_burst":false,"image":701,"animated":true}],)"
        R"("forwarded":true,"forwarded_from":"#general"})"
        R"(]})";
    r.ev(rich_channel);
    r.clear();
    r.render();
    // Custom emoji images in the chat/reaction are requested lazily via image_need.
    CHECK(count_substr(r.sent, "\"t\":\"image_need\",\"id\":701") == 1);

    // AC31: UP enters the message list with the newest message already highlighted; ACCEPT
    // opens its action sheet directly (no separate selection step).
    r.press(PRESS_UP);
    r.press(PRESS_ACCEPT);          // message actions for highlighted m2 (default React)
    r.press(PRESS_RIGHT);           // Reply
    r.press(PRESS_ACCEPT);          // start reply
    r.text("my reply");
    r.press(PRESS_SECOND);          // Y sends draft directly
    CHECK(r.last("send") == "{\"t\":\"send\",\"channel\":\"c1\",\"text\":\"my reply\",\"reply_to\":\"m2\"}");

    // Reply cancel: BACK on the composer cancels the reply, leaving a plain send.
    r.press(PRESS_UP);             // selects newest m2
    r.press(PRESS_ACCEPT);
    r.press(PRESS_RIGHT);
    r.press(PRESS_ACCEPT);          // start reply
    r.press(PRESS_BACK);            // cancel reply (stay in chat)
    r.text("plain");
    r.press(PRESS_SECOND);
    CHECK(r.last("send") == "{\"t\":\"send\",\"channel\":\"c1\",\"text\":\"plain\"}");

    // React with a server custom emoji: picker React mode -> X switches to Server tab ->
    // ACCEPT toggles m2's existing 'party' reaction off (add=false because me=true).
    r.press(PRESS_UP);             // select newest m2
    r.press(PRESS_ACCEPT);          // actions
    r.press(PRESS_ACCEPT);          // React -> picker React mode
    r.press(PRESS_FIRST);           // X -> Server tab
    r.clear();
    r.press(PRESS_ACCEPT);
    CHECK(r.last("react") ==
          "{\"t\":\"react\",\"channel\":\"c1\",\"message\":\"m2\",\"emoji\":{\"id\":\"9001\",\"name\":\"party\"},\"add\":false}");

    // React with a Unicode emoji on m1: UP moves the highlighted selection from m2 to m1.
    r.press(PRESS_UP);
    r.press(PRESS_ACCEPT);          // actions
    r.press(PRESS_ACCEPT);          // React
    r.clear();
    r.press(PRESS_ACCEPT);          // first Unicode emoji
    {
        std::string cmd = r.last("react");
        CHECK(!cmd.empty());
        JsonValue v = Rig::parse(cmd);
        CHECK(v.str("t") == "react");
        CHECK(v.str("channel") == "c1");
        CHECK(v.str("message") == "m1");
        const JsonValue* em = v.get("emoji");
        CHECK(em && em->is_object() && !em->str("name").empty());
        CHECK(v.flag("add", false) == true);
    }

    // Insert a server custom emoji from the picker's Server tab (X toggles tab).
    r.press(PRESS_BACK);            // messages -> composer
    r.press(PRESS_FIRST);           // picker Insert (Unicode tab)
    r.press(PRESS_FIRST);           // Server tab
    r.press(PRESS_ACCEPT);          // append <a:party:9001>
    r.press(PRESS_SECOND);          // close picker
    r.press(PRESS_SECOND);          // send draft
    CHECK(r.last("send") == "{\"t\":\"send\",\"channel\":\"c1\",\"text\":\"<a:party:9001>\"}");

    // Forward m2 to the second DM in the destination picker.
    r.press(PRESS_UP);              // messages (newest m2 highlighted)
    r.press(PRESS_ACCEPT);          // actions
    r.press(PRESS_RIGHT);           // Reply
    r.press(PRESS_RIGHT);           // Forward
    r.press(PRESS_ACCEPT);          // forward picker
    r.press(PRESS_DOWN);            // target 0 (c1) -> 1 (c2)
    r.clear();
    r.press(PRESS_ACCEPT);
    CHECK(r.last("forward") == "{\"t\":\"forward\",\"channel\":\"c1\",\"message\":\"m2\",\"targets\":[\"c2\"]}");

    // Forward picker cancel with BACK does not emit.
    r.clear();
    r.press(PRESS_UP);
    r.press(PRESS_ACCEPT);
    r.press(PRESS_RIGHT);
    r.press(PRESS_RIGHT);
    r.press(PRESS_ACCEPT);
    r.press(PRESS_BACK);
    CHECK(r.count("forward") == 0);
    // Picker Server tab is unavailable in a DM without emojis (X does nothing, stays Unicode).
    Rig d;
    CHECK(d.init(mod_dir));
    status_online(d);
    d.ev(kDmsHome2);
    d.press(PRESS_DOWN);
    d.press(PRESS_ACCEPT);
    d.ev(channel_c1_json());
    d.press(PRESS_FIRST);           // picker Insert
    d.press(PRESS_FIRST);           // no server emojis -> still Unicode tab
    d.press(PRESS_ACCEPT);
    d.press(PRESS_SECOND);          // close picker
    d.press(PRESS_SECOND);          // send inserted Unicode emoji
    CHECK(d.count("send") == 1);
    CHECK(d.last("send").find("\"t\":\"send\"") != std::string::npos);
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
    test_osk_at_and_y_send(mod_dir);
    test_long_word_and_url_wrapping(mod_dir);
    test_voice_member_avatars_and_badge(mod_dir);
    test_open_conversation_public_api(mod_dir);
    test_image_cache_and_image_need(mod_dir);
    test_media_messages_and_animations(mod_dir);
    test_rail_components_navigation(mod_dir);
    test_reactions_reply_forward_custom_emoji(mod_dir);

    if (g_failed) {
        std::fprintf(stderr, "ui_tests: %d/%d checks failed\n", g_failed, g_checks);
        return 1;
    }
    std::printf("ui_tests: all %d checks passed\n", g_checks);
    return 0;
}
