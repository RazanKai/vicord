// Offline rendering tests for Vicord: font/icon/emoji loading, PNG codec, canvas clip, and
// pixel checks on every fixture screen (blurple focus/accent, circular avatar masks, squircle
// server icons, call bar red hang-up + timer, incoming card buttons, composer send state,
// mention pills, OSK/picker selection, profile sign-out, offline banner, flash expiry).
// Usage: render_tests <mod_dir>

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
#include "render.hpp"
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

struct Px {
    int r = 0, g = 0, b = 0, a = 0;
};

static Px pixel(const Ui& ui, int x, int y) {
    if (x < 0 || y < 0 || x >= SCREEN_W || y >= SCREEN_H) return Px{};
    const uint8_t* p = ui.pixels() + (static_cast<size_t>(y) * SCREEN_W + x) * 4;
    return Px{p[0], p[1], p[2], p[3]};
}

static bool near(Px p, int r, int g, int b, int tol = 26) {
    return std::abs(p.r - r) <= tol && std::abs(p.g - g) <= tol && std::abs(p.b - b) <= tol;
}

struct Rect {
    int x0, y0, x1, y1;
};

static int count_if(const Ui& ui, Rect rc, bool (*pred)(Px)) {
    int n = 0;
    for (int y = std::max(0, rc.y0); y < std::min(SCREEN_H, rc.y1); ++y)
        for (int x = std::max(0, rc.x0); x < std::min(SCREEN_W, rc.x1); ++x)
            if (pred(pixel(ui, x, y))) ++n;
    return n;
}

static bool is_blurple(Px p) { return near(p, 88, 101, 242, 46); }
static bool is_red(Px p) { return p.r > 190 && p.g < 110 && p.b < 110; }
static bool is_green(Px p) { return p.g > 110 && p.r < 110 && p.b < 140; }
static bool is_bright(Px p) { return p.r + p.g + p.b > 560; }
static bool is_orange(Px p) { return p.r > 200 && p.g > 80 && p.g < 170 && p.b < 110; }
static bool is_blueish(Px p) { return p.b > 150 && p.r < 130; }
static bool is_yellow(Px p) { return p.r > 190 && p.g > 140 && p.b < 140; }
static bool is_base(Px p) { return near(p, 11, 11, 14, 10); }
static bool is_black(Px p) { return p.r < 12 && p.g < 12 && p.b < 12; }

static std::vector<uint8_t> solid_image(int w, int h, int r, int g, int b) {
    std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4);
    for (int i = 0; i < w * h; ++i) {
        px[i * 4 + 0] = static_cast<uint8_t>(r);
        px[i * 4 + 1] = static_cast<uint8_t>(g);
        px[i * 4 + 2] = static_cast<uint8_t>(b);
        px[i * 4 + 3] = 255;
    }
    return px;
}

struct Rig {
    std::unique_ptr<Ui> ui;
    std::vector<uint8_t> frame;
    std::vector<std::string> sent;

    bool init(const std::string& mod_dir) {
        ui = std::make_unique<Ui>();
        std::string err;
        if (!ui->init(mod_dir, err)) {
            std::fprintf(stderr, "init failed: %s\n", err.c_str());
            return false;
        }
        ui->set_send([this](const std::string& s) { sent.push_back(s); });
        ui->on_opened(T0);
        return true;
    }
    int count_sent(const std::string& needle) const {
        int n = 0;
        for (const auto& s : sent)
            if (s.find(needle) != std::string::npos) ++n;
        return n;
    }
    void clear_sent() { sent.clear(); }
    void ev(const std::string& json) {
        bool ok = false;
        JsonValue v = JsonValue::parse(json, &ok);
        if (!ok) {
            std::fprintf(stderr, "bad render fixture: %s\n", json.c_str());
            ++g_failed;
            return;
        }
        ui->apply_event(v);
    }
    void press(uint32_t p, int64_t t = T0 + 500) { ui->on_press(p, false, t); }
    void render(int64_t t = T0 + 1000) { ui->render(t); }
    void snapshot() { frame.assign(ui->pixels(), ui->pixels() + SCREEN_W * SCREEN_H * 4); }
    int diff_with_snapshot() const {
        const uint8_t* p = ui->pixels();
        int n = 0;
        for (size_t i = 0; i < frame.size(); i += 4) {
            if (std::abs(int(p[i]) - int(frame[i])) + std::abs(int(p[i + 1]) - int(frame[i + 1])) +
                    std::abs(int(p[i + 2]) - int(frame[i + 2])) >
                24)
                ++n;
        }
        return n;
    }
};

static const char* kAccount =
    "\"account\":{\"id\":\"1001\",\"name\":\"nazar\",\"display\":\"Nazar\",\"avatar\":0,"
    "\"status\":\"online\",\"color\":0}";

static const char* kDmsHome = R"({"t":"dms_home",
  "you":{"id":"1001","name":"nazar","display":"Nazar","avatar":0,"status":"online","unread":0},
  "servers":[{"id":"g1","name":"Vice City","icon":301,"color":0,"unread":0,"mention":0,"voice_active":true},
             {"id":"g2","name":"Rockers","icon":0,"color":2336090,"unread":2,"mention":1,"voice_active":false}],
  "items":[
    {"id":"c1","name":"Alex","is_group":false,"icon":201,"color":0,"status":"online","preview":"hello 🍕","time":"14:32","unread":2,"mention":false},
    {"id":"c2","name":"Sam","is_group":false,"icon":0,"color":2336090,"status":"idle","preview":"gg","time":"13:05","unread":0,"mention":false}
  ]})";

static const char* kGuild = R"({"t":"guild","id":"g1","name":"Vice City","icon":301,"color":0,"channels":[
  {"id":"cat","name":"TEXT","type":"category","unread":0,"mention":0,"members":[]},
  {"id":"ch1","name":"general","type":"text","unread":3,"mention":1,"members":[]},
  {"id":"ch2","name":"Lobby","type":"voice","unread":0,"mention":0,"members":["Alex","Sam"]}
]})";

static const char* kChannel = R"({"t":"channel","kind":"dm","id":"c1","title":"Alex","subtitle":"online","icon":201,"color":0,
  "voice_members":[],"can_call":true,"has_more":false,"unread":1,"typing":["Alex"],
  "messages":[
    {"id":"m1","author":"Alex","author_id":"u1","avatar":201,"color":0,"time":"Today at 2:12 PM","text":"**bold** *italic* __under__ ~~strike~~ `code` https://example.com","own":false,"system":false,"mentions":[],"reply":"","attachment":"","edited":false},
    {"id":"m2","author":"Alex","author_id":"u1","avatar":201,"color":0,"time":"Today at 2:13 PM","text":"hey @Nazar look at this 🔥🎮","own":false,"system":false,"mentions":["Nazar"],"reply":"Alex: **bold** *italic*","attachment":"[image]","edited":false},
    {"id":"m3","author":"Nazar","author_id":"1001","avatar":0,"color":5797106,"time":"Today at 2:14 PM","text":"```js\nconsole.log(1);\n```\nworks for me!","own":true,"system":false,"mentions":[],"reply":"","attachment":"","edited":true},
    {"id":"m4","author":"","author_id":"","avatar":0,"color":0,"time":"","text":"Alex pinned a message","own":false,"system":true,"mentions":[],"reply":"","attachment":"","edited":false}
  ]})";

static void setup_online(Rig& r) {
    r.ev(std::string("{\"t\":\"status\",\"state\":\"online\",\"reason\":\"\",") + kAccount + "}");
    r.ev(kDmsHome);
    r.ui->apply_image(201, 4, 4, solid_image(4, 4, 240, 120, 60));
    r.ui->apply_image(301, 4, 4, solid_image(4, 4, 60, 90, 220));
}

static void open_chat(Rig& r) {
    r.press(PRESS_DOWN);
    r.press(PRESS_ACCEPT);
    r.ev(kChannel);
}

static void test_assets_and_png(const std::string& mod_dir) {
    std::string err;
    Ui bad;
    CHECK(!bad.init("/nonexistent-vicord-dir", err));
    CHECK(!err.empty());

    IconAtlas atlas;
    CHECK(atlas.load(mod_dir, err));
    CHECK(atlas.count() >= 100);
    CHECK(atlas.has("phone"));
    CHECK(atlas.icon("phone") != nullptr);
    CHECK(atlas.icon("no-such-icon") == nullptr);

    EmojiStore em;
    CHECK(em.load(mod_dir, err));
    CHECK(em.count() > 800);
    CHECK(em.picker_image(0) != nullptr);
    CHECK(em.lookup_key("1f600") != nullptr);
    std::vector<uint32_t> cps = decode_utf8("hi 🔥 there");
    size_t consumed = 0;
    const Image* fire = nullptr;
    for (size_t i = 0; i < cps.size() && !fire; ++i) fire = em.lookup_cluster(cps, i, consumed);
    CHECK(fire != nullptr);

    // PNG roundtrip through write_png_file / load_png_file.
    Image src;
    src.width = 12;
    src.height = 8;
    src.rgba.resize(12 * 8 * 4);
    for (int i = 0; i < 12 * 8; ++i) {
        src.rgba[i * 4 + 0] = static_cast<uint8_t>((i * 7) & 255);
        src.rgba[i * 4 + 1] = static_cast<uint8_t>((i * 13) & 255);
        src.rgba[i * 4 + 2] = static_cast<uint8_t>((i * 29) & 255);
        src.rgba[i * 4 + 3] = static_cast<uint8_t>(i % 2 ? 255 : 180);
    }
    const std::string tmp = "/var/tmp/vicord_render_tests_tmp.png";
    CHECK(write_png_file(tmp, 12, 8, src.rgba.data()));
    Image back;
    CHECK(load_png_file(tmp, back, err));
    CHECK(back.width == 12 && back.height == 8);
    CHECK(back.rgba == src.rgba);
    std::remove(tmp.c_str());
    CHECK(!decode_png(reinterpret_cast<const uint8_t*>("notapng"), 7, back, err));

    // App icon: transparent corners, blurple body, opaque center.
    std::vector<uint8_t> icon = make_app_icon(64);
    CHECK(icon.size() == 64u * 64u * 4u);
    CHECK(icon[(0 * 64 + 0) * 4 + 3] == 0);
    CHECK(icon[(32 * 64 + 32) * 4 + 3] == 255);
    auto icon_px = [&](int x, int y) {
        size_t at = (static_cast<size_t>(y) * 64 + x) * 4;
        return Px{icon[at], icon[at + 1], icon[at + 2], icon[at + 3]};
    };
    CHECK(icon_px(9, 32).a == 255);
    CHECK(icon_px(9, 32).b > 140 && icon_px(9, 32).r < 130);
    CHECK(make_app_icon(256).size() == 256u * 256u * 4u);

    // Canvas clipping: fill_rounded/fill outside the clip must not touch pixels.
    Canvas c(32, 32, rgb(0, 0, 0));
    c.set_clip(8, 8, 16, 16);
    fill_rounded(c, 0, 0, 32, 32, 0.0f, rgb(255, 0, 0));
    CHECK(c.rgba[(4 * 32 + 4) * 4] == 0);
    CHECK(c.rgba[(10 * 32 + 10) * 4] == 255);
    CHECK(c.rgba[(16 * 32 + 16) * 4] == 0);
}

static void test_home_render(const std::string& mod_dir) {
    Rig r;
    CHECK(r.init(mod_dir));
    setup_online(r);
    r.render();

    // Focused Friends pill has blurple outline + blurple compose squircle.
    CHECK(count_if(*r.ui, Rect{446, 60, 488, 102}, is_blurple) > 150);
    int pill_ring = count_if(*r.ui, Rect{94, 58, 440, 104}, is_blurple);
    CHECK(pill_ring > 40);

    // Circular avatar mask: center is the avatar image, rounded-corner pixel stays background.
    Px center = pixel(*r.ui, 131, 174);
    Px corner = pixel(*r.ui, 110, 151);
    CHECK(is_orange(center));
    CHECK(is_base(corner));
    // Placeholder (Sam, row 2) also masked into a circle + initial letter.
    CHECK(count_if(*r.ui, Rect{108, 224, 154, 270}, [](Px p) { return p.g > 120 && p.r < 90 && p.b < 130; }) > 200);
    CHECK(is_base(pixel(*r.ui, 110, 224)));
    CHECK(count_if(*r.ui, Rect{120, 236, 142, 258}, [](Px p) { return p.r > 200 && p.g > 200 && p.b > 200; }) > 8);

    // Server squircle: icon image fills the center, rounded corner stays rail black.
    Px srv_center = pixel(*r.ui, 44, 117);
    Px srv_corner = pixel(*r.ui, 17, 90);
    Px srv_edge = pixel(*r.ui, 44, 90);
    CHECK(is_blueish(srv_center));
    CHECK(is_black(srv_corner));
    CHECK(is_blueish(srv_edge));
    // Unread pill on the second server (left edge, white).
    Px pill = pixel(*r.ui, 4, 184);
    CHECK(pill.r > 200 && pill.g > 200 && pill.b > 200);

    // Green voice-active badge with a white speaker glyph on the top-right of server 1's icon
    // (icon box x=16..72, y=89..145; badge centred around (63, 98)).
    CHECK(count_if(*r.ui, Rect{52, 86, 76, 112}, is_green) > 60);
    CHECK(count_if(*r.ui, Rect{52, 86, 76, 112},
                   [](Px p) { return p.r > 210 && p.g > 210 && p.b > 210; }) > 8);
    // Server 2 has voice_active=false: its top-right corner has no white badge glyph.
    CHECK(count_if(*r.ui, Rect{52, 153, 76, 179},
                   [](Px p) { return p.r > 210 && p.g > 210 && p.b > 210; }) == 0);

    // Text is rendered (bright pixels in header + rows), emoji preview is drawn as an image.
    CHECK(count_if(*r.ui, Rect{96, 20, 504, 132}, is_bright) > 250);
    // Red unread badge (#DA373C-ish) present on the right of row 1 and on the rail mention.
    CHECK(count_if(*r.ui, Rect{460, 180, 500, 204}, is_red) > 20);
    // You Bar geometry: card surface at (300, 960), avatar at (65, 967), bell dot.
    Px card = pixel(*r.ui, 300, 960);
    CHECK(card.r >= 16 && card.r <= 24 && card.g >= 16 && card.g <= 24);
    Px you_avatar = pixel(*r.ui, 65, 967);
    CHECK(!is_black(you_avatar) && !is_base(you_avatar));
    // No call bar yet: top-right area is background, not red.
    CHECK(!is_red(pixel(*r.ui, 481, 36)));

    // Friends screen draws avatars/rows and a focused row ring.
    r.ev(R"({"t":"friends","items":[{"id":"u1","name":"Alex","avatar":201,"status":"online","activity":"Playing GTA VI"},{"id":"u2","name":"Sam","avatar":0,"status":"idle","activity":"Listening to Spotify"}]})");
    r.press(PRESS_ACCEPT);  // open Friends
    r.render();
    CHECK(is_orange(pixel(*r.ui, 46, 38 + 108)));
    CHECK(near(pixel(*r.ui, 26, 38 + 108 - 22), 43, 45, 49, 18));  // selected row fill at the corner
    CHECK(count_if(*r.ui, Rect{8, 108, 504, 184}, is_blurple) > 30);
    r.press(PRESS_BACK);
}

static void test_chat_render(const std::string& mod_dir) {
    Rig r;
    CHECK(r.init(mod_dir));
    setup_online(r);
    open_chat(r);
    r.render();

    // Text pixels in the message area + mention pill background + red NEW divider.
    CHECK(count_if(*r.ui, Rect{60, 80, 504, 900}, is_bright) > 900);
    int mention_px = count_if(*r.ui, Rect{60, 80, 504, 900}, [](Px p) {
        return near(p, 50, 57, 116, 34) && p.b > p.r + 20;
    });
    CHECK(mention_px > 120);
    CHECK(count_if(*r.ui, Rect{60, 80, 504, 900}, is_red) > 60);

    // Empty draft: send button is muted; with text it turns blurple at (470, 956).
    CHECK(!is_blurple(pixel(*r.ui, 470, 956)));
    r.ui->on_text("hello");
    r.render();
    CHECK(is_blurple(pixel(*r.ui, 470, 956)));
    // Composer pill background.
    CHECK(near(pixel(*r.ui, 290, 926), 34, 35, 39, 16));

    // Emoji picker (FIRST): first cell shows the yellow grinning emoji + blurple selection ring.
    r.press(PRESS_FIRST);
    r.render();
    CHECK(is_yellow(pixel(*r.ui, 39, 670)));
    CHECK(count_if(*r.ui, Rect{10, 642, 72, 700}, is_blurple) > 12);

    // OSK: close picker, clear the draft, then ACCEPT on the empty composer opens the keyboard.
    r.press(PRESS_SECOND);
    for (int i = 0; i < 8; ++i) r.ui->on_edit_key(0x08, 0, 0, T0 + 800);
    r.press(PRESS_ACCEPT, T0 + 900);  // empty draft -> OSK
    r.render();
    CHECK(is_blurple(pixel(*r.ui, 30, 795)));
    CHECK(is_green(pixel(*r.ui, 56, 981)));
    CHECK(near(pixel(*r.ui, 256, 680), 10, 10, 12, 8));  // sheet background

    // OSK on the sign-in screen.
    Rig s;
    CHECK(s.init(mod_dir));
    s.ev(R"({"t":"status","state":"signed_out","reason":""})");
    s.ev(R"({"t":"login","state":"error","url":"http://127.0.0.1:48123/login","message":"Invalid token. Check that you copied the whole token."})");
    s.render();
    CHECK(count_if(*s.ui, Rect{20, 20, 500, 1020}, is_blurple) > 800);
    s.press(PRESS_DOWN);
    s.ui->on_text("mfa.abc");
    s.press(PRESS_ACCEPT);  // open OSK
    s.render();
    CHECK(is_blurple(pixel(*s.ui, 30, 795)));
    CHECK(count_if(*s.ui, Rect{20, 30, 500, 270}, is_bright) > 150);
}

static void test_guild_profile_status_render(const std::string& mod_dir) {
    // Guild + connected voice channel + call bar.
    Rig r;
    CHECK(r.init(mod_dir));
    setup_online(r);
    r.press(PRESS_LEFT);
    r.press(PRESS_DOWN);
    r.press(PRESS_ACCEPT);
    r.ev(kGuild);
    r.ev("{\"t\":\"call\",\"state\":\"connected\",\"kind\":\"guild\",\"id\":\"ch2\",\"title\":\"#Lobby\","
         "\"subtitle\":\"Vice City\",\"guild\":\"Vice City\",\"channel\":\"Lobby\",\"participants\":[\"Alex\",\"Sam\"],"
         "\"started_at\":" + std::to_string(T0 - 65000) + ",\"muted\":false,\"privacy_code\":\"\"}");
    r.render(T0 + 1000);
    CHECK(is_red(pixel(*r.ui, 481, 36)));     // red hang-up button
    CHECK(is_bright(pixel(*r.ui, 481, 36)) == false);
    CHECK(count_if(*r.ui, Rect{0, 0, 512, 72}, is_green) > 20);  // timer / connected indicator
    CHECK(count_if(*r.ui, Rect{96, 130, 504, 460}, is_bright) > 350);

    // Call timer ticks: frame changes inside the call bar after 2 seconds.
    r.snapshot();
    r.render(T0 + 3000);
    CHECK(r.diff_with_snapshot() > 4);
    CHECK(count_if(*r.ui, Rect{0, 0, 512, 72}, [](Px p) { return p.r > 190 && p.g < 110; }) > 80);

    // Muted call: mic button circle turns red (icon stays white in the middle).
    CHECK(count_if(*r.ui, Rect{410, 16, 446, 56}, is_red) == 0);
    r.ev("{\"t\":\"call\",\"state\":\"connected\",\"kind\":\"dm\",\"id\":\"c1\",\"title\":\"Alex\",\"subtitle\":\"Voice call\",\"guild\":\"\",\"channel\":\"\",\"participants\":[],\"started_at\":" +
         std::to_string(T0 - 5000) + ",\"muted\":true,\"privacy_code\":\"\"}");
    r.render(T0 + 1000);
    CHECK(count_if(*r.ui, Rect{410, 16, 446, 56}, is_red) > 120);
    CHECK(is_red(pixel(*r.ui, 481, 36)) || count_if(*r.ui, Rect{462, 16, 500, 56}, is_red) > 120);
    // Call bar persists on Home / Friends / Profile.
    r.press(PRESS_BACK);  // guild -> messages
    r.render();
    CHECK(count_if(*r.ui, Rect{462, 16, 500, 56}, is_red) > 120);
    r.press(PRESS_DOWN);
    r.press(PRESS_DOWN);
    r.press(PRESS_DOWN);    // c1, c2, You Bar
    r.press(PRESS_ACCEPT);  // You Bar -> Profile
    r.render();
    CHECK(count_if(*r.ui, Rect{462, 16, 500, 56}, is_red) > 120);
    // Profile (inset 72): avatar centred at (256, 190) + red Sign out row.
    CHECK(count_if(*r.ui, Rect{200, 140, 312, 252}, [](Px p) { return !is_base(p) && !is_black(p); }) > 1500);
    // Sign out row is at y = inset(72) + 412 + 2*64 = 612..666.
    CHECK(count_if(*r.ui, Rect{70, 620, 220, 660}, [](Px p) { return p.r > 200 && p.g < 170 && p.b < 170; }) > 15);

    // Incoming call card over Home: green Answer, red Decline, white focus ring on Answer.
    Rig i;
    CHECK(i.init(mod_dir));
    setup_online(i);
    i.ev(R"({"t":"call","state":"ringing_in","kind":"group","id":"c3","title":"Design Squad","subtitle":"3 people","guild":"","channel":"","participants":["Alex","Sam","Jo"],"started_at":0,"muted":false,"privacy_code":""})");
    i.render();
    CHECK(count_if(*i.ui, Rect{285, 180, 340, 235}, is_green) > 150);
    CHECK(count_if(*i.ui, Rect{172, 180, 228, 235}, is_red) > 150);
    CHECK(count_if(*i.ui, Rect{270, 185, 292, 227}, is_bright) > 15);  // white focus ring
    CHECK(count_if(*i.ui, Rect{80, 50, 430, 160}, is_bright) > 300);

    // Offline status screen + home banner.
    Rig o;
    CHECK(o.init(mod_dir));
    o.ev(R"({"t":"status","state":"offline","reason":"network unreachable"})");
    o.render();
    CHECK(count_if(*o.ui, Rect{200, 140, 312, 250}, is_blurple) > 80);
    CHECK(count_if(*o.ui, Rect{100, 270, 412, 400}, is_bright) > 250);

    Rig b;
    CHECK(b.init(mod_dir));
    setup_online(b);
    b.render();
    Px before = pixel(*b.ui, 8, 8);
    CHECK(is_black(before));
    b.ev(R"({"t":"status","state":"offline","reason":"gateway closed"})");
    b.render();
    Px banner = pixel(*b.ui, 8, 8);
    CHECK(banner.r > 35 && banner.g < 40);  // dark red offline strip
    b.ev(R"({"t":"status","state":"connecting","reason":""})");
    b.render();
    Px conn = pixel(*b.ui, 8, 8);
    CHECK(conn.r > 40 && conn.g > 30 && conn.b < 30);  // dark amber connecting strip
}

static void test_flash_and_misc_render(const std::string& mod_dir) {
    Rig r;
    CHECK(r.init(mod_dir));
    setup_online(r);
    r.render(T0 + 1000);
    r.snapshot();
    r.ev(R"({"t":"toast","text":"Session restored","duration_ms":1500})");
    CHECK(r.ui->dirty());
    r.render(T0 + 1200);
    CHECK(!r.ui->dirty());
    CHECK(r.diff_with_snapshot() > 150);
    r.render(T0 + 5000);  // expired -> back to the original frame
    CHECK(r.diff_with_snapshot() == 0);
    r.ev(R"({"t":"error","message":"Could not send message"})");
    r.render(T0 + 5100);
    CHECK(r.diff_with_snapshot() > 150);

    // Unknown events + all status/login states + every call state render without crashing.
    r.ev(R"({"t":"unknown","foo":1})");
    r.ev(R"({"t":"pong"})");
    r.ev(R"({"t":"hello_ok","proto":1})");
    r.ev(R"({"t":"notify","kind":"dm","title":"Alex","text":"hi","duration_ms":1000})");
    const char* login_states[] = {"idle", "waiting", "opened", "needs_captcha", "error"};
    Rig s;
    CHECK(s.init(mod_dir));
    for (const char* st : login_states) {
        s.ev("{\"t\":\"login\",\"state\":\"" + std::string(st) +
             "\",\"url\":\"http://127.0.0.1:48123/login\",\"message\":\"Progress update for sign-in.\"}");
        s.ev(R"({"t":"status","state":"signed_out","reason":""})");
        s.ev("{\"t\":\"login\",\"state\":\"" + std::string(st) +
             "\",\"url\":\"http://127.0.0.1:48123/login\",\"message\":\"Progress update for sign-in.\"}");
        s.render();
    }
    const char* call_states[] = {"ringing_out", "connecting", "connected"};
    for (const char* st : call_states) {
        r.ev("{\"t\":\"call\",\"state\":\"" + std::string(st) +
             "\",\"kind\":\"group\",\"id\":\"c1\",\"title\":\"Design Squad\",\"subtitle\":\"3 people\",\"guild\":\"\",\"channel\":\"\",\"participants\":[\"Alex\",\"Sam\",\"Jo\"],\"started_at\":" +
             std::to_string(T0 - 1000) + ",\"muted\":false,\"privacy_code\":\"\"}");
        r.render(T0 + 1000);
    }
    r.ev(R"({"t":"call","state":"idle","kind":"none","id":"","title":"","subtitle":"","guild":"","channel":"","participants":[],"started_at":0,"muted":false,"privacy_code":""})");
    r.render();
    // DMs/friends empty states.
    r.ev(R"({"t":"dms","items":[]})");
    r.render();
    r.ev(R"({"t":"friends","items":[]})");
    r.press(PRESS_ACCEPT);  // Friends pill still focused (home_sel_ 0, dms empty)
    r.render();
}

static void test_extra_events_render(const std::string& mod_dir) {
    Rig r;
    CHECK(r.init(mod_dir));
    setup_online(r);
    open_chat(r);
    r.render();
    // message append, messages_more, typing, unread, toast/error, image update, call field in channel.
    r.ev(R"({"t":"message","channel":"c1","message":{"id":"m9","author":"Alex","author_id":"u1","avatar":201,"color":0,"time":"Today at 2:20 PM","text":"new message with emoji 😀","own":false,"system":false,"mentions":[],"reply":"","attachment":"","edited":false}})");
    r.ev(R"({"t":"typing","channel":"c1","names":["Alex","Sam","Maya"]})");
    r.ev(R"({"t":"unread","total":3})");
    r.ui->apply_image(201, 4, 4, solid_image(4, 4, 30, 160, 220));
    r.ev(R"({"t":"error","message":"Something went wrong"})");
    r.ev(R"({"t":"toast","text":"Toast text","duration_ms":2500})");
    r.render(T0 + 1000);
    CHECK(r.ui->unread_dot());
    CHECK(count_if(*r.ui, Rect{60, 80, 504, 900}, is_bright) > 1000);
    // Unread dot appears on the You Bar bell when navigating back to Home.
    r.press(PRESS_BACK);
    r.render();
    CHECK(count_if(*r.ui, Rect{448, 930, 490, 1000}, is_red) > 4);
}

static void test_voice_members_and_call_avatar(const std::string& mod_dir) {
    // Voice-channel member rows: member_details with avatar image ids (real picture when cached,
    // image_need requested when missing) + name-only members fallback (letter avatar).
    Rig r;
    CHECK(r.init(mod_dir));
    setup_online(r);
    r.press(PRESS_LEFT);
    r.press(PRESS_DOWN);
    r.press(PRESS_ACCEPT);
    r.ev(R"({"t":"guild","id":"g1","name":"Vice City","icon":301,"color":0,"channels":[
      {"id":"ch1","name":"general","type":"text","unread":0,"mention":0,"members":[]},
      {"id":"ch2","name":"Lobby","type":"voice","unread":0,"mention":0,"members":["Alex","Sam"],
       "member_details":[{"name":"Alex","avatar":401},{"name":"Sam","avatar":0}]},
      {"id":"ch3","name":"Chill","type":"voice","unread":0,"mention":0,"members":["Jo"],
       "member_details":[{"name":"Jo","avatar":402}]},
      {"id":"ch4","name":"Legacy","type":"voice","unread":0,"mention":0,"members":["Old"]}
    ]})");
    r.clear_sent();
    r.render();
    // Missing member avatars are requested via image_need (once each); avatar 0 is never requested.
    CHECK(r.count_sent("{\"t\":\"image_need\",\"id\":401}") == 1);
    CHECK(r.count_sent("{\"t\":\"image_need\",\"id\":402}") == 1);
    CHECK(r.count_sent("{\"t\":\"image_need\",\"id\":0}") == 0);

    // Before the images arrive, Alex falls back to a colored initial circle (not base/bg).
    Px alex_center = pixel(*r.ui, 132, 234);
    Px sam_center = pixel(*r.ui, 132, 266);
    Px old_center = pixel(*r.ui, 132, 414);
    CHECK(!is_base(alex_center) && !is_black(alex_center));
    CHECK(is_base(pixel(*r.ui, 121, 222)));  // circular mask corner is background
    CHECK(!is_base(sam_center) && !is_black(sam_center));
    CHECK(count_if(*r.ui, Rect{124, 258, 140, 274},
                   [](Px p) { return p.r > 200 && p.g > 200 && p.b > 200; }) >= 2);  // 'S' initial
    CHECK(!is_base(old_center) && !is_black(old_center));  // members-only fallback row

    // Apply the real profile pictures: 401 orange, 402 cyan; rendered as 26px circles.
    r.ui->apply_image(401, 4, 4, solid_image(4, 4, 240, 120, 60));
    r.ui->apply_image(402, 4, 4, solid_image(4, 4, 40, 180, 220));
    r.render();
    CHECK(is_orange(pixel(*r.ui, 132, 234)));
    CHECK(is_base(pixel(*r.ui, 121, 222)));
    CHECK(near(pixel(*r.ui, 132, 340), 40, 180, 220, 24));
    // Sam (avatar 0) and Old (members fallback) keep their colored initials, no image requested.
    CHECK(!near(pixel(*r.ui, 132, 266), 240, 120, 60, 16));
    CHECK(!near(pixel(*r.ui, 132, 266), 40, 180, 220, 16));
    CHECK(!near(pixel(*r.ui, 132, 414), 240, 120, 60, 16));
    CHECK(!near(pixel(*r.ui, 132, 414), 40, 180, 220, 16));
    CHECK(r.count_sent("{\"t\":\"image_need\",\"id\":401}") == 1);
    CHECK(r.count_sent("{\"t\":\"image_need\",\"id\":402}") == 1);
    // Member names are drawn next to the avatars (muted text: sum > 300).
    auto visible_text = [](Px p) { return p.r + p.g + p.b > 300; };
    CHECK(count_if(*r.ui, Rect{150, 222, 240, 278}, visible_text) > 40);
    CHECK(count_if(*r.ui, Rect{96, 130, 504, 440}, visible_text) > 250);

    // Call object avatar (protocol revision 6): incoming card + call bar use the image id.
    Rig c;
    CHECK(c.init(mod_dir));
    setup_online(c);
    c.ui->apply_image(403, 4, 4, solid_image(4, 4, 150, 60, 220));
    c.ev(R"({"t":"call","state":"ringing_in","kind":"dm","id":"c1","title":"Alex","subtitle":"Voice call","guild":"","channel":"","participants":[],"avatar":403,"started_at":0,"muted":false,"privacy_code":""})");
    c.render();
    CHECK(near(pixel(*c.ui, 256, 64), 150, 60, 220, 24));  // incoming caller avatar circle
    CHECK(near(pixel(*c.ui, 256, 44), 150, 60, 220, 24));  // still inside the 40px circle
    // Rounded circle corner stays card surface, not image.
    CHECK(near(pixel(*c.ui, 222, 26), 23, 24, 27, 24));
    c.ev("{\"t\":\"call\",\"state\":\"connected\",\"kind\":\"dm\",\"id\":\"c1\",\"title\":\"Alex\",\"subtitle\":\"Voice call\",\"guild\":\"\",\"channel\":\"\",\"participants\":[],\"avatar\":403,\"started_at\":" +
         std::to_string(T0 - 5000) + ",\"muted\":false,\"privacy_code\":\"\"}");
    c.render();
    CHECK(near(pixel(*c.ui, 36, 36), 150, 60, 220, 24));  // call bar avatar (centre)
    CHECK(near(pixel(*c.ui, 28, 36), 150, 60, 220, 24));
    // Group incoming call with an avatar id also shows the picture instead of the group glyph.
    c.ev(R"({"t":"call","state":"ringing_in","kind":"group","id":"c3","title":"Design Squad","subtitle":"3 people","guild":"","channel":"","participants":["Alex","Sam","Jo"],"avatar":403,"started_at":0,"muted":false,"privacy_code":""})");
    c.render();
    CHECK(near(pixel(*c.ui, 256, 64), 150, 60, 220, 24));
}

static const char* kChannelMediaPhoto = R"({"t":"channel","kind":"dm","id":"c1","title":"Alex","subtitle":"online","icon":201,"color":0,
  "voice_members":[],"can_call":true,"has_more":false,"unread":0,"typing":[],
  "messages":[
    {"id":"mm1","author":"Alex","author_id":"u1","avatar":201,"color":0,"time":"Today at 2:20 PM","text":"","own":false,"system":false,"mentions":[],"reply":"","attachment":"","media":[{"id":601,"kind":"photo","width":400,"height":300}],"edited":false}
  ]})";

static const char* kChannelMediaGif = R"({"t":"channel","kind":"dm","id":"c1","title":"Alex","subtitle":"online","icon":201,"color":0,
  "voice_members":[],"can_call":true,"has_more":false,"unread":0,"typing":[],
  "messages":[
    {"id":"mm2","author":"Alex","author_id":"u1","avatar":201,"color":0,"time":"Today at 2:21 PM","text":"","own":false,"system":false,"mentions":[],"reply":"","attachment":"","media":[{"id":602,"kind":"gif","width":400,"height":300}],"edited":false}
  ]})";

// Media-only chat message geometry (512x1024, no inset/overlay, empty typing):
//   box.y=6, body_h=270 (media 380x285 clamped to 346.67x260 + 10 gap), total=302,
//   msgs_bot=912 -> content_top=610 -> msg y=616 -> group header 26 -> draw_rich y=642
//   -> media card at (72, 644) size 346.67x260 (centre ~(245, 774)).
static void test_media_render(const std::string& mod_dir) {
    // Placeholder -> static photo -> aspect fit inside the card.
    {
        Rig r;
        CHECK(r.init(mod_dir));
        setup_online(r);
        open_chat(r);
        r.ev(kChannelMediaPhoto);
        r.clear_sent();
        r.render();
        // Placeholder: dark panel rgb(30,31,35) + centered label, image requested once.
        CHECK(near(pixel(*r.ui, 100, 660), 30, 31, 35, 6));
        CHECK(count_if(*r.ui, Rect{185, 778, 310, 804},
                       [](Px p) { return p.r + p.g + p.b > 330; }) > 8);  // "Photo" label
        CHECK(r.count_sent("{\"t\":\"image_need\",\"id\":601}") == 1);
        r.render();
        CHECK(r.count_sent("{\"t\":\"image_need\",\"id\":601}") == 1);

        // Apply a 4x4 red photo: the card fills with it, preserving the image aspect (letterboxed
        // to a centered square inside the 4:3 card) on the dark rounded backing.
        r.ui->apply_image(601, 4, 4, solid_image(4, 4, 235, 50, 45));
        r.render();
        CHECK(near(pixel(*r.ui, 245, 774), 235, 50, 45, 24));
        CHECK(near(pixel(*r.ui, 130, 700), 235, 50, 45, 24));
        CHECK(near(pixel(*r.ui, 88, 774), 17, 18, 21, 8));  // left letterbox bar
        CHECK(!near(pixel(*r.ui, 88, 774), 235, 50, 45, 20));
        int red_px = count_if(*r.ui, Rect{110, 644, 382, 904},
                              [](Px p) { return p.r > 190 && p.g < 100 && p.b < 100; });
        CHECK(red_px > 20000);
        CHECK(r.count_sent("{\"t\":\"image_need\",\"id\":601}") == 1);
    }

    // Animated GIF: placeholder "GIF", 3-frame animation changes color with now_ms, animating().
    {
        Rig a;
        CHECK(a.init(mod_dir));
        setup_online(a);
        open_chat(a);
        a.ev(kChannelMediaGif);
        a.clear_sent();
        a.render(T0);
        CHECK(near(pixel(*a.ui, 100, 660), 30, 31, 35, 6));
        CHECK(count_if(*a.ui, Rect{200, 778, 300, 804},
                       [](Px p) { return p.r + p.g + p.b > 330; }) > 4);  // "GIF" label
        CHECK(a.count_sent("{\"t\":\"image_need\",\"id\":602}") == 1);
        CHECK(!a.ui->animating());

        std::vector<uint8_t> frames(3 * 4 * 4 * 4);
        const uint8_t cols[3][3] = {{240, 40, 40}, {40, 220, 60}, {50, 70, 240}};
        for (int f = 0; f < 3; ++f) {
            for (int i = 0; i < 16; ++i) {
                size_t at = (static_cast<size_t>(f) * 16 + i) * 4;
                frames[at + 0] = cols[f][0];
                frames[at + 1] = cols[f][1];
                frames[at + 2] = cols[f][2];
                frames[at + 3] = 255;
            }
        }
        std::vector<uint16_t> durations = {200, 200, 200};
        a.ui->apply_animation(602, 4, 4, durations, frames);
        CHECK(a.ui->animating());
        a.render(T0);  // t=0 ms -> frame 0 (red)
        CHECK(near(pixel(*a.ui, 245, 774), 240, 40, 40, 24));
        CHECK(near(pixel(*a.ui, 88, 774), 17, 18, 21, 8));  // square frame letterboxed
        a.render(T0 + 300);  // t=300 ms -> frame 1 (green)
        CHECK(near(pixel(*a.ui, 245, 774), 40, 220, 60, 24));
        a.render(T0 + 450);  // t=450 ms -> frame 2 (blue)
        CHECK(near(pixel(*a.ui, 245, 774), 50, 70, 240, 24));
        a.render(T0 + 600);  // loops back to frame 0 (red)
        CHECK(near(pixel(*a.ui, 245, 774), 240, 40, 40, 24));
        CHECK(a.count_sent("{\"t\":\"image_need\",\"id\":602}") == 1);

        // A one-frame animation renders its frame but does not count as animating.
        std::vector<uint8_t> one(4 * 4 * 4);
        for (size_t i = 0; i < 16; ++i) {
            one[i * 4 + 0] = 240; one[i * 4 + 1] = 40; one[i * 4 + 2] = 40; one[i * 4 + 3] = 255;
        }
        a.ui->apply_animation(602, 4, 4, {100}, one);
        CHECK(!a.ui->animating());
        a.render(T0);
        CHECK(near(pixel(*a.ui, 245, 774), 240, 40, 40, 24));
        a.ui->apply_animation(602, 4, 4, durations, frames);
        CHECK(a.ui->animating());

        // A static image with the same id supersedes the animation; re-applying animation wins.
        a.ui->apply_image(602, 4, 4, solid_image(4, 4, 240, 220, 40));
        CHECK(!a.ui->animating());
        a.render(T0);
        CHECK(near(pixel(*a.ui, 245, 774), 240, 220, 40, 24));
        a.ui->apply_animation(602, 4, 4, durations, frames);
        CHECK(a.ui->animating());
        a.render(T0);
        CHECK(near(pixel(*a.ui, 245, 774), 240, 40, 40, 24));

        // Leaving Chat turns animating() off even though the animation stays cached.
        a.ui->on_edit_key(0x1B, 0, 0, T0 + 700);
        CHECK(!a.ui->animating());
        a.render(T0 + 700);
    }

    // Plus button in chat: emits attach_open and shows the info flash.
    {
        Rig p;
        CHECK(p.init(mod_dir));
        setup_online(p);
        open_chat(p);
        p.clear_sent();
        p.render();
        p.snapshot();
        p.press(PRESS_LEFT);   // Input -> Plus
        p.press(PRESS_ACCEPT);
        CHECK(p.count_sent("{\"t\":\"attach_open\",\"channel\":\"c1\"}") == 1);
        p.render();
        CHECK(p.diff_with_snapshot() > 150);
    }
}

// AC28-AC30: custom emoji image in chat + reaction pill, action sheet, reply banner and the
// picker's Server tab render.
static void test_reactions_reply_forward_custom_render(const std::string& mod_dir) {
    Rig h;
    CHECK(h.init(mod_dir));
    setup_online(h);
    h.press(PRESS_DOWN);
    h.press(PRESS_ACCEPT);
    h.ev(R"({"t":"channel","kind":"dm","id":"c1","title":"Alex","subtitle":"online","icon":0,"color":0,
      "voice_members":[],"can_call":true,"has_more":false,"unread":0,"typing":[],
      "emojis":[{"id":"9001","name":"party","animated":false,"image":701}],
      "messages":[
        {"id":"m1","author":"Alex","author_id":"u1","avatar":0,"color":0,"time":"Today at 2:12 PM",
         "text":"hi <:party:9001>","own":false,"system":false,"mentions":[],"reply":"",
         "attachment":"","edited":false,
         "custom_emojis":[{"id":"9001","name":"party","animated":false,"image":701}],
         "reactions":[{"emoji":{"id":"9001","name":"party"},"count":1,"me":true,"me_burst":false,
                       "image":701,"animated":false}]}
      ]})");
    h.ui->apply_image(701, 4, 4, solid_image(4, 4, 150, 60, 220));
    h.render(T0 + 1000);
    auto purple = [](Px p) { return near(p, 150, 60, 220, 40); };
    // Chat body custom emoji (top line) and the reaction pill below it both use image 701.
    CHECK(count_if(*h.ui, Rect{88, 850, 170, 884}, purple) > 40);
    CHECK(count_if(*h.ui, Rect{70, 884, 190, 912}, purple) > 25);

    // Message action sheet overlay.
    h.snapshot();
    h.press(PRESS_UP);     // composer -> messages
    h.press(PRESS_RIGHT);  // select message
    h.press(PRESS_ACCEPT); // action sheet
    h.render(T0 + 1100);
    CHECK(h.diff_with_snapshot() > 150);

    // Reply action -> cancellable reply banner above composer.
    h.snapshot();
    h.press(PRESS_RIGHT);  // Reply
    h.press(PRESS_ACCEPT);
    h.render(T0 + 1200);
    CHECK(h.diff_with_snapshot() > 100);
    CHECK(count_if(*h.ui, Rect{12, 882, 500, 918}, [](Px p) { return p.r + p.g + p.b > 90; }) > 200);

    // Picker Server tab shows the server custom emoji image.
    h.snapshot();
    h.ui->apply_image(701, 4, 4, solid_image(4, 4, 150, 60, 220));
    h.press(PRESS_BACK);   // cancel reply
    h.press(PRESS_DOWN);   // messages -> composer
    h.press(PRESS_FIRST);  // picker Insert (Unicode tab)
    h.press(PRESS_FIRST);  // X -> Server tab
    h.render(T0 + 1300);
    CHECK(h.diff_with_snapshot() > 100);
    // Picker overlay top = 600, server grid starts 674; first cell image (19..59, 682..722).
    CHECK(near(pixel(*h.ui, 39, 702), 150, 60, 220, 40));
}

int main(int argc, char** argv) {
    std::string mod_dir = argc > 1 ? argv[1] : ".";
    test_assets_and_png(mod_dir);
    test_home_render(mod_dir);
    test_chat_render(mod_dir);
    test_guild_profile_status_render(mod_dir);
    test_voice_members_and_call_avatar(mod_dir);
    test_flash_and_misc_render(mod_dir);
    test_extra_events_render(mod_dir);
    test_media_render(mod_dir);
    test_reactions_reply_forward_custom_render(mod_dir);
    if (g_failed) {
        std::fprintf(stderr, "render_tests: %d/%d checks failed\n", g_failed, g_checks);
        return 1;
    }
    std::printf("render_tests: all %d checks passed\n", g_checks);
    return 0;
}
