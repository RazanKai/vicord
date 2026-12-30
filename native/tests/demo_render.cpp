// Renders the Vicord UI fixture screens to PNGs in <out_dir>/ and writes <mod_dir>/icon.png.
// Usage: demo_render <mod_dir> <out_dir>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "icons.hpp"
#include "json.hpp"
#include "ui.hpp"

using namespace vicord;

namespace {

void send_event(Ui& ui, const char* json) {
    bool ok = false;
    JsonValue v = JsonValue::parse(json, &ok);
    if (!ok) {
        std::fprintf(stderr, "bad fixture JSON: %.80s\n", json);
        return;
    }
    ui.apply_event(v);
}

// Synthetic avatar/server icon images (stand-ins for helper-fetched real images).
std::vector<uint8_t> make_gradient_image(int w, int h, Color a, Color b, int style) {
    std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float t = (static_cast<float>(x + y) / static_cast<float>(w + h));
            float r = a.r + (b.r - a.r) * t;
            float g = a.g + (b.g - a.g) * t;
            float bl = a.b + (b.b - a.b) * t;
            float fx = (static_cast<float>(x) / w - 0.5f) * 2.0f;
            float fy = (static_cast<float>(y) / h - 0.5f) * 2.0f;
            if (style == 0) {
                // stylised face: lighter head circle + eyes
                float d = fx * fx + (fy + 0.1f) * (fy + 0.1f);
                if (d < 0.42f) {
                    r = r * 0.35f + 255 * 0.65f;
                    g = g * 0.35f + 245 * 0.65f;
                    bl = bl * 0.35f + 235 * 0.65f;
                }
                if ((fx + 0.28f) * (fx + 0.28f) + (fy + 0.18f) * (fy + 0.18f) < 0.018f ||
                    (fx - 0.28f) * (fx - 0.28f) + (fy + 0.18f) * (fy + 0.18f) < 0.018f) {
                    r = 35; g = 30; bl = 40;
                }
            } else {
                // stylised palm / wave motif
                float stripe = std::sin((fx * 1.8f + fy * 1.1f) * 3.14159f);
                if (stripe > 0.72f) {
                    r = 255; g = 250; bl = 240;
                }
            }
            size_t at = (static_cast<size_t>(y) * w + x) * 4;
            px[at + 0] = static_cast<uint8_t>(r < 0 ? 0 : (r > 255 ? 255 : r));
            px[at + 1] = static_cast<uint8_t>(g < 0 ? 0 : (g > 255 ? 255 : g));
            px[at + 2] = static_cast<uint8_t>(bl < 0 ? 0 : (bl > 255 ? 255 : bl));
            px[at + 3] = 255;
        }
    }
    return px;
}

void apply_fixture_images(Ui& ui) {
    ui.apply_image(201, 64, 64, make_gradient_image(64, 64, rgb(240, 120, 60), rgb(200, 55, 120), 0));
    ui.apply_image(202, 64, 64, make_gradient_image(64, 64, rgb(40, 170, 150), rgb(80, 100, 220), 0));
    ui.apply_image(301, 64, 64, make_gradient_image(64, 64, rgb(40, 90, 200), rgb(120, 60, 200), 1));
    ui.apply_image(204, 64, 64, make_gradient_image(64, 64, rgb(235, 69, 158), rgb(120, 60, 200), 1));
    // Synthetic chat photo + 3-frame animated GIF (stand-ins for helper image/animation frames).
    ui.apply_image(701, 240, 180, make_gradient_image(240, 180, rgb(240, 130, 60), rgb(60, 140, 220), 1));
    ui.apply_image(703, 48, 48, make_gradient_image(48, 48, rgb(240, 180, 40), rgb(240, 90, 60), 0));
    {
        const int w = 160, h = 120, fc = 3;
        std::vector<uint16_t> durations = {350, 350, 350};
        std::vector<uint8_t> frames(static_cast<size_t>(fc) * w * h * 4);
        const Color a[3] = {rgb(240, 120, 60), rgb(40, 170, 150), rgb(90, 100, 220)};
        const Color b[3] = {rgb(200, 55, 120), rgb(80, 100, 220), rgb(235, 69, 158)};
        for (int f = 0; f < fc; ++f) {
            std::vector<uint8_t> img = make_gradient_image(w, h, a[f], b[f], f == 1 ? 0 : 1);
            std::memcpy(frames.data() + static_cast<size_t>(f) * w * h * 4, img.data(), img.size());
        }
        ui.apply_animation(702, static_cast<uint16_t>(w), static_cast<uint16_t>(h), durations, frames);
    }
}

// ---- shared fixture data ----
const char* kAccount =
    "\"account\":{\"id\":\"1001\",\"name\":\"nazar\",\"display\":\"Nazar\",\"avatar\":0,\"status\":\"online\",\"color\":0}";

std::string status_online() { return std::string("{\"t\":\"status\",\"state\":\"online\",\"reason\":\"\",") + kAccount + "}"; }

const char* kDmsHome = R"({"t":"dms_home",
  "you":{"id":"1001","name":"nazar","display":"Nazar","avatar":0,"status":"online","unread":0},
  "servers":[
    {"id":"g1","name":"Vice City","icon":301,"color":0,"unread":0,"mention":0,"voice_active":true},
    {"id":"g2","name":"GTA Online","icon":0,"color":0,"unread":2,"mention":0},
    {"id":"g3","name":"Rockstar","icon":0,"color":15902174,"unread":4,"mention":3},
    {"id":"g4","name":"Devs","icon":0,"color":15774258,"unread":0,"mention":0,"voice_active":true},
    {"id":"g5","name":"Music","icon":0,"color":10182292,"unread":0,"mention":0},
    {"id":"g6","name":"Speedrun","icon":0,"color":24060,"unread":0,"mention":0},
    {"id":"g7","name":"Night City","icon":0,"color":15774258,"unread":1,"mention":0},
    {"id":"g8","name":"Retro","icon":0,"color":2359300,"unread":0,"mention":0},
    {"id":"g9","name":"Modding","icon":0,"color":15902174,"unread":0,"mention":0},
    {"id":"g10","name":"Art","icon":0,"color":2359300,"unread":0,"mention":0},
    {"id":"g11","name":"Crew","icon":0,"color":15774258,"unread":0,"mention":0},
    {"id":"g12","name":"Anime","icon":0,"color":15902174,"unread":0,"mention":0}
  ],
  "items":[
    {"id":"c1","name":"Alex","is_group":false,"icon":201,"color":0,"status":"online","preview":"yo are we still on for tonight? bring snacks 🍕","time":"14:32","unread":2,"mention":false},
    {"id":"c2","name":"Sam","is_group":false,"icon":0,"color":2359300,"status":"idle","preview":"gg wp","time":"13:05","unread":0,"mention":false},
    {"id":"c3","name":"Design Squad","is_group":true,"icon":0,"color":15902174,"status":"","preview":"Maya: pushed the new Onyx mockups ✨","time":"12:40","unread":5,"mention":true},
    {"id":"c4","name":"Maya","is_group":false,"icon":0,"color":15774258,"status":"dnd","preview":"can you review my PR when you get a sec?","time":"11:18","unread":0,"mention":false},
    {"id":"c5","name":"Jo","is_group":false,"icon":0,"color":1885948,"status":"offline","preview":"You: sounds good, see you there","time":"Yesterday","unread":0,"mention":false},
    {"id":"c6","name":"GTA VI Leaks","is_group":true,"icon":0,"color":15902174,"status":"","preview":"Chris: the trailer drops friday 👀","time":"Yesterday","unread":12,"mention":false},
    {"id":"c7","name":"Lena","is_group":false,"icon":0,"color":10182292,"status":"online","preview":"🎮 party at 9?","time":"Mon","unread":0,"mention":false}
  ]})";

const char* kFriends = R"({"t":"friends","items":[
  {"id":"u1","name":"Alex","avatar":201,"status":"online","activity":"Playing Grand Theft Auto VI"},
  {"id":"u2","name":"Sam","avatar":0,"status":"idle","activity":"Listening to Spotify"},
  {"id":"u3","name":"Maya","avatar":0,"status":"dnd","activity":"Designing in Figma"},
  {"id":"u4","name":"Jo","avatar":0,"status":"offline","activity":""},
  {"id":"u5","name":"Lena","avatar":0,"status":"online","activity":"Vice City roleplay"},
  {"id":"u6","name":"Chris","avatar":0,"status":"online","activity":"Streaming GTA VI"},
  {"id":"u7","name":"Priya","avatar":0,"status":"offline","activity":""}
]})";

const char* kGuild = R"({"t":"guild","id":"g1","name":"Vice City","icon":301,"color":0,"channels":[
  {"id":"ch0","name":"TEXT CHANNELS","type":"category","unread":0,"mention":0,"members":[]},
  {"id":"ch1","name":"general","type":"text","unread":3,"mention":1,"members":[]},
  {"id":"ch2","name":"announcements","type":"text","unread":0,"mention":0,"members":[]},
  {"id":"ch3","name":"clips-and-screenshots","type":"text","unread":1,"mention":0,"members":[]},
  {"id":"ch4","name":"Lobby","type":"voice","unread":0,"mention":0,"members":["Alex","Sam"],
   "member_details":[{"name":"Alex","avatar":202},{"name":"Sam","avatar":0}]},
  {"id":"ch5","name":"Chill Hangout","type":"voice","unread":0,"mention":0,"members":["Maya"],
   "member_details":[{"name":"Maya","avatar":0}]},
  {"id":"ch6","name":"STAFF","type":"category","unread":0,"mention":0,"members":[]},
  {"id":"ch7","name":"mod-chat","type":"text","unread":0,"mention":0,"members":[]},
  {"id":"ch8","name":"Staff Voice","type":"voice","unread":0,"mention":0,"members":[]}
]})";

const char* kChannelAlex = R"({"t":"channel","kind":"dm","id":"c1","title":"Alex","subtitle":"online","icon":201,"color":0,
  "voice_members":[],"can_call":true,"has_more":true,"unread":2,"typing":["Alex"],
  "messages":[
    {"id":"m1","author":"Alex","author_id":"u1","avatar":201,"color":0,"time":"Today at 2:12 PM","text":"**yo!** are we still on for *tonight*? 🎮","own":false,"system":false,"mentions":[],"reply":"","attachment":"","edited":false},
    {"id":"m2","author":"Alex","author_id":"u1","avatar":201,"color":0,"time":"Today at 2:13 PM","text":"I found a sick spot for the heist 👀 use `vault code 0420` and don't tell anyone","own":false,"system":false,"mentions":[],"reply":"","attachment":"","edited":false},
    {"id":"m3","author":"Nazar","author_id":"1001","avatar":0,"color":5797106,"time":"Today at 2:14 PM","text":"yesss! I'm in. just gotta finish this mission first","own":true,"system":false,"mentions":[],"reply":"","attachment":"","edited":false},
    {"id":"m4","author":"Alex","author_id":"u1","avatar":201,"color":0,"time":"Today at 2:15 PM","text":"no worries, ping me when you're ready","own":false,"system":false,"mentions":[],"reply":"Nazar: yesss! I'm in. just gotta finish this mission first","attachment":"","edited":false},
    {"id":"m5","author":"Alex","author_id":"u1","avatar":201,"color":0,"time":"Today at 2:16 PM","text":"also check this out https://discord.gg/vice __super important__ ~~not~~","own":false,"system":false,"mentions":[],"reply":"","attachment":"","edited":false},
    {"id":"m6","author":"Alex","author_id":"u1","avatar":201,"color":0,"time":"Today at 2:16 PM","text":"```cpp\nint main() {\n  return 0; // ez\n}\n```","own":false,"system":false,"mentions":[],"reply":"","attachment":"","edited":false},
    {"id":"m7","author":"Alex","author_id":"u1","avatar":201,"color":0,"time":"Today at 2:20 PM","text":"and a pic from last night","own":false,"system":false,"mentions":[],"reply":"","attachment":"[image]","edited":false},
    {"id":"m8","author":"Alex","author_id":"u1","avatar":201,"color":0,"time":"Today at 2:28 PM","text":"hey @Nazar you seeing this? 🔥 **let's go**","own":false,"system":false,"mentions":["Nazar"],"reply":"","attachment":"","edited":false},
    {"id":"m11","author":"Alex","author_id":"u1","avatar":201,"color":0,"time":"Today at 2:29 PM","text":"found the full clip here https://cdn.discordapp.com/attachments/123456789012345678/987654321098765432/SuperLongClipNameThatKeepsGoingForever.mp4?ex=675a1b2c&is=6758c9ac","own":false,"system":false,"mentions":[],"reply":"","attachment":"","edited":false},
    {"id":"m9","author":"Alex","author_id":"u1","avatar":201,"color":0,"time":"Today at 2:31 PM","text":"I'll call you in 5","own":false,"system":false,"mentions":[],"reply":"","attachment":"","edited":false},
    {"id":"m10","author":"","author_id":"","avatar":0,"color":0,"time":"","text":"Alex pinned a message to this conversation","own":false,"system":true,"mentions":[],"reply":"","attachment":"","edited":false}
  ]})";

const char* kChannelMedia = R"({"t":"channel","kind":"dm","id":"c1","title":"Alex","subtitle":"online","icon":201,"color":0,
  "voice_members":[],"can_call":true,"has_more":false,"unread":0,"typing":[],
  "messages":[
    {"id":"p1","author":"Alex","author_id":"u1","avatar":201,"color":0,"time":"Today at 2:20 PM","text":"look at this photo","own":false,"system":false,"mentions":[],"reply":"","attachment":"","media":[{"id":701,"kind":"photo","width":400,"height":300}],"edited":false},
    {"id":"p2","author":"Alex","author_id":"u1","avatar":201,"color":0,"time":"Today at 2:21 PM","text":"and this gif","own":false,"system":false,"mentions":[],"reply":"","attachment":"","media":[{"id":702,"kind":"gif","width":400,"height":300}],"edited":false}
  ]})";

const char* kChannelGeneral = R"({"t":"channel","kind":"text","id":"ch1","title":"general","subtitle":"Vice City","icon":0,"color":0,
  "voice_members":[],"can_call":false,"has_more":false,"unread":0,"typing":[],
  "messages":[
    {"id":"g1","author":"Alex","author_id":"u1","avatar":201,"color":5797106,"time":"Today at 4:02 PM","text":"server is up, hop in **Lobby** 🎧","own":false,"system":false,"mentions":[],"reply":"","attachment":"","edited":false},
    {"id":"g2","author":"Maya","author_id":"u3","avatar":0,"color":15774258,"time":"Today at 4:03 PM","text":"omw!","own":false,"system":false,"mentions":[],"reply":"","attachment":"","edited":false},
    {"id":"g3","author":"Nazar","author_id":"1001","avatar":0,"color":5797106,"time":"Today at 4:04 PM","text":"joining now","own":true,"system":false,"mentions":[],"reply":"","attachment":"","edited":true}
  ]})";

std::string call_guild_json(int64_t now_ms) {
    char buf[768];
    std::snprintf(buf, sizeof buf,
                  "{\"t\":\"call\",\"state\":\"connected\",\"kind\":\"guild\",\"id\":\"ch4\",\"title\":\"#Lobby\","
                  "\"subtitle\":\"Vice City\",\"guild\":\"Vice City\",\"channel\":\"Lobby\","
                  "\"participants\":[\"Alex\",\"Sam\",\"Maya\"],\"avatar\":0,\"started_at\":%lld,\"muted\":false,"
                  "\"privacy_code\":\"\"}",
                  static_cast<long long>(now_ms - 754000));
    return buf;
}

std::string call_dm_json(int64_t now_ms, bool muted) {
    char buf[512];
    std::snprintf(buf, sizeof buf,
                  "{\"t\":\"call\",\"state\":\"connected\",\"kind\":\"dm\",\"id\":\"c1\",\"title\":\"Alex\","
                  "\"subtitle\":\"Voice call\",\"guild\":\"\",\"channel\":\"\",\"participants\":[],"
                  "\"avatar\":201,\"started_at\":%lld,\"muted\":%s,\"privacy_code\":\"\"}",
                  static_cast<long long>(now_ms - 252000), muted ? "true" : "false");
    return buf;
}

const char* kChannelSocial = R"({"t":"channel","kind":"text","id":"ch1","title":"general","subtitle":"Vice City","icon":0,"color":0,
  "voice_members":[],"can_call":false,"has_more":false,"unread":0,"typing":[],
  "emojis":[{"id":"9001","name":"party","animated":false,"image":703},{"id":"9002","name":"wave","animated":false,"image":703}],
  "messages":[
    {"id":"s1","author":"Alex","author_id":"u1","avatar":201,"color":5797106,"time":"Today at 4:02 PM","text":"server is up, hop in **Lobby** <:party:9001> 🎧","own":false,"system":false,"mentions":[],"reply":"","attachment":"","edited":false,
     "custom_emojis":[{"id":"9001","name":"party","animated":false,"image":703}],
     "reactions":[{"emoji":{"name":"👍"},"count":2,"me":true,"me_burst":false,"image":0,"animated":false},{"emoji":{"id":"9001","name":"party"},"count":1,"me":false,"me_burst":false,"image":703,"animated":false}]},
    {"id":"s2","author":"Maya","author_id":"u3","avatar":0,"color":15774258,"time":"Today at 4:03 PM","text":"omw!","own":false,"system":false,"mentions":[],"reply":"Alex","reply_id":"s1","reply_text":"server is up, hop in Lobby","attachment":"","edited":false,
     "reactions":[{"emoji":{"name":"🔥"},"count":1,"me":false,"me_burst":false,"image":0,"animated":false}]},
    {"id":"s3","author":"Nazar","author_id":"1001","avatar":0,"color":5797106,"time":"Today at 4:04 PM","text":"joining now <:wave:9002>","own":true,"system":false,"mentions":[],"reply":"","attachment":"","edited":true,
     "forwarded":true,"forwarded_from":"#lobby",
     "custom_emojis":[{"id":"9002","name":"wave","animated":false,"image":703}]}
  ]})";

const char* kCallIncomingGroup = R"({"t":"call","state":"ringing_in","kind":"group","id":"c3","title":"Design Squad","subtitle":"3 people","guild":"","channel":"","participants":["Alex","Sam","Jo"],"avatar":204,"started_at":0,"muted":false,"privacy_code":""})";

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: demo_render <mod_dir> <out_dir>\n");
        return 2;
    }
    const std::string mod_dir = argv[1];
    const std::string out_dir = argv[2];
    const int64_t now = 1798500000000LL;  // fixed clock for stable renders

    auto make_ui = [&]() {
        auto ui = std::make_unique<Ui>();
        std::string err;
        if (!ui->init(mod_dir, err)) {
            std::fprintf(stderr, "init failed: %s\n", err.c_str());
            std::exit(1);
        }
        ui->set_send([](const std::string&) {});
        ui->on_opened(now);
        apply_fixture_images(*ui);
        return ui;
    };
    auto save = [&](Ui& ui, const std::string& name) {
        ui.render(now);
        if (!write_png_file(out_dir + "/" + name + ".png", SCREEN_W, SCREEN_H, ui.pixels())) {
            std::fprintf(stderr, "cannot write %s\n", name.c_str());
            std::exit(1);
        }
        std::printf("wrote %s.png\n", name.c_str());
    };

    // 01 Sign-in screen (login page opened with URL + partial token typed)
    {
        auto ui = make_ui();
        send_event(*ui, R"({"t":"status","state":"signed_out","reason":""})");
        send_event(*ui, R"({"t":"login","state":"opened","url":"http://127.0.0.1:48123/login","message":""})");
        ui->on_press(PRESS_DOWN, false, now);   // token field
        ui->on_text("mfa.abcDEF123456");
        save(*ui, "01_signin");
    }
    // 02 Sign-in with token + on-screen keyboard
    {
        auto ui = make_ui();
        send_event(*ui, R"({"t":"status","state":"signed_out","reason":""})");
        send_event(*ui, R"({"t":"login","state":"error","url":"http://127.0.0.1:48123/login","message":"Invalid token. Check that you copied the whole token."})");
        ui->on_press(PRESS_DOWN, false, now);
        ui->on_text("mfa.abcDEF123456");
        ui->on_press(PRESS_ACCEPT, false, now);
        save(*ui, "02_signin_osk");
    }
    // 03 Home (Messages) screen
    {
        auto ui = make_ui();
        send_event(*ui, status_online().c_str());
        send_event(*ui, kDmsHome);
        send_event(*ui, kFriends);
        send_event(*ui, R"({"t":"unread","total":23})");
        save(*ui, "03_home");
    }
    // 04 Friends screen
    {
        auto ui = make_ui();
        send_event(*ui, status_online().c_str());
        send_event(*ui, kDmsHome);
        send_event(*ui, kFriends);
        ui->on_press(PRESS_ACCEPT, false, now);  // Friends pill is focused by default (home_sel_ 0)
        save(*ui, "04_friends");
    }
    // 05 Guild channel list with connected voice channel + call bar
    {
        auto ui = make_ui();
        send_event(*ui, status_online().c_str());
        send_event(*ui, kDmsHome);
        ui->on_press(PRESS_LEFT, false, now);    // rail
        ui->on_press(PRESS_DOWN, false, now);    // first server
        ui->on_press(PRESS_ACCEPT, false, now);  // open guild
        send_event(*ui, kGuild);
        send_event(*ui, call_guild_json(now).c_str());
        save(*ui, "05_guild_voice");
    }
    // 06 DM chat (rich content, typing indicator, draft)
    {
        auto ui = make_ui();
        send_event(*ui, status_online().c_str());
        send_event(*ui, kDmsHome);
        ui->on_press(PRESS_DOWN, false, now);    // first DM
        ui->on_press(PRESS_ACCEPT, false, now);  // open Alex
        send_event(*ui, kChannelAlex);
        ui->on_text("On my way! 🚗");
        save(*ui, "06_chat");
    }
    // 07 Chat with emoji picker (scroll list selected mid-grid)
    {
        auto ui = make_ui();
        send_event(*ui, status_online().c_str());
        send_event(*ui, kDmsHome);
        ui->on_press(PRESS_DOWN, false, now);
        ui->on_press(PRESS_ACCEPT, false, now);
        send_event(*ui, kChannelAlex);
        ui->on_text("nice ");
        ui->on_press(PRESS_FIRST, false, now);
        for (int i = 0; i < 26; ++i) ui->on_press(PRESS_RIGHT, false, now);
        ui->on_press(PRESS_DOWN, false, now);
        save(*ui, "07_chat_emoji");
    }
    // 08 Chat with draft + on-screen keyboard
    {
        auto ui = make_ui();
        send_event(*ui, status_online().c_str());
        send_event(*ui, kDmsHome);
        ui->on_press(PRESS_DOWN, false, now);
        ui->on_press(PRESS_ACCEPT, false, now);
        send_event(*ui, kChannelAlex);
        ui->on_press(PRESS_ACCEPT, false, now);  // empty draft -> OSK
        ui->on_text("hey Alex, on my way 🚗");
        ui->on_press(PRESS_DOWN, false, now);
        ui->on_press(PRESS_RIGHT, false, now);
        save(*ui, "08_chat_osk");
    }
    // 09 Incoming group call card over Home
    {
        auto ui = make_ui();
        send_event(*ui, status_online().c_str());
        send_event(*ui, kDmsHome);
        send_event(*ui, kCallIncomingGroup);
        save(*ui, "09_incoming_call");
    }
    // 10 DM chat with connected call bar (muted) and server channel chat
    {
        auto ui = make_ui();
        send_event(*ui, status_online().c_str());
        send_event(*ui, kDmsHome);
        ui->on_press(PRESS_DOWN, false, now);
        ui->on_press(PRESS_ACCEPT, false, now);
        send_event(*ui, kChannelAlex);
        send_event(*ui, call_dm_json(now, true).c_str());
        save(*ui, "10_chat_callbar");
    }
    // 11 Server text channel chat
    {
        auto ui = make_ui();
        send_event(*ui, status_online().c_str());
        send_event(*ui, kDmsHome);
        ui->on_press(PRESS_LEFT, false, now);
        ui->on_press(PRESS_DOWN, false, now);
        ui->on_press(PRESS_ACCEPT, false, now);
        send_event(*ui, kGuild);
        ui->on_press(PRESS_ACCEPT, false, now);  // first focusable channel (general)
        send_event(*ui, kChannelGeneral);
        save(*ui, "11_text_channel");
    }
    // 12 Profile / Settings
    {
        auto ui = make_ui();
        send_event(*ui, status_online().c_str());
        send_event(*ui, kDmsHome);
        for (int i = 0; i < 8; ++i) ui->on_press(PRESS_DOWN, false, now);  // past DMs -> You Bar
        ui->on_press(PRESS_ACCEPT, false, now);
        ui->on_press(PRESS_DOWN, false, now);  // Sign in again row focused
        save(*ui, "12_profile");
    }
    // 13 Offline / connecting status screen
    {
        auto ui = make_ui();
        send_event(*ui, R"json({"t":"status","state":"offline","reason":"Could not reach Discord (network unreachable)"})json");
        save(*ui, "13_status_offline");
    }
    // 14 Call bar focus state on Home (UP from top)
    {
        auto ui = make_ui();
        send_event(*ui, status_online().c_str());
        send_event(*ui, kDmsHome);
        send_event(*ui, call_guild_json(now).c_str());
        ui->on_press(PRESS_UP, false, now);   // rail selected? home starts in pane (home_sel_ 0) -> call bar
        ui->on_press(PRESS_RIGHT, false, now);  // hang up focused
        save(*ui, "14_callbar_focus");
    }
    // 15 DM chat with inline photo + animated GIF media cards
    {
        auto ui = make_ui();
        send_event(*ui, status_online().c_str());
        send_event(*ui, kDmsHome);
        ui->on_press(PRESS_DOWN, false, now);    // first DM
        ui->on_press(PRESS_ACCEPT, false, now);  // open Alex
        send_event(*ui, kChannelMedia);
        save(*ui, "15_chat_media");
    }

    // 16 Chat with reactions, reply preview, forwarded message and server custom emojis
    {
        auto ui = make_ui();
        send_event(*ui, status_online().c_str());
        send_event(*ui, kDmsHome);
        ui->on_press(PRESS_UP, false, now);      // pane -> rail
        ui->on_press(PRESS_DOWN, false, now);    // g1
        ui->on_press(PRESS_ACCEPT, false, now);  // open guild
        send_event(*ui, kGuild);
        ui->on_press(PRESS_ACCEPT, false, now);  // general channel
        send_event(*ui, kChannelSocial);
        save(*ui, "16_chat_reactions_custom");
    }
    // 17 Message action sheet over the chat
    {
        auto ui = make_ui();
        send_event(*ui, status_online().c_str());
        send_event(*ui, kDmsHome);
        ui->on_press(PRESS_UP, false, now);
        ui->on_press(PRESS_DOWN, false, now);
        ui->on_press(PRESS_ACCEPT, false, now);
        send_event(*ui, kGuild);
        ui->on_press(PRESS_ACCEPT, false, now);
        send_event(*ui, kChannelSocial);
        ui->on_press(PRESS_UP, false, now);   // composer -> messages
        ui->on_press(PRESS_RIGHT, false, now);  // select newest
        ui->on_press(PRESS_ACCEPT, false, now); // action sheet
        save(*ui, "17_message_actions");
    }
    // 18 Reply banner above the composer
    {
        auto ui = make_ui();
        send_event(*ui, status_online().c_str());
        send_event(*ui, kDmsHome);
        ui->on_press(PRESS_UP, false, now);
        ui->on_press(PRESS_DOWN, false, now);
        ui->on_press(PRESS_ACCEPT, false, now);
        send_event(*ui, kGuild);
        ui->on_press(PRESS_ACCEPT, false, now);
        send_event(*ui, kChannelSocial);
        ui->on_press(PRESS_UP, false, now);
        ui->on_press(PRESS_RIGHT, false, now);
        ui->on_press(PRESS_ACCEPT, false, now);
        ui->on_press(PRESS_RIGHT, false, now);   // Reply
        ui->on_press(PRESS_ACCEPT, false, now);
        save(*ui, "18_reply_banner");
    }
    // 19 Forward destination picker
    {
        auto ui = make_ui();
        send_event(*ui, status_online().c_str());
        send_event(*ui, kDmsHome);
        ui->on_press(PRESS_UP, false, now);
        ui->on_press(PRESS_DOWN, false, now);
        ui->on_press(PRESS_ACCEPT, false, now);
        send_event(*ui, kGuild);
        ui->on_press(PRESS_ACCEPT, false, now);
        send_event(*ui, kChannelSocial);
        ui->on_press(PRESS_UP, false, now);
        ui->on_press(PRESS_RIGHT, false, now);
        ui->on_press(PRESS_ACCEPT, false, now);
        ui->on_press(PRESS_RIGHT, false, now);
        ui->on_press(PRESS_RIGHT, false, now);   // Forward
        ui->on_press(PRESS_ACCEPT, false, now);
        save(*ui, "19_forward_picker");
    }
    // 20 Emoji picker on the Server tab (custom server emojis)
    {
        auto ui = make_ui();
        send_event(*ui, status_online().c_str());
        send_event(*ui, kDmsHome);
        ui->on_press(PRESS_UP, false, now);
        ui->on_press(PRESS_DOWN, false, now);
        ui->on_press(PRESS_ACCEPT, false, now);
        send_event(*ui, kGuild);
        ui->on_press(PRESS_ACCEPT, false, now);
        send_event(*ui, kChannelSocial);
        ui->on_press(PRESS_FIRST, false, now);  // picker Insert
        ui->on_press(PRESS_FIRST, false, now);  // Server tab
        save(*ui, "20_picker_server_emojis");
    }

    // App icon (256x256) -> out_dir/icon.png and mod_dir/icon.png
    {
        auto rgba = make_app_icon(256);
        if (!write_png_file(out_dir + "/icon.png", 256, 256, rgba.data())) {
            std::fprintf(stderr, "cannot write icon.png\n");
            return 1;
        }
        if (!write_png_file(mod_dir + "/icon.png", 256, 256, rgba.data())) {
            std::fprintf(stderr, "cannot write %s/icon.png\n", mod_dir.c_str());
            return 1;
        }
        std::printf("wrote icon.png (256x256)\n");
    }
    std::printf("demo render complete\n");
    return 0;
}
