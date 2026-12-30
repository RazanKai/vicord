#include "ui.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "icons.hpp"
#include "render.hpp"

// Vicord phone UI (Discord-mobile-style) on the 512x1024 canvas.
//
// Layout follows specs/vicord/ui-reference.md (Onyx dark theme): left server rail (88px, 56px
// squircles), DM rows 73px with 50px circular avatars, You Bar 378x58 at (96,938) with a 68px
// overlapping avatar and bell at x=448, grouped chat rows (50px avatar, 21px author/body,
// 15px timestamps, 7-minute grouping), 72px composer, 72px call bar, incoming call card with
// round green/red buttons, on-screen keyboard and Twemoji picker.
//
// Input / shortcuts (console + real keyboard; documented in tests/ui_tests.cpp):
//   Chat:       typing is active immediately (wants_text). Enter sends when the draft has text,
//               otherwise toggles the on-screen keyboard. Backspace/Delete delete a codepoint.
//               Tab cycles focus. Esc closes the keyboard/picker or goes back to the list.
//               FIRST (X) opens the emoji picker. SECOND (Y) sends the draft immediately when
//               it has text (closing the on-screen keyboard if open); with an empty draft it
//               starts a DM/group call (can_call) and does nothing in a server text channel.
//               Arrows move through the chat bar [ + | input | keyboard | emoji | send ] and the
//               top bar [ back | call ]; UP enters the message list (scroll + history at top;
//               LEFT/RIGHT selects a message, ACCEPT opens actions React/Reply/Forward), UP again
//               reaches the top bar / call bar. Reply banner: BACK cancels.
//   OSK:        arrows move keys, ACCEPT types, FIRST deletes, DONE / BACK closes. SECOND in a
//               chat with draft text sends it directly and closes the keyboard; otherwise SECOND
//               closes the keyboard. The number row includes the @ key ("1234567890@").
//               Real keyboard typing works in parallel.
//   Emoji:      arrows move, ACCEPT inserts (or reacts in React mode), X switches Unicode/Server
//               custom emoji tab, BACK (or SECOND) closes.
//   Calls:      call bar focus via UP from the top of a screen; LEFT/RIGHT picks mute/hang-up,
//               ACCEPT toggles mute / hangs up, DOWN/BACK leaves the call bar.
//   Incoming:   LEFT/RIGHT picks Answer/Decline, ACCEPT confirms, FIRST=Answer, SECOND=Decline.
//   Sign-in:    UP/DOWN picks [ open page | token field | sign in with token | cancel ];
//               typing enters the token when the field is focused, ACCEPT opens the keyboard,
//               Enter submits a non-empty token (or opens the keyboard when empty).
//   Home:       LEFT/RIGHT switches rail <-> list. The rail column includes the call bar (when a
//               call is active) as its top item and the You Bar as its bottom item: UP from the
//               top rail icon enters the call bar, DOWN past the last server focuses the You Bar,
//               and UP/LEFT from the You Bar returns to the last server. DOWN past the last DM
//               also focuses the You Bar. ACCEPT opens.
//   Guild:      same rail column (call bar top, You Bar bottom); channels are focusable
//               (categories skipped); ACCEPT opens a text channel or joins a voice channel; BACK
//               returns to Messages.

namespace vicord {

namespace {

// ---------------------------------------------------------------------------
// Onyx theme tokens + metrics (ui-reference.md)
// ---------------------------------------------------------------------------
const Color C_BG = rgb(0, 0, 0);
const Color C_BASE = rgb(11, 11, 14);
const Color C_SURFACE = rgb(18, 18, 20);
const Color C_CARD = rgb(23, 24, 27);
const Color C_INPUT = rgb(16, 16, 19);
const Color C_ELEV = rgb(30, 31, 35);
const Color C_ROW_SEL = rgb(43, 45, 49);
const Color C_CHATBOX = rgb(34, 35, 39);
const Color C_LINE = rgb(255, 255, 255, 16);
const Color C_LINE_STRONG = rgb(255, 255, 255, 28);
const Color C_BLURPLE = rgb(88, 101, 242);
const Color C_BLURPLE_DARK = rgb(71, 82, 196);
const Color C_TEXT = rgb(242, 243, 245);
const Color C_BODY = rgb(219, 222, 225);
const Color C_MUTED = rgb(148, 155, 164);
const Color C_MUTED2 = rgb(129, 130, 138);
const Color C_FAINT = rgb(108, 111, 120);
const Color C_GREEN = rgb(35, 165, 90);
const Color C_YELLOW = rgb(240, 178, 50);
const Color C_RED = rgb(242, 63, 67);
const Color C_OFFLINE = rgb(128, 132, 142);
const Color C_LINK = rgb(118, 175, 246);
const Color C_MENTION_TEXT = rgb(205, 215, 255);
const Color C_MENTION_BG = rgb(88, 101, 242, 82);

const float FS_TITLE = 31.0f;
const float FS_HEADER = 25.0f;
const float FS_NAME = 21.0f;
const float FS_BODY = 21.0f;
const float FS_PREVIEW = 18.0f;
const float FS_SUB = 16.0f;
const float FS_TIME = 15.0f;
const float FS_BADGE = 14.0f;
const float FS_HINT = 13.0f;

const int RAIL_W = 88;
const float RAIL_ITEM = 56.0f;
const float RAIL_PITCH = 67.0f;
const int YOU_X = 96, YOU_Y = 938, YOU_W = 378, YOU_H = 58, YOU_R = 21;
const float YOU_AV_CX = 65.0f, YOU_AV_CY = 967.0f, YOU_AV_R = 34.0f;
const float YOU_BELL_CX = 448.0f, YOU_BELL_CY = 967.0f, YOU_BELL_R = 26.0f;
const int FOOTER_H = 26;
const int CALLBAR_H = 72;
const int INCOMING_H = 284;  // floating card (y=8..276) + 8px gap
const int BANNER_H = 28;
const int OSK_H = 352;
const int PICKER_H = 424;
const int COMPOSER_H = 72;
const int TOPBAR_H = 72;
const int HOME_LIST_TOP_OFF = 138;
const int GUILD_LIST_TOP_OFF = 134;
const int DM_ROW_H = 73;
const int FRIEND_ROW_H = 76;
const float CHAT_TEXT_X = 72.0f;
const float CHAT_TEXT_W = SCREEN_W - CHAT_TEXT_X - 14.0f;

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------
std::string trim_copy(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\n' || s[a] == '\r')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\n' || s[b - 1] == '\r')) --b;
    return s.substr(a, b - a);
}

std::string truncate_codepoints(const std::string& s, size_t max_cps) {
    std::vector<uint32_t> cps = decode_utf8(s);
    if (cps.size() <= max_cps) return s;
    std::string out;
    for (size_t i = 0; i < max_cps; ++i) out += encode_utf8(cps[i]);
    return out;
}

size_t codepoint_count(const std::string& s) { return decode_utf8(s).size(); }

void pop_last_codepoint(std::string& s) {
    if (s.empty()) return;
    size_t i = s.size() - 1;
    while (i > 0 && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) --i;
    s.resize(i);
}

std::string utf8_upper_first(const std::string& s) {
    std::vector<uint32_t> cps = decode_utf8(s);
    while (!cps.empty() && cps[0] == ' ') cps.erase(cps.begin());
    if (cps.empty()) return "?";
    uint32_t cp = cps[0];
    if (cp >= 'a' && cp <= 'z') cp -= 32;
    else if (cp >= 0xE0 && cp <= 0xFE && cp != 0xF7) cp -= 32;
    else if (cp >= 0x3B1 && cp <= 0x3C9) cp -= 32;
    else if (cp >= 0x430 && cp <= 0x44F) cp -= 32;
    return encode_utf8(cp);
}

std::string uppercase_ascii(std::string s) {
    for (char& c : s)
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    return s;
}

std::string status_label(const std::string& st) {
    if (st == "online") return "Online";
    if (st == "idle") return "Idle";
    if (st == "dnd") return "Do Not Disturb";
    if (st == "offline") return "Offline";
    if (st == "streaming") return "Streaming";
    if (st == "invisible") return "Invisible";
    return "Offline";
}

Color status_color(const std::string& st) {
    if (st == "online") return C_GREEN;
    if (st == "idle") return C_YELLOW;
    if (st == "dnd") return C_RED;
    if (st == "streaming") return rgb(89, 54, 149);
    return C_OFFLINE;
}

std::string join_names(const std::vector<std::string>& names, size_t max_n, const char* sep = ", ") {
    std::string out;
    for (size_t i = 0; i < names.size() && i < max_n; ++i) {
        if (!out.empty()) out += sep;
        out += names[i];
    }
    if (names.size() > max_n) out += " +" + std::to_string(names.size() - max_n);
    return out;
}

std::string format_timer(int64_t started_at, int64_t now_ms) {
    int64_t ms = started_at > 0 ? now_ms - started_at : 0;
    if (ms < 0) ms = 0;
    int64_t total_s = ms / 1000;
    int64_t h = total_s / 3600;
    int64_t m = (total_s % 3600) / 60;
    int64_t s = total_s % 60;
    char buf[32];
    if (h > 0) {
        std::snprintf(buf, sizeof buf, "%lld:%02lld:%02lld", static_cast<long long>(h),
                      static_cast<long long>(m), static_cast<long long>(s));
    } else {
        std::snprintf(buf, sizeof buf, "%02lld:%02lld", static_cast<long long>(m),
                      static_cast<long long>(s));
    }
    return buf;
}

bool parse_clock(const std::string& t, int& minutes) {
    bool found = false;
    int best = 0;
    for (size_t i = 0; i < t.size(); ++i) {
        if (t[i] < '0' || t[i] > '9') continue;
        if (i > 0 && t[i - 1] >= '0' && t[i - 1] <= '9') continue;
        size_t j = i;
        int hh = 0, digits = 0;
        while (j < t.size() && t[j] >= '0' && t[j] <= '9' && digits < 2) {
            hh = hh * 10 + (t[j] - '0');
            ++j;
            ++digits;
        }
        if (j >= t.size() || t[j] != ':') continue;
        size_t k = j + 1;
        if (k + 1 >= t.size() || t[k] < '0' || t[k] > '9' || t[k + 1] < '0' || t[k + 1] > '9') continue;
        if (k + 2 < t.size() && t[k + 2] >= '0' && t[k + 2] <= '9') continue;
        int mm = (t[k] - '0') * 10 + (t[k + 1] - '0');
        if (hh > 23 || mm > 59) {
            i = k + 1;
            continue;
        }
        size_t p = k + 2;
        while (p < t.size() && t[p] == ' ') ++p;
        bool pm = false, am = false;
        if (p + 1 < t.size()) {
            char a = static_cast<char>(std::toupper(static_cast<unsigned char>(t[p])));
            char b = static_cast<char>(std::toupper(static_cast<unsigned char>(t[p + 1])));
            if (a == 'P' && b == 'M') pm = true;
            if (a == 'A' && b == 'M') am = true;
        }
        if (pm || am) {
            if (hh == 12) hh = 0;
            if (pm) hh += 12;
        }
        best = hh * 60 + mm;
        found = true;
        i = k + 1;
    }
    if (found) minutes = best;
    return found;
}

// ---------------------------------------------------------------------------
// Data model
// ---------------------------------------------------------------------------
struct AccountInfo {
    std::string id, name, display, status;
    uint32_t avatar = 0;
    int color = 0;
    bool valid = false;
};

struct LoginInfo {
    std::string state = "idle";
    std::string url, message;
};

struct YouInfo {
    std::string id, name, display, status;
    uint32_t avatar = 0;
    int color = 0;
    int unread = 0;
};

struct DmRow {
    std::string id, name, status, preview, time;
    bool is_group = false;
    uint32_t icon = 0;
    int color = 0;
    int unread = 0;
    bool mention = false;
};

struct ServerRow {
    std::string id, name;
    uint32_t icon = 0;
    int color = 0;
    int unread = 0;
    int mention = 0;
    bool voice_active = false;
};

struct FriendRow {
    std::string id, name, status, activity;
    uint32_t avatar = 0;
};

struct VoiceMember {
    std::string name;
    uint32_t avatar = 0;  // helper image id (0 = letter fallback)
};

struct ChannelRow {
    std::string id, name, type;
    int unread = 0;
    int mention = 0;
    std::vector<VoiceMember> members;  // from member_details, or name-only from members
};

struct GuildView {
    std::string id, name;
    uint32_t icon = 0;
    int color = 0;
    std::vector<ChannelRow> channels;
    bool loaded = false;
};

struct CallInfo {
    std::string state = "idle";
    std::string kind = "none";
    std::string id, title, subtitle, guild, channel;
    std::vector<std::string> participants;
    uint32_t avatar = 0;  // caller/group avatar image id (0 = fallback icon/initial)
    int64_t started_at = 0;
    bool muted = false;
    std::string privacy_code;

    bool active() const {
        return !state.empty() && state != "idle" && !kind.empty() && kind != "none";
    }
    bool ringing_in() const {
        return state == "ringing_in" && (kind == "dm" || kind == "group");
    }
};

// ---- rich text (Discord markdown-lite) layout ----
enum : uint8_t {
    RF_BOLD = 1,
    RF_ITALIC = 2,
    RF_UNDERLINE = 4,
    RF_STRIKE = 8,
    RF_CODE = 16,
    RF_LINK = 32,
    RF_MENTION = 64,
    RF_SPOILER = 128,
};

struct RichItem {
    bool emoji = false;
    bool custom_emoji = false;
    std::string text;
    std::string key;
    std::string custom_id;
    std::string custom_name;
    bool custom_animated = false;
    uint8_t flags = 0;
    float x = 0.0f;
    float w = 0.0f;
};

struct CustomEmojiInfo {
    std::string id;
    std::string name;
    bool animated = false;
    uint32_t image = 0;
};

struct ReactionInfo {
    std::string emoji_id;    // empty for Unicode emoji
    std::string emoji_name;  // raw Unicode char or custom emoji name
    int count = 0;
    bool me = false;
    bool me_burst = false;
    uint32_t image = 0;
    bool animated = false;
};

struct RichRow {
    enum Kind { Line, Code, Attach, Media } kind = Line;
    float top = 0.0f;
    float h = 26.0f;
    bool blank = false;
    std::vector<RichItem> items;
    std::vector<std::string> code_lines;
    float code_w = 0.0f;
    std::string attach;
    float media_w = 0.0f;
    float media_h = 0.0f;
    int media_index = -1;
};

struct MessageLayout {
    bool valid = false;
    bool system = false;
    bool has_reply = false;
    std::string reply_text;
    float reply_h = 0.0f;
    bool has_forwarded = false;
    std::string forwarded_from;
    float forwarded_h = 0.0f;
    bool has_reactions = false;
    float reactions_h = 0.0f;
    std::vector<RichRow> rows;
    std::vector<std::string> sys_lines;
    float sys_h = 0.0f;
    float body_h = 0.0f;
};

struct Message {
    struct MediaItem {
        uint32_t image = 0;
        bool gif = false;
        int width = 0;   // display width hint (aspect ratio source)
        int height = 0;  // display height hint
    };
    std::string id, author, author_id, time, text, reply, attachment;
    std::string reply_id, reply_text;
    bool reply_deleted = false;
    bool forwarded = false;
    std::string forwarded_from;
    std::vector<ReactionInfo> reactions;
    std::vector<CustomEmojiInfo> custom_emojis;
    uint32_t avatar = 0;
    int color = 0;
    bool own = false;
    bool system = false;
    bool edited = false;
    std::vector<std::string> mentions;
    std::vector<MediaItem> media;
    std::shared_ptr<MessageLayout> layout;
};

struct Conversation {
    std::string kind, id, title, subtitle;
    uint32_t icon = 0;
    int color = 0;
    std::vector<std::string> voice_members;
    bool can_call = false;
    std::vector<Message> messages;
    std::vector<CustomEmojiInfo> emojis;
    std::vector<std::string> typing;
    std::string reply_id, reply_author, reply_preview;
    bool has_more = false;
    int unread = 0;
    int unread_divider = -1;
    bool loaded = false;
    double scroll_bottom = 0.0;
    bool history_pending = false;
};

// ---- markdown parsing / layout ----
struct MdRun {
    std::string text;
    uint8_t flags = 0;
    bool custom_emoji = false;
    std::string custom_id;
    std::string custom_name;
    bool custom_animated = false;
};

// Parses a Discord custom emoji tag <:name:id> / <a:name:id> at s[i..e). Returns true and
// advances tag_end past '>' on success.
bool parse_custom_tag_at(const std::string& s, size_t i, size_t e, size_t& tag_end,
                         std::string& id, std::string& name, bool& animated) {
    if (i + 4 >= e || s[i] != '<') return false;
    size_t p = i + 1;
    bool anim = false;
    if (p < e && s[p] == 'a') {
        anim = true;
        ++p;
    }
    if (p >= e || s[p] != ':') return false;
    ++p;
    size_t name_start = p;
    while (p < e && s[p] != ':' && s[p] != '>' && s[p] != 10) ++p;
    if (p >= e || s[p] != ':' || p == name_start) return false;
    size_t name_end = p;
    ++p;
    size_t id_start = p;
    while (p < e && s[p] >= '0' && s[p] <= '9') ++p;
    if (p == id_start || p >= e || s[p] != '>') return false;
    std::string nm = s.substr(name_start, name_end - name_start);
    if (nm.size() > 64) return false;
    id = s.substr(id_start, p - id_start);
    if (id.size() > 24) return false;
    name = nm;
    animated = anim;
    tag_end = p + 1;
    return true;
}

void append_run(std::vector<MdRun>& out, const std::string& text, uint8_t flags) {
    if (text.empty()) return;
    if (!out.empty() && out.back().flags == flags) {
        out.back().text += text;
    } else {
        {
            MdRun run;
            run.text = text;
            run.flags = flags;
            out.push_back(std::move(run));
        }
    }
}

bool starts_with_at(const std::string& s, size_t i, size_t e, const char* lit) {
    size_t n = std::strlen(lit);
    return i + n <= e && s.compare(i, n, lit) == 0;
}

std::string normalize_emoji_key(const std::vector<uint32_t>& cps, size_t a, size_t b) {
    std::string key;
    char buf[16];
    for (size_t i = a; i < b; ++i) {
        if (cps[i] == 0xFE0F) continue;
        if (!key.empty()) key.push_back('-');
        std::snprintf(buf, sizeof buf, "%x", static_cast<unsigned>(cps[i]));
        key += buf;
    }
    return key;
}

bool is_emoji_candidate(uint32_t cp) {
    if (cp >= 0x1F000 && cp <= 0x1FAFF) return true;
    if (cp == 0xA9 || cp == 0xAE || cp == 0x2122 || cp == 0x2139 || cp == 0x203C || cp == 0x2049)
        return true;
    if (cp >= 0x2190 && cp <= 0x2BFF) return true;
    if (cp == '#' || cp == '*' || (cp >= '0' && cp <= '9')) return true;
    return false;
}

void parse_inline(const std::string& s, size_t b, size_t e, const std::vector<std::string>& mentions,
                  uint8_t flags, int depth, std::vector<MdRun>& out) {
    size_t i = b;
    auto find_close = [&](const char* marker, size_t from) -> size_t {
        size_t mlen = std::strlen(marker);
        size_t p = s.find(marker, from);
        if (p == std::string::npos || p + mlen > e) return std::string::npos;
        return p;
    };
    while (i < e) {
        char c = s[i];
        if (c == '\\' && i + 1 < e) {
            append_run(out, s.substr(i + 1, 1), flags);
            i += 2;
            continue;
        }
        if (c == '*' && i + 1 < e && s[i + 1] == '*') {
            size_t close = find_close("**", i + 2);
            if (close != std::string::npos && close > i + 2 && depth < 4) {
                parse_inline(s, i + 2, close, mentions, static_cast<uint8_t>(flags | RF_BOLD), depth + 1, out);
                i = close + 2;
                continue;
            }
            append_run(out, "**", flags);
            i += 2;
            continue;
        }
        if (c == '_' && i + 1 < e && s[i + 1] == '_') {
            size_t close = find_close("__", i + 2);
            if (close != std::string::npos && close > i + 2 && depth < 4) {
                parse_inline(s, i + 2, close, mentions, static_cast<uint8_t>(flags | RF_UNDERLINE), depth + 1, out);
                i = close + 2;
                continue;
            }
            append_run(out, "__", flags);
            i += 2;
            continue;
        }
        if (c == '~' && i + 1 < e && s[i + 1] == '~') {
            size_t close = find_close("~~", i + 2);
            if (close != std::string::npos && close > i + 2 && depth < 4) {
                parse_inline(s, i + 2, close, mentions, static_cast<uint8_t>(flags | RF_STRIKE), depth + 1, out);
                i = close + 2;
                continue;
            }
            append_run(out, "~~", flags);
            i += 2;
            continue;
        }
        if (c == '|' && i + 1 < e && s[i + 1] == '|') {
            size_t close = find_close("||", i + 2);
            if (close != std::string::npos && close > i + 2 && depth < 4) {
                parse_inline(s, i + 2, close, mentions, static_cast<uint8_t>(flags | RF_SPOILER), depth + 1, out);
                i = close + 2;
                continue;
            }
            append_run(out, "||", flags);
            i += 2;
            continue;
        }
        if (c == '`') {
            size_t close = s.find('`', i + 1);
            if (close != std::string::npos && close < e && close > i + 1) {
                append_run(out, s.substr(i + 1, close - i - 1), static_cast<uint8_t>(flags | RF_CODE));
                i = close + 1;
                continue;
            }
        }
        if (c == '*') {
            size_t close = s.find('*', i + 1);
            if (close != std::string::npos && close < e && close > i + 1 && depth < 4) {
                // Don't treat the first half of a "**" as italic.
                if (!(close + 1 < e && s[close + 1] == '*') || true) {
                    // If the closing '*' is the start of "**", look further.
                    size_t p = close;
                    while (p + 1 < e && s[p] == '*' && s[p + 1] == '*') {
                        size_t alt = s.find('*', p + 2);
                        if (alt == std::string::npos || alt >= e) break;
                        p = alt;
                    }
                    if (p > i + 1 && p < e) {
                        parse_inline(s, i + 1, p, mentions, static_cast<uint8_t>(flags | RF_ITALIC), depth + 1, out);
                        i = p + 1;
                        continue;
                    }
                }
            }
        }
        if (c == '@') {
            size_t best_len = 0;
            std::string best_text;
            auto try_name = [&](const std::string& nm) {
                if (nm.empty()) return;
                std::string tok = "@" + nm;
                if (i + tok.size() > e) return;
                if (s.compare(i, tok.size(), tok) != 0) return;
                size_t after = i + tok.size();
                if (after < e) {
                    unsigned char ch = static_cast<unsigned char>(s[after]);
                    if (std::isalnum(ch) || ch == '_') return;
                }
                if (tok.size() > best_len) {
                    best_len = tok.size();
                    best_text = tok;
                }
            };
            for (const auto& nm : mentions) try_name(nm);
            try_name("everyone");
            try_name("here");
            if (best_len > 0) {
                append_run(out, best_text, static_cast<uint8_t>(flags | RF_MENTION));
                i += best_len;
                continue;
            }
        }
        if (c == '<') {
            size_t tag_end = 0;
            std::string cid, cname;
            bool canim = false;
            if (parse_custom_tag_at(s, i, e, tag_end, cid, cname, canim)) {
                MdRun run;
                run.custom_emoji = true;
                run.custom_id = cid;
                run.custom_name = cname;
                run.custom_animated = canim;
                run.flags = flags;
                out.push_back(std::move(run));
                i = tag_end;
                continue;
            }
        }
        if ((c == 'h' && (starts_with_at(s, i, e, "http://") || starts_with_at(s, i, e, "https://"))) ||
            (c == 'w' && starts_with_at(s, i, e, "www."))) {
            size_t j = i;
            while (j < e && s[j] != ' ' && s[j] != '\n' && s[j] != '\t') ++j;
            append_run(out, s.substr(i, j - i), static_cast<uint8_t>(flags | RF_LINK));
            i = j;
            continue;
        }
        append_run(out, s.substr(i, 1), flags);
        ++i;
    }
}

struct MdToken {
    enum Kind { Word, Space, Newline, Emoji, CustomEmoji } kind = Word;
    std::string text;
    std::string key;
    std::string custom_id;
    std::string custom_name;
    bool custom_animated = false;
    uint8_t flags = 0;
    float w = 0.0f;
};

int token_font(uint8_t flags) {
    if (flags & (RF_BOLD | RF_MENTION)) return TextRenderer::BOLD;
    if (flags & RF_CODE) return TextRenderer::MEDIUM;
    return TextRenderer::REGULAR;
}

float token_size(uint8_t flags) { return (flags & RF_CODE) ? 19.5f : FS_BODY; }

const float EMOJI_SIZE = 26.0f;

void layout_inline(const std::string& text, const std::vector<std::string>& mentions,
                   const TextRenderer& tr, EmojiStore& emojis, float max_w, std::vector<RichRow>& rows) {
    if (text.empty()) return;
    std::vector<MdRun> runs;
    parse_inline(text, 0, text.size(), mentions, 0, 0, runs);
    std::vector<MdToken> tokens;
    auto flush_word = [&](std::string& word, uint8_t flags) {
        if (word.empty()) return;
        MdToken tok;
        tok.kind = MdToken::Word;
        tok.text = word;
        tok.flags = flags;
        tok.w = tr.width(token_font(flags), token_size(flags), word);
        tokens.push_back(std::move(tok));
        word.clear();
    };
    std::string word;
    for (const MdRun& run : runs) {
        if (run.custom_emoji) {
            flush_word(word, run.flags);
            MdToken tok;
            tok.kind = MdToken::CustomEmoji;
            tok.custom_id = run.custom_id;
            tok.custom_name = run.custom_name;
            tok.custom_animated = run.custom_animated;
            tok.flags = run.flags;
            tok.w = EMOJI_SIZE + 2.0f;
            tokens.push_back(std::move(tok));
            continue;
        }
        std::vector<uint32_t> cps = decode_utf8(run.text);
        size_t j = 0;
        while (j < cps.size()) {
            uint32_t cp = cps[j];
            if (cp == '\n') {
                flush_word(word, run.flags);
                MdToken tok;
                tok.kind = MdToken::Newline;
                tokens.push_back(tok);
                ++j;
                continue;
            }
            if (cp == ' ' || cp == '\t') {
                flush_word(word, run.flags);
                if (!tokens.empty() && tokens.back().kind != MdToken::Space &&
                    tokens.back().kind != MdToken::Newline) {
                    MdToken tok;
                    tok.kind = MdToken::Space;
                    tok.flags = run.flags;
                    tok.w = tr.width(token_font(run.flags), token_size(run.flags), " ");
                    tokens.push_back(tok);
                }
                ++j;
                continue;
            }
            if (is_emoji_candidate(cp)) {
                size_t consumed = 0;
                const Image* img = emojis.lookup_cluster(cps, j, consumed);
                if (img && consumed > 0) {
                    flush_word(word, run.flags);
                    MdToken tok;
                    tok.kind = MdToken::Emoji;
                    tok.key = normalize_emoji_key(cps, j, j + consumed);
                    tok.flags = run.flags;
                    tok.w = EMOJI_SIZE + 2.0f;
                    tokens.push_back(std::move(tok));
                    j += consumed;
                    continue;
                }
                if (consumed > 1) {
                    // Known emoji whose PNG failed to load: keep the characters as text.
                    for (size_t k = 0; k < consumed; ++k) word += encode_utf8(cps[j + k]);
                    j += consumed;
                    continue;
                }
            }
            word += encode_utf8(cp);
            ++j;
        }
        flush_word(word, run.flags);
    }
    // Greedy wrap into RichRows.
    std::vector<RichItem> cur;
    float cur_w = 0.0f;
    bool pending_space = false;
    float space_w = tr.width(TextRenderer::REGULAR, FS_BODY, " ");
    auto flush_line = [&]() {
        RichRow row;
        row.kind = RichRow::Line;
        row.h = 26.0f;
        row.items = std::move(cur);
        if (row.items.empty()) row.blank = true;
        rows.push_back(std::move(row));
        cur.clear();
        cur_w = 0.0f;
        pending_space = false;
    };
    auto add_item = [&](RichItem item) {
        if (pending_space && !cur.empty()) {
            RichItem sp;
            sp.text = " ";
            sp.flags = 0;
            sp.w = space_w;
            sp.x = cur_w;
            cur_w += space_w;
            cur.push_back(std::move(sp));
        }
        pending_space = false;
        item.x = cur_w;
        cur_w += item.w;
        cur.push_back(std::move(item));
    };
    for (const MdToken& tok : tokens) {
        if (tok.kind == MdToken::Space) {
            if (!cur.empty()) pending_space = true;
            continue;
        }
        if (tok.kind == MdToken::Newline) {
            if (cur.empty()) {
                RichRow row;
                row.kind = RichRow::Line;
                row.blank = true;
                row.h = 13.0f;
                rows.push_back(std::move(row));
            } else {
                flush_line();
            }
            pending_space = false;
            continue;
        }
        if (tok.kind == MdToken::Emoji) {
            float need = tok.w + (pending_space ? space_w : 0.0f);
            if (!cur.empty() && cur_w + need > max_w) flush_line();
            RichItem item;
            item.emoji = true;
            item.key = tok.key;
            item.flags = tok.flags;
            item.w = tok.w;
            item.x = 0.0f;
            add_item(std::move(item));
            continue;
        }
        if (tok.kind == MdToken::CustomEmoji) {
            float need = tok.w + (pending_space ? space_w : 0.0f);
            if (!cur.empty() && cur_w + need > max_w) flush_line();
            RichItem item;
            item.emoji = true;
            item.custom_emoji = true;
            item.custom_id = tok.custom_id;
            item.custom_name = tok.custom_name;
            item.custom_animated = tok.custom_animated;
            item.flags = tok.flags;
            item.w = tok.w;
            item.x = 0.0f;
            add_item(std::move(item));
            continue;
        }
        // Word token
        float need = tok.w + (pending_space ? space_w : 0.0f);
        if (!cur.empty() && cur_w + need > max_w) flush_line();
        if (tok.w <= max_w) {
            RichItem item;
            item.text = tok.text;
            item.flags = tok.flags;
            item.w = tok.w;
            add_item(std::move(item));
        } else {
            // Break a too-long word (URL, unbroken run) by codepoints across lines. Each line
            // gets only its own chunk: after flushing we start the next chunk with the new
            // codepoint alone (never re-prepend the previous chunk, which duplicated prefixes).
            std::vector<uint32_t> cps = decode_utf8(tok.text);
            std::string chunk;
            for (uint32_t cp : cps) {
                std::string ch = encode_utf8(cp);
                if (!chunk.empty() &&
                    tr.width(token_font(tok.flags), token_size(tok.flags), chunk + ch) > max_w) {
                    RichItem item;
                    item.text = chunk;
                    item.flags = tok.flags;
                    item.w = tr.width(token_font(tok.flags), token_size(tok.flags), chunk);
                    add_item(std::move(item));
                    flush_line();
                    chunk.clear();
                }
                chunk += ch;
            }
            if (!chunk.empty()) {
                RichItem item;
                item.text = chunk;
                item.flags = tok.flags;
                item.w = tr.width(token_font(tok.flags), token_size(tok.flags), chunk);
                add_item(std::move(item));
            }
        }
    }
    if (!cur.empty()) flush_line();
}

void build_message_layout(Message& m, const TextRenderer& tr, EmojiStore& emojis, float max_w) {
    auto lay = std::make_shared<MessageLayout>();
    lay->system = m.system;
    lay->reply_text = m.reply;
    lay->has_reply = !trim_copy(m.reply).empty() || !m.reply_id.empty() || m.reply_deleted;
    lay->reply_h = lay->has_reply ? 26.0f : 0.0f;
    lay->has_forwarded = m.forwarded;
    lay->forwarded_from = m.forwarded_from;
    lay->forwarded_h = m.forwarded ? 22.0f : 0.0f;
    lay->has_reactions = !m.reactions.empty();
    lay->reactions_h = lay->has_reactions ? 32.0f : 0.0f;
    if (m.system) {
        lay->sys_lines = tr.wrap(TextRenderer::MEDIUM, 16.0f, m.text.empty() ? " " : m.text, max_w - 24.0f);
        lay->sys_h = static_cast<float>(lay->sys_lines.size()) * 21.0f;
        lay->valid = true;
        m.layout = lay;
        return;
    }
    const std::string& text = m.text;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t fence = text.find("```", pos);
        std::string seg = fence == std::string::npos ? text.substr(pos) : text.substr(pos, fence - pos);
        if (!seg.empty()) layout_inline(seg, m.mentions, tr, emojis, max_w, lay->rows);
        if (fence == std::string::npos) break;
        size_t body_start = fence + 3;
        size_t close = text.find("```", body_start);
        std::string code = close == std::string::npos ? text.substr(body_start) : text.substr(body_start, close - body_start);
        size_t nl = code.find('\n');
        if (nl != std::string::npos) {
            std::string first = code.substr(0, nl);
            if (!first.empty() && first.size() <= 16 && first.find(' ') == std::string::npos &&
                first.find('\t') == std::string::npos) {
                code = code.substr(nl + 1);
            }
        }
        RichRow row;
        row.kind = RichRow::Code;
        size_t start = 0;
        while (start <= code.size()) {
            size_t n = code.find('\n', start);
            std::string line = n == std::string::npos ? code.substr(start) : code.substr(start, n - start);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            row.code_lines.push_back(line);
            if (n == std::string::npos) break;
            start = n + 1;
        }
        while (row.code_lines.size() > 1 && row.code_lines.back().empty()) row.code_lines.pop_back();
        if (row.code_lines.empty()) row.code_lines.push_back("");
        float cw = 0.0f;
        for (const auto& l : row.code_lines) cw = std::max(cw, tr.width(TextRenderer::MEDIUM, 16.5f, l));
        row.code_w = std::min(max_w, std::max(84.0f, cw + 26.0f));
        row.h = static_cast<float>(row.code_lines.size()) * 20.0f + 22.0f;
        lay->rows.push_back(std::move(row));
        if (close == std::string::npos) break;
        pos = close + 3;
    }
    if (!m.attachment.empty()) {
        RichRow row;
        row.kind = RichRow::Attach;
        row.attach = m.attachment;
        row.h = 42.0f;
        lay->rows.push_back(std::move(row));
    }
    const size_t media_count = std::min<size_t>(m.media.size(), 4);
    for (size_t i = 0; i < media_count; ++i) {
        const Message::MediaItem& mi = m.media[i];
        const float iw = static_cast<float>(mi.width > 0 ? mi.width : 4);
        const float ih = static_cast<float>(mi.height > 0 ? mi.height : 3);
        const float max_media_w = std::min(CHAT_TEXT_W, 380.0f);
        float w = max_media_w;
        float h = w * ih / iw;
        if (h > 260.0f) {
            h = 260.0f;
            w = h * iw / ih;
        }
        if (h < 80.0f) h = 80.0f;
        RichRow row;
        row.kind = RichRow::Media;
        row.media_w = w;
        row.media_h = h;
        row.media_index = static_cast<int>(i);
        row.h = h + 10.0f;
        lay->rows.push_back(std::move(row));
    }
    if (lay->rows.empty()) {
        RichRow row;
        row.kind = RichRow::Line;
        row.h = 26.0f;
        row.blank = true;
        lay->rows.push_back(std::move(row));
    }
    float y = 0.0f;
    for (auto& row : lay->rows) {
        row.top = y;
        y += row.h;
    }
    lay->body_h = y;
    lay->valid = true;
    m.layout = lay;
}

bool group_break(const Message& prev, const Message& cur) {
    if (!trim_copy(cur.reply).empty() || !cur.reply_id.empty() || cur.reply_deleted) return true;
    if (cur.forwarded) return true;
    if (prev.system || cur.system) return true;
    if (prev.author_id != cur.author_id || prev.author != cur.author) return true;
    bool py = prev.time.find("Yesterday") != std::string::npos;
    bool cy = cur.time.find("Yesterday") != std::string::npos;
    if (py != cy) return true;
    int pm = 0, cm = 0;
    if (parse_clock(prev.time, pm) && parse_clock(cur.time, cm)) {
        int d = cm - pm;
        if (d < 0) d += 1440;
        if (d > 7) return true;
    }
    return false;
}

// ---- on-screen keyboard layout (shared by input + drawing) ----
struct OskKey {
    std::string label;  // literal text, or special label when code != 0
    int code = 0;       // 0 = text key, -1 shift, -2 backspace, -3 done, -4 space
    float x = 0.0f, w = 0.0f;
};

std::vector<std::vector<OskKey>> build_osk_rows() {
    std::vector<std::vector<OskKey>> rows;
    const float margin = 8.0f, gap = 5.0f, W = SCREEN_W - margin * 2.0f;
    auto normal_row = [&](const std::string& chars) {
        std::vector<OskKey> row;
        int n = static_cast<int>(chars.size());
        float kw = (W - gap * (n - 1)) / n;
        for (int i = 0; i < n; ++i) {
            OskKey k;
            k.label = std::string(1, chars[static_cast<size_t>(i)]);
            k.x = margin + i * (kw + gap);
            k.w = kw;
            row.push_back(k);
        }
        rows.push_back(std::move(row));
    };
    normal_row("1234567890@");  // 11 keys, sized to fit; '@' for @mentions
    normal_row("qwertyuiop");
    // Row 2: a..l inset/centered (9 keys).
    {
        std::vector<OskKey> row;
        const std::string chars = "asdfghjkl";
        int n = 9;
        float kw = 45.0f;
        float total = kw * n + gap * (n - 1);
        float x0 = (SCREEN_W - total) * 0.5f;
        for (int i = 0; i < n; ++i) {
            OskKey k;
            k.label = std::string(1, chars[static_cast<size_t>(i)]);
            k.x = x0 + i * (kw + gap);
            k.w = kw;
            row.push_back(k);
        }
        rows.push_back(std::move(row));
    }
    // Row 3: Shift + z..m + Backspace.
    {
        std::vector<OskKey> row;
        const float special = 64.0f;
        const std::string chars = "zxcvbnm";
        int n = static_cast<int>(chars.size());
        float kw = (W - 2 * special - gap * (n + 1)) / n;
        float x = margin;
        OskKey sh;
        sh.label = "Shift";
        sh.code = -1;
        sh.x = x;
        sh.w = special;
        row.push_back(sh);
        x += special + gap;
        for (char c : chars) {
            OskKey k;
            k.label = std::string(1, c);
            k.x = x;
            k.w = kw;
            row.push_back(k);
            x += kw + gap;
        }
        OskKey del;
        del.label = "Del";
        del.code = -2;
        del.x = x;
        del.w = special;
        row.push_back(del);
        rows.push_back(std::move(row));
    }
    // Row 4: Done + space + period.
    {
        std::vector<OskKey> row;
        const float done_w = 96.0f, dot_w = 62.0f;
        OskKey done;
        done.label = "Done";
        done.code = -3;
        done.x = margin;
        done.w = done_w;
        row.push_back(done);
        OskKey sp;
        sp.label = "space";
        sp.code = -4;
        sp.x = margin + done_w + gap;
        sp.w = W - done_w - dot_w - gap * 2;
        row.push_back(sp);
        OskKey dot;
        dot.label = ".";
        dot.x = margin + done_w + gap + sp.w + gap;
        dot.w = dot_w;
        row.push_back(dot);
        rows.push_back(std::move(row));
    }
    return rows;
}

}  // namespace

// ---------------------------------------------------------------------------
// Ui::Impl
// ---------------------------------------------------------------------------
struct Ui::Impl {
    enum class Screen { SignIn, Status, Home, Friends, Guild, Chat, Profile };
    enum ChatFocus { CF_Back = 0, CF_Call, CF_Messages, CF_Plus, CF_Input, CF_Kbd, CF_Emoji, CF_Send };

    struct Flash {
        std::string text;
        int kind = 0;  // 0 info, 1 error, 2 success
        int64_t expires_at = 0;
    };

    // assets & renderer
    TextRenderer tr_;
    IconAtlas atlas_;
    EmojiStore emojis_;
    ImageCache cache_{128, 4u * 1024u * 1024u};
    // Bounded LRU cache of animated images (frame_count RGBA frames + per-frame durations).
    struct AnimEntry {
        uint16_t width = 0;
        uint16_t height = 0;
        std::vector<uint16_t> durations;
        std::vector<Image> frames;
        size_t bytes = 0;
    };
    static constexpr size_t kMaxAnimations = 16;
    static constexpr size_t kMaxAnimationBytes = 16u * 1024u * 1024u;
    std::unordered_map<uint32_t, AnimEntry> anims_;
    std::deque<uint32_t> anim_order_;  // least-recently-used at front
    size_t anim_bytes_ = 0;
    // Custom server emoji metadata learned from channel/message/reaction projections (id -> info).
    std::unordered_map<std::string, CustomEmojiInfo> custom_emoji_index_;
    Canvas canvas_;
    Image app_icon_;
    bool inited_ = false;

    // callbacks / lifecycle
    Ui::SendFn send_fn_;
    bool app_open_ = false;
    bool dirty_ = true;
    int64_t now_ms_ = 0;
    std::unordered_set<uint32_t> requested_images_;

    // connection / account
    std::string conn_state_ = "connecting";
    std::string conn_reason_;
    bool ever_online_ = false;
    AccountInfo account_;
    LoginInfo login_;
    bool token_pending_ = false;
    std::string token_;
    std::string hello_state_;

    // data
    YouInfo you_;
    std::vector<ServerRow> servers_;
    std::vector<DmRow> dms_;
    std::vector<FriendRow> friends_;
    bool home_loaded_ = false;
    bool friends_loaded_ = false;
    std::map<std::string, GuildView> guilds_;
    std::map<std::string, Conversation> convs_;
    std::map<std::string, std::string> drafts_;
    CallInfo call_;
    std::string active_voice_channel_id_;
    int unread_total_ = 0;

    // navigation / focus
    Screen screen_ = Screen::Status;
    Screen chat_origin_ = Screen::Home;
    Screen profile_origin_ = Screen::Home;
    int home_col_ = 1;  // 0 rail, 1 pane, 2 you bar
    int rail_sel_ = 0;  // 0 Messages, 1.. servers
    int home_sel_ = 0;  // 0 Friends pill, 1.. dms
    int guild_sel_ = 0;
    int rail_scroll_ = 0;
    int home_scroll_ = 0;
    int guild_scroll_ = 0;
    int friends_sel_ = 0;  // -1 back button
    int friends_scroll_ = 0;
    int profile_sel_ = 0;
    int signin_sel_ = 0;
    int status_sel_ = 0;
    std::string current_guild_id_;
    std::string current_conv_id_;
    int chat_focus_ = CF_Input;
    int last_chat_focus_ = CF_Input;
    int callbar_focus_ = -1;  // -1 none, 0 mute, 1 hang up
    int incoming_focus_ = 1;  // 0 decline, 1 answer
    bool osk_open_ = false;
    int kb_row_ = 1, kb_col_ = 0;
    bool kb_shift_ = false;
    bool picker_open_ = false;
    enum class PickerMode { Insert, React };
    PickerMode picker_mode_ = PickerMode::Insert;
    int picker_tab_ = 0;  // 0 = Unicode/Twemoji, 1 = server custom emojis
    int picker_sel_ = 0;
    int picker_scroll_row_ = 0;
    std::string react_msg_id_;  // target message id while picker_mode_ == React
    // Message selection + action sheet / forward picker inside Chat.
    int chat_msg_sel_ = -1;  // index into current conversation's messages, -1 none
    bool msg_actions_open_ = false;
    int msg_action_sel_ = 0;  // 0 React, 1 Reply, 2 Forward
    struct ForwardTarget {
        std::string id, name, subtitle, guild_id;
        bool is_channel = false;
        uint32_t icon = 0;
        int color = 0;
    };
    bool forward_open_ = false;
    int forward_sel_ = 0;
    int forward_scroll_ = 0;
    std::string forward_msg_id_;
    std::vector<ForwardTarget> forward_targets_;
    std::deque<Flash> flashes_;

    // -----------------------------------------------------------------------
    // Metrics helpers
    // -----------------------------------------------------------------------
    bool banner_visible() const {
        if (screen_ == Screen::SignIn || screen_ == Screen::Status) return false;
        return ever_online_ && conn_state_ != "online";
    }
    bool incoming_visible() const {
        if (screen_ == Screen::SignIn || screen_ == Screen::Status) return false;
        return call_.ringing_in();
    }
    bool callbar_visible() const { return call_.active() && !call_.ringing_in(); }
    int inset_height() const {
        int h = 0;
        if (callbar_visible()) h += CALLBAR_H;
        if (incoming_visible()) h += INCOMING_H;
        if (banner_visible()) h += BANNER_H;
        return h;
    }
    int home_list_top() const { return inset_height() + HOME_LIST_TOP_OFF; }
    int home_list_bottom() const { return YOU_Y - 8; }
    int guild_list_top() const { return inset_height() + GUILD_LIST_TOP_OFF; }
    int guild_list_bottom() const { return YOU_Y - 8; }
    int rail_top() const { return inset_height() + 22; }
    int rail_visible_count() const {
        int avail = (YOU_Y - 12) - rail_top();
        if (avail < 56) return 1;
        return std::max(1, static_cast<int>((avail + (RAIL_PITCH - RAIL_ITEM)) / RAIL_PITCH));
    }
    int chat_overlay_h() const { return osk_open_ ? OSK_H : (picker_open_ ? PICKER_H : 0); }
    int chat_overlay_top() const { return SCREEN_H - chat_overlay_h(); }
    int chat_composer_y() const {
        int bottom_area = chat_overlay_h() > 0 ? chat_overlay_h() : FOOTER_H;
        int gap_below = chat_overlay_h() > 0 ? 8 : 6;
        return SCREEN_H - bottom_area - COMPOSER_H - gap_below;
    }
    int chat_topbar_y() const { return inset_height(); }
    int chat_msgs_top() const { return inset_height() + TOPBAR_H; }
    int chat_typing_h() const {
        const Conversation* c = find_conv(current_conv_id_);
        return (c && !c->typing.empty() && !c->messages.empty()) ? 26 : 0;
    }
    int chat_reply_h() const {
        const Conversation* c = find_conv(current_conv_id_);
        return (screen_ == Screen::Chat && c && !c->reply_id.empty()) ? 38 : 0;
    }
    int chat_msgs_bottom() const {
        return chat_composer_y() - 8 - chat_typing_h() - chat_reply_h();
    }
    int forward_visible_rows() const { return 12; }
    int friends_list_top() const { return inset_height() + 108; }
    int friends_list_bottom() const { return SCREEN_H - FOOTER_H - 4; }
    int picker_visible_rows() const { return 6; }

    // -----------------------------------------------------------------------
    // Data accessors
    // -----------------------------------------------------------------------
    Conversation* find_conv(const std::string& id) {
        auto it = convs_.find(id);
        return it == convs_.end() ? nullptr : &it->second;
    }
    const Conversation* find_conv(const std::string& id) const {
        auto it = convs_.find(id);
        return it == convs_.end() ? nullptr : &it->second;
    }
    Conversation* current_conv() { return find_conv(current_conv_id_); }
    const Conversation* current_conv() const { return find_conv(current_conv_id_); }
    GuildView* current_guild() {
        auto it = guilds_.find(current_guild_id_);
        return it == guilds_.end() ? nullptr : &it->second;
    }
    const GuildView* current_guild() const {
        auto it = guilds_.find(current_guild_id_);
        return it == guilds_.end() ? nullptr : &it->second;
    }
    std::vector<int> guild_focusable() const {
        std::vector<int> out;
        const GuildView* g = current_guild();
        if (!g) return out;
        for (size_t i = 0; i < g->channels.size(); ++i) {
            const auto& ch = g->channels[i];
            if (ch.type == "text" || ch.type == "voice") out.push_back(static_cast<int>(i));
        }
        return out;
    }
    bool signin_cancel_visible() const {
        return login_.state == "waiting" || login_.state == "opened" || login_.state == "needs_captcha";
    }
    int signin_item_count() const { return signin_cancel_visible() ? 4 : 3; }
    bool friend_rows_empty() const { return friends_.empty(); }
    int friends_focus_count() const { return static_cast<int>(friends_.size()) + 1; }  // 0 back, 1.. rows

    // -----------------------------------------------------------------------
    // Command emission
    // -----------------------------------------------------------------------
    void emit(const std::string& json) {
        if (send_fn_) send_fn_(json);
    }
    static std::string jstr(const std::string& s) { return "\"" + json_escape(s) + "\""; }
    void emit_open(const std::string& view, const std::string& id = std::string()) {
        if (id.empty()) {
            emit("{\"t\":\"open\",\"view\":" + jstr(view) + "}");
        } else {
            emit("{\"t\":\"open\",\"view\":" + jstr(view) + ",\"id\":" + jstr(id) + "}");
        }
    }
    void emit_refresh() { emit("{\"t\":\"refresh\"}"); }
    void emit_mark_read(const std::string& channel) {
        if (!channel.empty()) emit("{\"t\":\"mark_read\",\"channel\":" + jstr(channel) + "}");
    }
    void emit_history(const std::string& channel, const std::string& before) {
        emit("{\"t\":\"history\",\"channel\":" + jstr(channel) + ",\"before\":" + jstr(before) + "}");
    }
    void emit_send(const std::string& channel, const std::string& text) {
        emit("{\"t\":\"send\",\"channel\":" + jstr(channel) + ",\"text\":" + jstr(text) + "}");
    }
    void emit_send_reply(const std::string& channel, const std::string& text,
                         const std::string& reply_to) {
        emit("{\"t\":\"send\",\"channel\":" + jstr(channel) + ",\"text\":" + jstr(text) +
             ",\"reply_to\":" + jstr(reply_to) + "}");
    }
    void emit_react(const std::string& channel, const std::string& message,
                    const std::string& emoji_id, const std::string& emoji_name, bool add) {
        std::string emoji = "{\"name\":" + jstr(emoji_name);
        if (!emoji_id.empty()) emoji = "{\"id\":" + jstr(emoji_id) + ",\"name\":" + jstr(emoji_name);
        emoji += "}";
        emit("{\"t\":\"react\",\"channel\":" + jstr(channel) + ",\"message\":" + jstr(message) +
             ",\"emoji\":" + emoji + ",\"add\":" + (add ? "true" : "false") + "}");
    }
    void emit_forward(const std::string& channel, const std::string& message,
                      const std::string& target) {
        emit("{\"t\":\"forward\",\"channel\":" + jstr(channel) + ",\"message\":" + jstr(message) +
             ",\"targets\":[" + jstr(target) + "]}");
    }
    void emit_cmd(const char* t) { emit(std::string("{\"t\":\"") + t + "\"}"); }
    void emit_call_start(const std::string& channel) {
        emit("{\"t\":\"call_start\",\"channel\":" + jstr(channel) + "}");
    }
    void emit_voice_join(const std::string& guild, const std::string& channel) {
        emit("{\"t\":\"voice_join\",\"guild\":" + jstr(guild) + ",\"channel\":" + jstr(channel) + "}");
    }
    void emit_mute(bool muted) {
        emit(std::string("{\"t\":\"mute\",\"muted\":") + (muted ? "true" : "false") + "}");
    }
    void emit_token_set(const std::string& token) {
        emit("{\"t\":\"token_set\",\"token\":" + jstr(token) + "}");
    }
    void emit_image_need(uint32_t id) {
        emit("{\"t\":\"image_need\",\"id\":" + std::to_string(id) + "}");
    }
    void emit_attach_open(const std::string& channel) {
        emit("{\"t\":\"attach_open\",\"channel\":" + jstr(channel) + "}");
    }

    // -----------------------------------------------------------------------
    // UI action helpers
    // -----------------------------------------------------------------------
    static bool is_custom_emoji_match(const ReactionInfo& r, const std::string& emoji_id,
                                      const std::string& emoji_name) {
        if (!emoji_id.empty()) return r.emoji_id == emoji_id;
        return r.emoji_id.empty() && r.emoji_name == emoji_name;
    }

    static bool message_has_my_reaction(const Message& m, const std::string& emoji_id,
                                        const std::string& emoji_name) {
        for (const auto& r : m.reactions) {
            if (r.me && is_custom_emoji_match(r, emoji_id, emoji_name)) return true;
        }
        return false;
    }

    static std::string custom_markup(const std::string& id, const std::string& name, bool animated) {
        return std::string(animated ? "<a:" : "<:") + name + ":" + id + ">";
    }

    // Plain one-line snippet for reply banners and local reply previews (custom emoji tags become
    // readable :name:, newlines/spaces collapsed, bounded codepoints).
    static std::string plain_snippet(const std::string& text, size_t max_cp = 70) {
        std::string out;
        size_t i = 0;
        while (i < text.size()) {
            size_t tag_end = 0, j = 0;
            std::string id, name;
            bool anim = false;
            if (parse_custom_tag_at(text, i, text.size(), tag_end, id, name, anim)) {
                out += ":" + name + ":";
                i = tag_end;
                continue;
            }
            char c = text[i];
            if (c == '\n' || c == '\r' || c == '\t') {
                if (!out.empty() && out.back() != ' ') out.push_back(' ');
                ++i;
                continue;
            }
            out.push_back(c);
            ++i;
            (void)j;
        }
        while (!out.empty() && out.front() == ' ') out.erase(out.begin());
        while (!out.empty() && out.back() == ' ') out.pop_back();
        std::vector<uint32_t> cps = decode_utf8(out);
        if (cps.size() > max_cp) {
            cps.resize(max_cp);
            out.clear();
            for (uint32_t cp : cps) out += encode_utf8(cp);
            out += "…";
        }
        return out;
    }

    Message* selected_message() {
        Conversation* c = current_conv();
        if (!c || chat_msg_sel_ < 0 || chat_msg_sel_ >= static_cast<int>(c->messages.size())) return nullptr;
        return &c->messages[static_cast<size_t>(chat_msg_sel_)];
    }
    const Message* selected_message_const() const {
        const Conversation* c = current_conv();
        if (!c || chat_msg_sel_ < 0 || chat_msg_sel_ >= static_cast<int>(c->messages.size())) return nullptr;
        return &c->messages[static_cast<size_t>(chat_msg_sel_)];
    }
    Message* find_message_by_id(Conversation* c, const std::string& id) {
        if (!c || id.empty()) return nullptr;
        for (auto& m : c->messages)
            if (m.id == id) return &m;
        return nullptr;
    }

    void clamp_chat_selection() {
        Conversation* c = current_conv();
        if (!c || c->messages.empty()) {
            chat_msg_sel_ = -1;
            return;
        }
        if (chat_msg_sel_ < 0) return;
        if (chat_msg_sel_ >= static_cast<int>(c->messages.size()))
            chat_msg_sel_ = static_cast<int>(c->messages.size()) - 1;
    }

    void open_picker_insert() {
        if (emojis_.count() == 0) {
            flash("No emoji available.", 0);
            return;
        }
        picker_open_ = true;
        picker_mode_ = PickerMode::Insert;
        picker_tab_ = 0;
        react_msg_id_.clear();
        picker_sel_ = std::max(0, std::min(picker_sel_, static_cast<int>(emojis_.count()) - 1));
    }

    void open_reaction_picker() {
        Message* m = selected_message();
        if (!m) return;
        if (emojis_.count() == 0) {
            flash("No emoji available.", 0);
            return;
        }
        msg_actions_open_ = false;
        picker_open_ = true;
        picker_mode_ = PickerMode::React;
        picker_tab_ = 0;
        react_msg_id_ = m->id;
        picker_sel_ = 0;
        picker_scroll_row_ = 0;
    }

    void start_reply_to_selected() {
        Conversation* c = current_conv();
        Message* m = selected_message();
        if (!c || !m) return;
        c->reply_id = m->id;
        c->reply_author = m->author.empty() ? "Unknown" : m->author;
        c->reply_preview = plain_snippet(m->text);
        msg_actions_open_ = false;
        chat_msg_sel_ = -1;
        chat_focus_ = CF_Input;
        last_chat_focus_ = CF_Input;
        scroll_chat_to_bottom();
        flash("Replying to " + c->reply_author, 0, 1800);
    }

    void cancel_reply() {
        Conversation* c = current_conv();
        if (!c) return;
        c->reply_id.clear();
        c->reply_author.clear();
        c->reply_preview.clear();
        dirty_ = true;
    }

    void open_forward_picker() {
        Message* m = selected_message();
        if (!m) return;
        forward_targets_.clear();
        for (const auto& dm : dms_) {
            ForwardTarget t;
            t.id = dm.id;
            t.name = dm.name;
            t.subtitle = dm.is_group ? "Group DM" : "Direct message";
            t.is_channel = false;
            t.icon = dm.icon;
            t.color = dm.color;
            if (!t.id.empty()) forward_targets_.push_back(std::move(t));
        }
        if (const GuildView* g = current_guild()) {
            for (const auto& ch : g->channels) {
                if (ch.type != "text") continue;
                ForwardTarget t;
                t.id = ch.id;
                t.name = "#" + ch.name;
                t.subtitle = g->name;
                t.is_channel = true;
                t.guild_id = g->id;
                if (!t.id.empty()) forward_targets_.push_back(std::move(t));
            }
        }
        if (forward_targets_.empty()) {
            flash("No destinations to forward to.", 1, 2200);
            return;
        }
        forward_msg_id_ = m->id;
        forward_sel_ = 0;
        forward_scroll_ = 0;
        forward_open_ = true;
        msg_actions_open_ = false;
    }

    void confirm_forward() {
        Conversation* c = current_conv();
        if (!c || forward_msg_id_.empty() || forward_sel_ < 0 ||
            forward_sel_ >= static_cast<int>(forward_targets_.size())) {
            forward_open_ = false;
            return;
        }
        const ForwardTarget& target = forward_targets_[static_cast<size_t>(forward_sel_)];
        emit_forward(c->id, forward_msg_id_, target.id);
        forward_open_ = false;
        forward_msg_id_.clear();
        flash("Forwarded", 2, 1800);
    }

    void ensure_forward_visible() {
        int n = static_cast<int>(forward_targets_.size());
        int vis = forward_visible_rows();
        if (forward_sel_ < 0) forward_sel_ = 0;
        if (forward_sel_ >= n) forward_sel_ = std::max(0, n - 1);
        if (forward_sel_ < forward_scroll_) forward_scroll_ = forward_sel_;
        if (forward_sel_ >= forward_scroll_ + vis) forward_scroll_ = forward_sel_ - vis + 1;
        forward_scroll_ = std::max(0, std::min(forward_scroll_, std::max(0, n - vis)));
    }

    void flash(const std::string& text, int kind = 0, int64_t dur = 3000) {
        if (text.empty()) return;
        Flash f;
        f.text = text;
        f.kind = kind;
        if (dur < 800) dur = 800;
        if (dur > 10000) dur = 10000;
        f.expires_at = now_ms_ + dur;
        if (flashes_.size() >= 4) flashes_.pop_front();
        flashes_.push_back(std::move(f));
        dirty_ = true;
    }

    void reset_for_signout() {
        home_loaded_ = false;
        friends_loaded_ = false;
        you_ = YouInfo{};
        account_.valid = false;
        servers_.clear();
        dms_.clear();
        friends_.clear();
        guilds_.clear();
        convs_.clear();
        drafts_.clear();
        current_guild_id_.clear();
        current_conv_id_.clear();
        home_sel_ = 0;
        rail_sel_ = 0;
        guild_sel_ = 0;
        rail_scroll_ = 0;
        home_scroll_ = 0;
        guild_scroll_ = 0;
        friends_sel_ = 0;
        friends_scroll_ = 0;
        profile_sel_ = 0;
        signin_sel_ = 0;
        call_ = CallInfo{};
        callbar_focus_ = -1;
        active_voice_channel_id_.clear();
        incoming_focus_ = 1;
        ever_online_ = false;
        unread_total_ = 0;
        osk_open_ = false;
        picker_open_ = false;
        picker_mode_ = PickerMode::Insert;
        picker_tab_ = 0;
        react_msg_id_.clear();
        chat_msg_sel_ = -1;
        msg_actions_open_ = false;
        forward_open_ = false;
        forward_targets_.clear();
        forward_msg_id_.clear();
        custom_emoji_index_.clear();
        token_.clear();
        token_pending_ = false;
        login_ = LoginInfo{};
        flashes_.clear();
        chat_focus_ = CF_Input;
        last_chat_focus_ = CF_Input;
    }

    void apply_call_obj(const JsonValue& ev) {
        CallInfo c;
        c.state = ev.str("state", "idle");
        c.kind = ev.str("kind", "none");
        c.id = ev.str("id");
        c.title = ev.str("title");
        c.subtitle = ev.str("subtitle");
        c.guild = ev.str("guild");
        c.channel = ev.str("channel");
        c.avatar = static_cast<uint32_t>(std::max<long long>(0, ev.integer("avatar", 0)));
        c.started_at = ev.integer("started_at", 0);
        c.muted = ev.flag("muted", false);
        c.privacy_code = ev.str("privacy_code");
        if (const JsonValue* p = ev.get("participants"); p && p->is_array()) {
            for (const auto& n : p->array)
                if (n.is_string()) c.participants.push_back(n.string);
        }
        bool was_ringing = call_.ringing_in();
        call_ = c;
        if (!call_.active()) {
            active_voice_channel_id_.clear();
            callbar_focus_ = -1;
        } else if (call_.kind != "guild") {
            active_voice_channel_id_.clear();
        }
        if (call_.ringing_in() && !was_ringing) incoming_focus_ = 1;
        if (!call_.ringing_in()) incoming_focus_ = 1;
        if (callbar_focus_ >= 0 && !callbar_visible()) callbar_focus_ = -1;
    }

    // Tells the helper which non-conversation view is showing for the given origin screen.
    void emit_view_open_for_origin(Screen origin) {
        if (origin == Screen::Guild && current_guild() && !current_guild_id_.empty()) {
            emit_open("guild", current_guild_id_);
        } else {
            emit_open("dms");
        }
    }

    // Re-sends the open command matching whatever screen the phone is currently showing, so the
    // helper's view subscription (and conversation-open suppression) follows the UI.
    void emit_open_for_current_screen() {
        switch (screen_) {
            case Screen::Chat:
                if (!current_conv_id_.empty()) {
                    emit_open("channel", current_conv_id_);
                    emit_mark_read(current_conv_id_);
                } else {
                    emit_open("dms");
                }
                break;
            case Screen::Home:
                emit_open("dms");
                break;
            case Screen::Friends:
                emit_open("friends");
                break;
            case Screen::Guild:
                if (!current_guild_id_.empty()) emit_open("guild", current_guild_id_);
                else emit_open("dms");
                break;
            case Screen::Profile:
                emit_view_open_for_origin(profile_origin_);
                break;
            case Screen::SignIn:
            case Screen::Status:
                break;
        }
    }

    void clear_chat_overlays() {
        osk_open_ = false;
        picker_open_ = false;
        picker_mode_ = PickerMode::Insert;
        picker_tab_ = 0;
        react_msg_id_.clear();
        chat_msg_sel_ = -1;
        msg_actions_open_ = false;
        forward_open_ = false;
        forward_msg_id_.clear();
    }

    void leave_chat() {
        if (Conversation* c = current_conv()) {
            if (!c->reply_id.empty()) {
                c->reply_id.clear();
                c->reply_author.clear();
                c->reply_preview.clear();
            }
        }
        clear_chat_overlays();
        chat_focus_ = CF_Input;
        if (chat_origin_ == Screen::Guild && current_guild()) {
            screen_ = Screen::Guild;
            home_col_ = 1;
            ensure_guild_visible();
            emit_view_open_for_origin(Screen::Guild);
        } else {
            screen_ = Screen::Home;
            home_col_ = 1;
            ensure_home_visible();
            emit_view_open_for_origin(Screen::Home);
        }
        dirty_ = true;
    }

    void go_home_pane() {
        screen_ = Screen::Home;
        home_col_ = 1;
        rail_sel_ = 0;
        osk_open_ = false;
        picker_open_ = false;
        emit_open("dms");
        ensure_home_visible();
        dirty_ = true;
    }

    void select_server(size_t server_idx) {
        if (server_idx >= servers_.size()) return;
        const std::string id = servers_[server_idx].id;
        bool changed = current_guild_id_ != id || screen_ != Screen::Guild;
        current_guild_id_ = id;
        screen_ = Screen::Guild;
        home_col_ = 1;
        rail_sel_ = static_cast<int>(server_idx) + 1;
        if (changed) {
            guild_sel_ = 0;
            guild_scroll_ = 0;
        }
        emit_open("guild", id);
        ensure_guild_visible();
        dirty_ = true;
    }

    void activate_rail() {
        if (rail_sel_ == 0) {
            go_home_pane();
        } else {
            select_server(static_cast<size_t>(rail_sel_ - 1));
        }
    }

    void ensure_rail_visible() {
        int total = static_cast<int>(servers_.size()) + 1;
        int vis = rail_visible_count();
        if (rail_sel_ < 0) rail_sel_ = 0;
        if (rail_sel_ >= total) rail_sel_ = total - 1;
        if (rail_sel_ < rail_scroll_) rail_scroll_ = rail_sel_;
        if (rail_sel_ >= rail_scroll_ + vis) rail_scroll_ = rail_sel_ - vis + 1;
        int max_scroll = std::max(0, total - vis);
        rail_scroll_ = std::max(0, std::min(rail_scroll_, max_scroll));
    }

    void ensure_home_visible() {
        int n = static_cast<int>(dms_.size());
        if (home_sel_ < 0) home_sel_ = 0;
        if (home_sel_ > n) home_sel_ = n;
        int view_h = home_list_bottom() - home_list_top();
        if (view_h < DM_ROW_H) view_h = DM_ROW_H;
        int max_scroll = std::max(0, n * DM_ROW_H - view_h);
        if (home_sel_ >= 1) {
            int top = (home_sel_ - 1) * DM_ROW_H;
            if (top < home_scroll_) home_scroll_ = top;
            if (top + DM_ROW_H > home_scroll_ + view_h) home_scroll_ = top + DM_ROW_H - view_h;
        }
        home_scroll_ = std::max(0, std::min(home_scroll_, max_scroll));
    }

    // Channel list geometry: computed heights for every channel row in the current guild.
    struct ChanRowBox {
        int channel_index = -1;  // -2 category, -3 member, else channel idx
        float y = 0.0f;
        float h = 0.0f;
        int member_index = -1;
    };
    std::vector<ChanRowBox> guild_row_boxes(const GuildView* g, float& total_h) const {
        std::vector<ChanRowBox> boxes;
        float y = 0.0f;
        if (!g) {
            total_h = 0.0f;
            return boxes;
        }
        for (size_t i = 0; i < g->channels.size(); ++i) {
            const ChannelRow& ch = g->channels[i];
            if (ch.type == "category") {
                boxes.push_back(ChanRowBox{static_cast<int>(i), y, 30.0f, -1});
                y += 30.0f;
                continue;
            }
            boxes.push_back(ChanRowBox{static_cast<int>(i), y, 42.0f, -1});
            y += 42.0f;
            if (ch.type == "voice") {
                for (size_t m = 0; m < ch.members.size(); ++m) {
                    boxes.push_back(ChanRowBox{static_cast<int>(i), y, 32.0f, static_cast<int>(m)});
                    y += 32.0f;
                }
            }
        }
        total_h = y;
        return boxes;
    }

    void ensure_guild_visible() {
        int n = static_cast<int>(guild_focusable().size());
        if (guild_sel_ < 0) guild_sel_ = 0;
        if (guild_sel_ >= n) guild_sel_ = std::max(0, n - 1);
        float total_h = 0.0f;
        const GuildView* g = current_guild();
        auto boxes = guild_row_boxes(g, total_h);
        int view_h = guild_list_bottom() - guild_list_top();
        if (view_h < 42) view_h = 42;
        int max_scroll = std::max(0, static_cast<int>(std::ceil(total_h)) - view_h);
        auto focusable = guild_focusable();
        if (n > 0 && guild_sel_ < n) {
            int ch_idx = focusable[static_cast<size_t>(guild_sel_)];
            float top = 0.0f, bottom = 0.0f;
            bool found = false;
            for (const auto& b : boxes) {
                if (b.channel_index == ch_idx && b.member_index == -1) {
                    top = b.y;
                    bottom = b.y + b.h;
                    found = true;
                    break;
                }
            }
            if (found) {
                if (top < guild_scroll_) guild_scroll_ = static_cast<int>(top);
                if (bottom > guild_scroll_ + view_h) guild_scroll_ = static_cast<int>(std::ceil(bottom)) - view_h;
            }
        }
        guild_scroll_ = std::max(0, std::min(guild_scroll_, max_scroll));
    }

    void ensure_friends_visible() {
        int n = static_cast<int>(friends_.size());
        if (friends_sel_ < -1) friends_sel_ = -1;
        if (friends_sel_ >= n) friends_sel_ = std::max(-1, n - 1);
        int view_h = friends_list_bottom() - friends_list_top();
        if (view_h < FRIEND_ROW_H) view_h = FRIEND_ROW_H;
        int max_scroll = std::max(0, n * FRIEND_ROW_H - view_h);
        if (friends_sel_ >= 0) {
            int top = friends_sel_ * FRIEND_ROW_H;
            if (top < friends_scroll_) friends_scroll_ = top;
            if (top + FRIEND_ROW_H > friends_scroll_ + view_h)
                friends_scroll_ = top + FRIEND_ROW_H - view_h;
        }
        friends_scroll_ = std::max(0, std::min(friends_scroll_, max_scroll));
    }

    void resync_view() { emit_open_for_current_screen(); }

    void open_conversation(const std::string& id, const std::string& kind, const std::string& title,
                           const std::string& subtitle, uint32_t icon, int color, bool can_call,
                           Screen origin) {
        if (id.empty()) return;
        chat_origin_ = origin;
        current_conv_id_ = id;
        auto it = convs_.find(id);
        if (it == convs_.end()) {
            // Keep the per-session conversation cache bounded (32 open conversations).
            while (convs_.size() >= 32) {
                bool erased = false;
                for (auto eit = convs_.begin(); eit != convs_.end(); ++eit) {
                    if (eit->first != current_conv_id_ && eit->first != id) {
                        convs_.erase(eit);
                        erased = true;
                        break;
                    }
                }
                if (!erased) break;
            }
            Conversation c;
            c.id = id;
            c.kind = kind;
            c.title = title;
            c.subtitle = subtitle;
            c.icon = icon;
            c.color = color;
            c.can_call = can_call;
            c.loaded = false;
            convs_[id] = std::move(c);
        } else {
            it->second.kind = kind;
            if (!title.empty()) it->second.title = title;
            if (!subtitle.empty()) it->second.subtitle = subtitle;
            it->second.can_call = can_call;
            it->second.loaded = false;
            it->second.scroll_bottom = 0.0;
            it->second.history_pending = false;
            it->second.typing.clear();
        }
        screen_ = Screen::Chat;
        chat_focus_ = CF_Input;
        last_chat_focus_ = CF_Input;
        clear_chat_overlays();
        if (Conversation* cc = current_conv()) {
            cc->reply_id.clear();
            cc->reply_author.clear();
            cc->reply_preview.clear();
        }
        callbar_focus_ = -1;
        emit_open("channel", id);
        emit_mark_read(id);
        dirty_ = true;
    }

    // External navigation (e.g. pressing Up on a game notification): jump straight to a chat
    // by channel id without needing a DM row/guild snapshot first. The helper is asked for the
    // channel (open + mark_read) and its channel snapshot populates the screen.
    void open_conversation_external(const std::string& id) {
        if (id.empty()) return;
        if (screen_ == Screen::Guild && current_guild()) {
            chat_origin_ = Screen::Guild;
        } else if (screen_ == Screen::Profile && profile_origin_ == Screen::Guild && current_guild()) {
            chat_origin_ = Screen::Guild;
        } else if (screen_ != Screen::Chat) {
            chat_origin_ = Screen::Home;
        } else if (chat_origin_ == Screen::Guild && !current_guild()) {
            chat_origin_ = Screen::Home;
        }
        current_conv_id_ = id;
        auto it = convs_.find(id);
        if (it == convs_.end()) {
            while (convs_.size() >= 32) {
                bool erased = false;
                for (auto eit = convs_.begin(); eit != convs_.end(); ++eit) {
                    if (eit->first != current_conv_id_ && eit->first != id) {
                        convs_.erase(eit);
                        erased = true;
                        break;
                    }
                }
                if (!erased) break;
            }
            Conversation c;
            c.id = id;
            c.loaded = false;
            c.scroll_bottom = 0.0;
            convs_[id] = std::move(c);
        } else {
            // Keep cached messages/title visible until the fresh channel snapshot replaces them.
            it->second.scroll_bottom = 0.0;
            it->second.history_pending = false;
            it->second.typing.clear();
        }
        drafts_.erase(id);  // opening from a notification/outside starts with an empty draft
        screen_ = Screen::Chat;
        chat_focus_ = CF_Input;
        last_chat_focus_ = CF_Input;
        clear_chat_overlays();
        callbar_focus_ = -1;
        dirty_ = true;
        if (conn_state_ == "online") {
            emit_open("channel", id);
            emit_mark_read(id);
        }
    }

    void join_voice_channel(const ChannelRow& ch) {
        const GuildView* g = current_guild();
        if (!g) return;
        bool connected_here = false;
        if (call_.active() && call_.kind == "guild" && call_.state == "connected") {
            if (!active_voice_channel_id_.empty() && active_voice_channel_id_ == ch.id) connected_here = true;
            if (call_.title == "#" + ch.name || call_.title == ch.name) {
                if (call_.subtitle.empty() || call_.subtitle == g->name) connected_here = true;
            }
        }
        if (connected_here) {
            flash("Already connected — use the call bar to hang up.", 0);
            return;
        }
        active_voice_channel_id_ = ch.id;
        emit_voice_join(g->id, ch.id);
        flash("Joining voice…", 0);
        dirty_ = true;
    }

    void activate_channel(int ch_idx) {
        const GuildView* g = current_guild();
        if (!g || ch_idx < 0 || ch_idx >= static_cast<int>(g->channels.size())) return;
        const ChannelRow& ch = g->channels[static_cast<size_t>(ch_idx)];
        if (ch.type == "text") {
            open_conversation(ch.id, "text", "#" + ch.name, g->name, 0, 0, false, Screen::Guild);
        } else if (ch.type == "voice") {
            join_voice_channel(ch);
        }
    }

    void open_friends() {
        screen_ = Screen::Friends;
        friends_sel_ = friends_.empty() ? -1 : 0;
        friends_scroll_ = 0;
        osk_open_ = false;
        picker_open_ = false;
        emit_open("friends");
        ensure_friends_visible();
        dirty_ = true;
    }

    void open_profile() {
        profile_origin_ = screen_;
        profile_sel_ = 0;
        screen_ = Screen::Profile;
        osk_open_ = false;
        picker_open_ = false;
        dirty_ = true;
    }

    void leave_profile() {
        screen_ = (profile_origin_ == Screen::Guild && current_guild()) ? Screen::Guild : Screen::Home;
        home_col_ = 2;
        dirty_ = true;
    }

    // ---- chat helpers ----
    struct MsgBox {
        float y = 0.0f;
        float h = 0.0f;
        bool group_start = false;
    };

    void ensure_layout(Message& m) {
        if (!m.layout || !m.layout->valid) {
            build_message_layout(m, tr_, emojis_, CHAT_TEXT_W);
        }
    }

    void build_chat_geom(Conversation& c, std::vector<MsgBox>& boxes, float& total, float* divider_y) {
        boxes.clear();
        boxes.resize(c.messages.size());
        float y = 0.0f;
        int n = static_cast<int>(c.messages.size());
        int div = c.unread_divider;
        if (div >= 0 && div >= n) div = -1;
        for (int i = 0; i < n; ++i) {
            Message& m = c.messages[static_cast<size_t>(i)];
            ensure_layout(m);
            bool has_div = (div >= 0 && i == div);
            if (has_div) {
                if (divider_y) *divider_y = y;
                y += 26.0f;
            }
            bool start = (i == 0) || has_div ||
                         group_break(c.messages[static_cast<size_t>(i - 1)], m);
            MsgBox box;
            box.group_start = start;
            if (m.layout->system) {
                y += (i == 0) ? 8.0f : 12.0f;
                box.y = y;
                box.h = m.layout->sys_h;
                y += box.h;
            } else {
                y += (i == 0) ? 6.0f : (start ? 16.0f : 3.0f);
                box.y = y;
                box.h = m.layout->reply_h + (start ? 26.0f : 0.0f) +
                        m.layout->forwarded_h + m.layout->body_h + m.layout->reactions_h;
                y += box.h;
            }
            boxes[static_cast<size_t>(i)] = box;
        }
        total = y;
    }

    float chat_max_scroll(Conversation& c) {
        std::vector<MsgBox> boxes;
        float total = 0.0f;
        build_chat_geom(c, boxes, total, nullptr);
        float view_h = static_cast<float>(chat_msgs_bottom() - chat_msgs_top());
        if (view_h < 40.0f) view_h = 40.0f;
        return std::max(0.0f, total - view_h);
    }

    void scroll_chat_to_bottom() {
        Conversation* c = current_conv();
        if (c) c->scroll_bottom = 0.0;
    }

    // AC31: scrolls the message list just enough to keep the highlighted message visible.
    void ensure_message_visible(int idx) {
        Conversation* c = current_conv();
        if (!c || idx < 0 || idx >= static_cast<int>(c->messages.size())) return;
        std::vector<MsgBox> boxes;
        float total = 0.0f;
        build_chat_geom(*c, boxes, total, nullptr);
        int msgs_top = chat_msgs_top(), msgs_bot = chat_msgs_bottom();
        float view_h = std::max(40.0f, static_cast<float>(msgs_bot - msgs_top));
        float max_scroll = std::max(0.0f, total - view_h);
        const MsgBox& b = boxes[static_cast<size_t>(idx)];
        const float y_top = static_cast<float>(msgs_bot) - total + b.y;  // at scroll_bottom 0
        const float y_bot = y_top + b.h;
        double sb = c->scroll_bottom;
        const float top_with_scroll = y_top + static_cast<float>(sb);
        const float bottom_with_scroll = y_bot + static_cast<float>(sb);
        if (top_with_scroll < static_cast<float>(msgs_top) + 8.0f) {
            sb += (static_cast<float>(msgs_top) + 8.0f) - top_with_scroll;
        } else if (bottom_with_scroll > static_cast<float>(msgs_bot) - 8.0f) {
            sb -= bottom_with_scroll - (static_cast<float>(msgs_bot) - 8.0f);
        }
        sb = std::max(0.0, std::min<double>(static_cast<double>(max_scroll), sb));
        c->scroll_bottom = sb;
    }

    void request_history() {
        Conversation* c = current_conv();
        if (!c || c->history_pending || !c->has_more) return;
        std::string oldest;
        for (const auto& m : c->messages) {
            if (!m.id.empty()) {
                oldest = m.id;
                break;
            }
        }
        if (oldest.empty()) return;
        c->history_pending = true;
        emit_history(c->id, oldest);
        dirty_ = true;
    }

    std::string& active_field() {
        if (screen_ == Screen::SignIn) return token_;
        return drafts_[current_conv_id_];
    }

    void send_draft() {
        if (screen_ != Screen::Chat) return;
        Conversation* c = current_conv();
        if (!c) return;
        std::string& d = drafts_[c->id];
        std::string text = trim_copy(d);
        if (text.empty()) return;
        text = truncate_codepoints(text, 2000);
        if (!c->reply_id.empty()) {
            emit_send_reply(c->id, text, c->reply_id);
            c->reply_id.clear();
            c->reply_author.clear();
            c->reply_preview.clear();
        } else {
            emit_send(c->id, text);
        }
        d.clear();
        c->scroll_bottom = 0.0;
        flush_focus_for_send();
        dirty_ = true;
    }

    void flush_focus_for_send() {
        // Composer stays focused so the user can keep typing.
        if (chat_focus_ == CF_Back || chat_focus_ == CF_Call || chat_focus_ == CF_Messages) {
            chat_focus_ = CF_Input;
            last_chat_focus_ = CF_Input;
        }
    }

    void start_call_for_current() {
        Conversation* c = current_conv();
        if (!c) return;
        if (!(c->can_call && (c->kind == "dm" || c->kind == "group"))) {
            flash("Calls aren't available in this conversation.", 0);
            return;
        }
        if (call_.active() && (call_.kind == "dm" || call_.kind == "group") && call_.id == c->id) {
            flash("Already in a call with " + c->title + ".", 0);
            return;
        }
        emit_call_start(c->id);
        flash("Starting call…", 0);
        dirty_ = true;
    }

    void answer_incoming() {
        emit_cmd("call_answer");
        flash("Answering call…", 2);
        incoming_focus_ = 1;
        dirty_ = true;
    }
    void decline_incoming() {
        emit_cmd("call_decline");
        flash("Call declined.", 0);
        incoming_focus_ = 1;
        dirty_ = true;
    }

    void toggle_mute() {
        bool next = !call_.muted;
        call_.muted = next;
        emit_mute(next);
        flash(next ? "Microphone muted" : "Microphone unmuted", 0, 1800);
        dirty_ = true;
    }
    void hangup_call() {
        emit_cmd("call_hangup");
        flash("Ending call…", 0);
        callbar_focus_ = -1;
        dirty_ = true;
    }

    void submit_token() {
        std::string t = trim_copy(token_);
        // Strip internal whitespace (pasted tokens occasionally wrap).
        std::string clean;
        for (char ch : t) {
            if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') continue;
            clean.push_back(ch);
        }
        if (clean.empty()) {
            flash("Enter a token first.", 1);
            return;
        }
        token_ = clean;
        emit_token_set(clean);
        login_.state = "waiting";
        login_.message = "Signing in with token…";
        token_pending_ = true;
        osk_open_ = false;
        flash("Signing in with token…", 0, 2200);
        dirty_ = true;
    }

    // ---- on-screen keyboard actions ----
    std::vector<std::vector<OskKey>> osk_rows() const { return build_osk_rows(); }

    void osk_move(int drow, int dcol) {
        auto rows = osk_rows();
        int nr = static_cast<int>(rows.size());
        if (drow != 0) kb_row_ = std::max(0, std::min(nr - 1, kb_row_ + drow));
        int ncols = static_cast<int>(rows[static_cast<size_t>(kb_row_)].size());
        kb_col_ = std::max(0, std::min(ncols - 1, kb_col_ + dcol));
        // Keep roughly the same horizontal position when changing rows.
        if (drow != 0) {
            auto& row = rows[static_cast<size_t>(kb_row_)];
            kb_col_ = std::max(0, std::min(static_cast<int>(row.size()) - 1, kb_col_));
        }
        dirty_ = true;
    }

    void osk_activate() {
        auto rows = osk_rows();
        if (kb_row_ < 0 || kb_row_ >= static_cast<int>(rows.size())) return;
        auto& row = rows[static_cast<size_t>(kb_row_)];
        if (kb_col_ < 0 || kb_col_ >= static_cast<int>(row.size())) return;
        const OskKey& k = row[static_cast<size_t>(kb_col_)];
        std::string& field = active_field();
        switch (k.code) {
            case -1:
                kb_shift_ = !kb_shift_;
                break;
            case -2:
                pop_last_codepoint(field);
                break;
            case -3:
                osk_open_ = false;
                break;
            case -4:
                if (screen_ != Screen::SignIn) field += ' ';
                break;
            default: {
                std::string s = k.label;
                if (kb_shift_ && s.size() == 1 && s[0] >= 'a' && s[0] <= 'z') {
                    s[0] = static_cast<char>(s[0] - 'a' + 'A');
                    kb_shift_ = false;
                }
                if (screen_ == Screen::SignIn && s == " ") break;
                field += s;
                break;
            }
        }
        dirty_ = true;
    }

    void open_osk() {
        osk_open_ = true;
        picker_open_ = false;
        kb_row_ = 1;
        kb_col_ = 0;
        kb_shift_ = false;
        dirty_ = true;
    }

    // -----------------------------------------------------------------------
    // Event handling
    // -----------------------------------------------------------------------
    static DmRow parse_dm(const JsonValue& v) {
        DmRow r;
        r.id = v.str("id");
        r.name = v.str("name");
        r.is_group = v.flag("is_group", false);
        r.icon = static_cast<uint32_t>(std::max<long long>(0, v.integer("icon", 0)));
        r.color = static_cast<int>(v.integer("color", 0));
        r.status = v.str("status");
        r.preview = v.str("preview");
        r.time = v.str("time");
        r.unread = std::max(0, static_cast<int>(v.integer("unread", 0)));
        r.mention = v.flag("mention", false);
        return r;
    }

    static Message parse_message(const JsonValue& v) {
        Message m;
        m.id = v.str("id");
        m.author = v.str("author");
        m.author_id = v.str("author_id");
        m.avatar = static_cast<uint32_t>(std::max<long long>(0, v.integer("avatar", 0)));
        m.color = static_cast<int>(v.integer("color", 0));
        m.time = v.str("time");
        m.text = v.str("text");
        m.own = v.flag("own", false);
        m.system = v.flag("system", false);
        if (const JsonValue* men = v.get("mentions"); men && men->is_array()) {
            for (const auto& n : men->array)
                if (n.is_string()) m.mentions.push_back(n.string);
        }
        m.reply = v.str("reply");
        m.reply_id = v.str("reply_id");
        m.reply_text = v.str("reply_text");
        m.reply_deleted = v.flag("reply_deleted", false);
        m.forwarded = v.flag("forwarded", false);
        m.forwarded_from = v.str("forwarded_from");
        m.attachment = v.str("attachment");
        m.edited = v.flag("edited", false);
        if (const JsonValue* rxs = v.get("reactions"); rxs && rxs->is_array()) {
            for (const auto& rv : rxs->array) {
                if (m.reactions.size() >= 64) break;
                if (!rv.is_object()) continue;
                ReactionInfo r;
                if (const JsonValue* em = rv.get("emoji"); em && em->is_object()) {
                    r.emoji_id = em->str("id");
                    r.emoji_name = em->str("name");
                }
                r.count = static_cast<int>(rv.integer("count", 0));
                r.me = rv.flag("me", false);
                r.me_burst = rv.flag("me_burst", false);
                r.animated = rv.flag("animated", false);
                const long long img = rv.integer("image", 0);
                if (img > 0 && img <= 0xFFFFFFFFll) r.image = static_cast<uint32_t>(img);
                if (r.emoji_id.empty() && r.emoji_name.empty()) continue;
                m.reactions.push_back(std::move(r));
            }
        }
        if (const JsonValue* ces = v.get("custom_emojis"); ces && ces->is_array()) {
            for (const auto& cv : ces->array) {
                if (m.custom_emojis.size() >= 64) break;
                if (!cv.is_object()) continue;
                CustomEmojiInfo ce;
                ce.id = cv.str("id");
                ce.name = cv.str("name");
                ce.animated = cv.flag("animated", false);
                const long long img = cv.integer("image", 0);
                if (img > 0 && img <= 0xFFFFFFFFll) ce.image = static_cast<uint32_t>(img);
                if (!ce.id.empty()) m.custom_emojis.push_back(std::move(ce));
            }
        }
        if (const JsonValue* media = v.get("media"); media && media->is_array()) {
            for (const auto& item : media->array) {
                if (m.media.size() >= 4) break;  // layout/render show at most 4 media items
                if (!item.is_object()) continue;
                const long long id = item.integer("id", 0);
                if (id <= 0 || id > 0xFFFFFFFFll) continue;
                Message::MediaItem mi;
                mi.image = static_cast<uint32_t>(id);
                mi.gif = item.str("kind") == "gif" || item.flag("gif", false);
                long long w = item.integer("width", 0);
                long long h = item.integer("height", 0);
                if (w <= 0 || h <= 0) {
                    w = 4;
                    h = 3;  // default 4:3 when the helper omits display dimensions
                }
                if (w > 2048) w = 2048;
                if (h > 2048) h = 2048;
                mi.width = static_cast<int>(w);
                mi.height = static_cast<int>(h);
                m.media.push_back(mi);
            }
        }
        return m;
    }

    void index_custom_emoji(const CustomEmojiInfo& ce) {
        if (ce.id.empty()) return;
        auto it = custom_emoji_index_.find(ce.id);
        if (it == custom_emoji_index_.end()) {
            if (custom_emoji_index_.size() >= 4096) return;
            custom_emoji_index_.emplace(ce.id, ce);
            return;
        }
        CustomEmojiInfo& cur = it->second;
        if (cur.name.empty() && !ce.name.empty()) cur.name = ce.name;
        if (cur.image == 0 && ce.image != 0) cur.image = ce.image;
        cur.animated = cur.animated || ce.animated;
    }
    void index_message_custom(const Message& m) {
        for (const auto& ce : m.custom_emojis) index_custom_emoji(ce);
        for (const auto& r : m.reactions) {
            if (!r.emoji_id.empty()) {
                CustomEmojiInfo ce;
                ce.id = r.emoji_id;
                ce.name = r.emoji_name;
                ce.animated = r.animated;
                ce.image = r.image;
                index_custom_emoji(ce);
            }
        }
    }
    static std::vector<CustomEmojiInfo> parse_custom_emoji_array(const JsonValue* arr) {
        std::vector<CustomEmojiInfo> out;
        if (!arr || !arr->is_array()) return out;
        for (const auto& cv : arr->array) {
            if (out.size() >= 1000) break;
            if (!cv.is_object()) continue;
            CustomEmojiInfo ce;
            ce.id = cv.str("id");
            ce.name = cv.str("name");
            ce.animated = cv.flag("animated", false);
            const long long img = cv.integer("image", 0);
            if (img > 0 && img <= 0xFFFFFFFFll) ce.image = static_cast<uint32_t>(img);
            if (!ce.id.empty() && !ce.name.empty()) out.push_back(std::move(ce));
        }
        return out;
    }

    void apply_status(const JsonValue& ev) {
        std::string st = ev.str("state", "offline");
        std::string reason = ev.str("reason");
        bool was_online = conn_state_ == "online";
        conn_state_ = st;
        conn_reason_ = reason;
        if (const JsonValue* acc = ev.get("account"); acc && acc->is_object()) {
            account_.id = acc->str("id");
            account_.name = acc->str("name");
            account_.display = acc->str("display");
            account_.avatar = static_cast<uint32_t>(std::max<long long>(0, acc->integer("avatar", 0)));
            account_.status = acc->str("status");
            account_.color = static_cast<int>(acc->integer("color", 0));
            account_.valid = true;
        } else if (st == "signed_out" || st == "auth_required") {
            account_.valid = false;
        }
        if (st == "signed_out") {
            reset_for_signout();
            screen_ = Screen::SignIn;
            signin_sel_ = 0;
            login_.state = "idle";
            login_.message.clear();
            return;
        }
        if (st == "auth_required") {
            osk_open_ = false;
            picker_open_ = false;
            screen_ = Screen::SignIn;
            signin_sel_ = 0;
            token_pending_ = false;
            login_.state = "idle";
            if (!reason.empty()) login_.message = reason;
            return;
        }
        if (st == "online") {
            token_.clear();
            token_pending_ = false;
            ever_online_ = true;
            osk_open_ = false;
            picker_open_ = false;
            if (screen_ == Screen::SignIn || screen_ == Screen::Status) {
                screen_ = Screen::Home;
                home_col_ = 1;
                if (const JsonValue* acc = ev.get("account"); acc && acc->is_object()) {
                    if (you_.id.empty()) {
                        you_.id = account_.id;
                        you_.name = account_.name;
                        you_.display = account_.display;
                        you_.avatar = account_.avatar;
                        you_.status = account_.status;
                        you_.color = account_.color;
                    }
                }
                emit_open("dms");
            } else if (!was_online) {
                resync_view();
            }
            return;
        }
        // connecting / offline
        if (!ever_online_ && screen_ != Screen::SignIn) {
            screen_ = Screen::Status;
        }
    }

    void apply_event(const JsonValue& ev) {
        if (!ev.is_object()) return;
        const std::string t = ev.str("t");
        if (t.empty()) return;
        bool changed = true;
        if (t == "status") {
            apply_status(ev);
        } else if (t == "login") {
            login_.state = ev.str("state", "idle");
            login_.url = ev.str("url");
            login_.message = ev.str("message");
            token_pending_ = false;
        } else if (t == "dms_home") {
            if (const JsonValue* y = ev.get("you"); y && y->is_object()) {
                you_.id = y->str("id");
                you_.name = y->str("name");
                you_.display = y->str("display");
                you_.status = y->str("status");
                you_.avatar = static_cast<uint32_t>(std::max<long long>(0, y->integer("avatar", 0)));
                you_.color = static_cast<int>(y->integer("color", 0));
                you_.unread = static_cast<int>(y->integer("unread", 0));
                if (!account_.valid) {
                    account_.id = you_.id;
                    account_.name = you_.name;
                    account_.display = you_.display;
                    account_.avatar = you_.avatar;
                    account_.status = you_.status;
                    account_.color = you_.color;
                }
            }
            servers_.clear();
            if (const JsonValue* sv = ev.get("servers"); sv && sv->is_array()) {
                for (const auto& s : sv->array) {
                    if (!s.is_object()) continue;
                    ServerRow r;
                    r.id = s.str("id");
                    r.name = s.str("name");
                    r.icon = static_cast<uint32_t>(std::max<long long>(0, s.integer("icon", 0)));
                    r.color = static_cast<int>(s.integer("color", 0));
                    r.unread = std::max(0, static_cast<int>(s.integer("unread", 0)));
                    r.mention = std::max(0, static_cast<int>(s.integer("mention", 0)));
                    r.voice_active = s.flag("voice_active", false);
                    servers_.push_back(std::move(r));
                }
            }
            dms_.clear();
            if (const JsonValue* items = ev.get("items"); items && items->is_array()) {
                for (const auto& it : items->array)
                    if (it.is_object()) dms_.push_back(parse_dm(it));
            }
            home_loaded_ = true;
            if (rail_sel_ > static_cast<int>(servers_.size())) rail_sel_ = static_cast<int>(servers_.size());
            if (home_sel_ > static_cast<int>(dms_.size())) home_sel_ = static_cast<int>(dms_.size());
            ensure_rail_visible();
            ensure_home_visible();
        } else if (t == "dms") {
            dms_.clear();
            if (const JsonValue* items = ev.get("items"); items && items->is_array()) {
                for (const auto& it : items->array)
                    if (it.is_object()) dms_.push_back(parse_dm(it));
            }
            home_loaded_ = true;
            if (home_sel_ > static_cast<int>(dms_.size())) home_sel_ = static_cast<int>(dms_.size());
            ensure_home_visible();
        } else if (t == "friends") {
            size_t had = friends_.size();
            friends_.clear();
            if (const JsonValue* items = ev.get("items"); items && items->is_array()) {
                for (const auto& it : items->array) {
                    if (!it.is_object()) continue;
                    FriendRow r;
                    r.id = it.str("id");
                    r.name = it.str("name");
                    r.avatar = static_cast<uint32_t>(std::max<long long>(0, it.integer("avatar", 0)));
                    r.status = it.str("status");
                    r.activity = it.str("activity");
                    friends_.push_back(std::move(r));
                }
            }
            friends_loaded_ = true;
            if (screen_ == Screen::Friends && had == 0 && !friends_.empty() && friends_sel_ == -1)
                friends_sel_ = 0;
            ensure_friends_visible();
        } else if (t == "guild") {
            GuildView g;
            g.id = ev.str("id");
            g.name = ev.str("name");
            g.icon = static_cast<uint32_t>(std::max<long long>(0, ev.integer("icon", 0)));
            g.color = static_cast<int>(ev.integer("color", 0));
            if (const JsonValue* chs = ev.get("channels"); chs && chs->is_array()) {
                for (const auto& c : chs->array) {
                    if (!c.is_object()) continue;
                    ChannelRow ch;
                    ch.id = c.str("id");
                    ch.name = c.str("name");
                    ch.type = c.str("type", "text");
                    ch.unread = std::max(0, static_cast<int>(c.integer("unread", 0)));
                    ch.mention = std::max(0, static_cast<int>(c.integer("mention", 0)));
                    // Prefer member_details ({name, avatar}) for real profile pictures; fall
                    // back to the name-only members array (letter avatars) when absent/empty.
                    bool have_details = false;
                    if (const JsonValue* det = c.get("member_details"); det && det->is_array()) {
                        for (const auto& m : det->array) {
                            if (!m.is_object()) continue;
                            VoiceMember vm;
                            vm.name = m.str("name");
                            vm.avatar = static_cast<uint32_t>(std::max<long long>(0, m.integer("avatar", 0)));
                            if (!vm.name.empty()) ch.members.push_back(std::move(vm));
                        }
                        have_details = !ch.members.empty();
                    }
                    if (!have_details) {
                        if (const JsonValue* mem = c.get("members"); mem && mem->is_array()) {
                            for (const auto& n : mem->array) {
                                if (!n.is_string() || n.string.empty()) continue;
                                VoiceMember vm;
                                vm.name = n.string;
                                vm.avatar = 0;
                                ch.members.push_back(std::move(vm));
                            }
                        }
                    }
                    g.channels.push_back(std::move(ch));
                }
            }
            g.loaded = true;
            if (!g.id.empty()) {
                guilds_[g.id] = std::move(g);
                if (current_guild_id_.empty() || current_guild_id_ == ev.str("id")) {
                    current_guild_id_ = ev.str("id");
                    ensure_guild_visible();
                }
            }
        } else if (t == "channel") {
            Conversation c;
            c.kind = ev.str("kind");
            c.id = ev.str("id");
            c.title = ev.str("title");
            c.subtitle = ev.str("subtitle");
            c.icon = static_cast<uint32_t>(std::max<long long>(0, ev.integer("icon", 0)));
            c.color = static_cast<int>(ev.integer("color", 0));
            c.can_call = ev.flag("can_call", false);
            c.has_more = ev.flag("has_more", false);
            c.unread = std::max(0, static_cast<int>(ev.integer("unread", 0)));
            c.loaded = true;
            if (const JsonValue* vm = ev.get("voice_members"); vm && vm->is_array()) {
                for (const auto& n : vm->array)
                    if (n.is_string()) c.voice_members.push_back(n.string);
            }
            c.emojis = parse_custom_emoji_array(ev.get("emojis"));
            for (const auto& ce : c.emojis) index_custom_emoji(ce);
            if (const JsonValue* msgs = ev.get("messages"); msgs && msgs->is_array()) {
                for (const auto& m : msgs->array)
                    if (m.is_object()) {
                        c.messages.push_back(parse_message(m));
                        index_message_custom(c.messages.back());
                    }
            }
            if (const JsonValue* ty = ev.get("typing"); ty && ty->is_array()) {
                for (const auto& n : ty->array)
                    if (n.is_string()) c.typing.push_back(n.string);
            }
            if (c.unread > 0 && !c.messages.empty()) {
                int idx = static_cast<int>(c.messages.size()) - c.unread;
                c.unread_divider = std::max(0, idx);
            }
            if (!c.id.empty()) {
                convs_[c.id] = std::move(c);
                if (current_conv_id_.empty() && screen_ == Screen::Chat) current_conv_id_ = ev.str("id");
            }
            if (const JsonValue* cv = ev.get("call"); cv && cv->is_object()) apply_call_obj(*cv);
        } else if (t == "message") {
            std::string ch_id = ev.str("channel");
            const JsonValue* mv = ev.get("message");
            if (mv && mv->is_object()) {
                Message m = parse_message(*mv);
                index_message_custom(m);
                Conversation* c = find_conv(ch_id);
                if (c) {
                    bool updated = false;
                    if (!m.id.empty()) {
                        for (auto& existing : c->messages) {
                            if (existing.id == m.id) {
                                existing = m;
                                updated = true;
                                break;
                            }
                        }
                    }
                    if (!updated) {
                        c->messages.push_back(m);
                        if (c->typing.size()) {
                            auto& ty = c->typing;
                            ty.erase(std::remove(ty.begin(), ty.end(), m.author), ty.end());
                        }
                        if (ch_id == current_conv_id_ && c->scroll_bottom < 30.0) c->scroll_bottom = 0.0;
                    }
                    if (ch_id == current_conv_id_ && screen_ == Screen::Chat && !m.own && !updated) {
                        emit_mark_read(ch_id);
                    }
                }
            } else {
                changed = false;
            }
        } else if (t == "messages_more") {
            std::string ch_id = ev.str("channel");
            Conversation* c = find_conv(ch_id);
            const JsonValue* mv = ev.get("messages");
            if (c && mv && mv->is_array()) {
                std::vector<Message> older;
                for (const auto& m : mv->array)
                    if (m.is_object()) {
                        older.push_back(parse_message(m));
                        index_message_custom(older.back());
                    }
                std::set<std::string> have;
                for (const auto& m : c->messages)
                    if (!m.id.empty()) have.insert(m.id);
                std::vector<Message> add;
                for (auto& m : older) {
                    if (!m.id.empty() && have.count(m.id)) continue;
                    if (!m.id.empty()) have.insert(m.id);
                    add.push_back(std::move(m));
                }
                int added = static_cast<int>(add.size());
                if (added > 0) {
                    c->messages.insert(c->messages.begin(), std::make_move_iterator(add.begin()),
                                       std::make_move_iterator(add.end()));
                    if (c->unread_divider >= 0) c->unread_divider += added;
                    if (ch_id == current_conv_id_ && chat_msg_sel_ >= 0)
                        chat_msg_sel_ += added;
                }
                c->has_more = ev.flag("has_more", false);
                c->history_pending = false;
            } else {
                changed = false;
            }
        } else if (t == "call") {
            apply_call_obj(ev);
        } else if (t == "typing") {
            std::string ch_id = ev.str("channel");
            Conversation* c = find_conv(ch_id);
            if (c) {
                c->typing.clear();
                if (const JsonValue* names = ev.get("names"); names && names->is_array()) {
                    for (const auto& n : names->array)
                        if (n.is_string()) c->typing.push_back(n.string);
                }
            }
        } else if (t == "unread") {
            unread_total_ = std::max(0, static_cast<int>(ev.integer("total", 0)));
        } else if (t == "error") {
            std::string msg = ev.str("message");
            if (!msg.empty()) flash(msg, 1, 4500);
        } else if (t == "toast") {
            std::string text = ev.str("text");
            long long dur = ev.integer("duration_ms", 3000);
            if (!text.empty()) flash(text, 0, static_cast<int64_t>(dur));
        } else if (t == "hello_ok") {
            hello_state_ = "ok";
        } else {
            changed = false;  // unknown / notify / pong: ignore
        }
        if (changed) dirty_ = true;
    }

    void erase_animation(uint32_t id) {
        auto it = anims_.find(id);
        if (it == anims_.end()) return;
        anim_bytes_ -= it->second.bytes;
        anims_.erase(it);
        anim_order_.erase(std::remove(anim_order_.begin(), anim_order_.end(), id),
                          anim_order_.end());
    }

    const AnimEntry* peek_animation(uint32_t id) const {
        if (id == 0) return nullptr;
        auto it = anims_.find(id);
        return it == anims_.end() ? nullptr : &it->second;
    }

    AnimEntry* touch_animation(uint32_t id) {
        auto it = anims_.find(id);
        if (it == anims_.end()) return nullptr;
        auto oit = std::find(anim_order_.begin(), anim_order_.end(), id);
        if (oit != anim_order_.end()) {
            anim_order_.erase(oit);
            anim_order_.push_back(id);
        }
        return &it->second;
    }

    void apply_image(uint32_t id, uint16_t width, uint16_t height, const std::vector<uint8_t>& rgba) {
        if (id == 0 || width == 0 || height == 0) return;
        if (cache_.put(id, width, height, rgba)) {
            erase_animation(id);  // a static image supersedes any animation for this id
            requested_images_.erase(id);
            dirty_ = true;
        }
    }

    void apply_animation(uint32_t id, uint16_t width, uint16_t height,
                         const std::vector<uint16_t>& durations,
                         const std::vector<uint8_t>& frames) {
        if (id == 0 || width == 0 || height == 0) return;
        const size_t frame_count = durations.size();
        if (frame_count == 0 || frame_count > 32) return;
        const size_t frame_bytes = static_cast<size_t>(width) * height * 4u;
        if (frame_bytes == 0) return;
        if (frames.size() != frame_count * frame_bytes) return;
        const size_t total_bytes = frames.size();
        if (total_bytes > kMaxAnimationBytes) return;
        // An animation supersedes any static image/older animation with the same id.
        cache_.erase(id);
        requested_images_.erase(id);
        erase_animation(id);
        AnimEntry e;
        e.width = width;
        e.height = height;
        e.durations = durations;
        e.bytes = total_bytes;
        e.frames.resize(frame_count);
        for (size_t i = 0; i < frame_count; ++i) {
            Image& img = e.frames[i];
            img.width = static_cast<int>(width);
            img.height = static_cast<int>(height);
            const auto begin = frames.begin() + static_cast<std::ptrdiff_t>(i * frame_bytes);
            img.rgba.assign(begin, begin + static_cast<std::ptrdiff_t>(frame_bytes));
        }
        while (!anims_.empty() && (anims_.size() >= kMaxAnimations ||
                                   anim_bytes_ + total_bytes > kMaxAnimationBytes)) {
            const uint32_t old = anim_order_.front();
            anim_order_.pop_front();
            auto it = anims_.find(old);
            if (it != anims_.end()) {
                anim_bytes_ -= it->second.bytes;
                anims_.erase(it);
            }
        }
        anims_.emplace(id, std::move(e));
        anim_order_.push_back(id);
        anim_bytes_ += total_bytes;
        dirty_ = true;
    }

    bool animating() const {
        if (screen_ != Screen::Chat) return false;
        const Conversation* c = find_conv(current_conv_id_);
        if (!c) return false;
        for (const Message& m : c->messages) {
            for (const Message::MediaItem& mi : m.media) {
                const AnimEntry* anim = peek_animation(mi.image);
                if (anim && anim->frames.size() >= 2) return true;
            }
        }
        return false;
    }

    // -----------------------------------------------------------------------
    // Input: phone buttons
    // -----------------------------------------------------------------------
    void on_press(uint32_t press, bool again, int64_t now_ms) {
        now_ms_ = now_ms;
        bool is_arrow = press == PRESS_UP || press == PRESS_DOWN || press == PRESS_LEFT || press == PRESS_RIGHT;
        if (again && !is_arrow) return;

        // 1. Incoming call card captures navigation.
        if (incoming_visible()) {
            if (press == PRESS_LEFT || press == PRESS_RIGHT) {
                incoming_focus_ = 1 - incoming_focus_;
            } else if (press == PRESS_ACCEPT) {
                if (incoming_focus_ == 1) answer_incoming(); else decline_incoming();
            } else if (press == PRESS_FIRST) {
                answer_incoming();
            } else if (press == PRESS_SECOND) {
                decline_incoming();
            }
            dirty_ = true;
            return;
        }

        // 2. Call bar focus mode.
        if (callbar_focus_ >= 0) {
            if (!callbar_visible()) {
                callbar_focus_ = -1;
            } else {
                if (press == PRESS_LEFT || press == PRESS_RIGHT) {
                    callbar_focus_ = 1 - callbar_focus_;
                } else if (press == PRESS_ACCEPT) {
                    if (callbar_focus_ == 0) toggle_mute(); else hangup_call();
                } else if (press == PRESS_DOWN || press == PRESS_BACK) {
                    callbar_focus_ = -1;
                }
                dirty_ = true;
                return;
            }
        }

        // 2b. Chat overlays: forward destination picker and message action sheet.
        if (forward_open_) {
            int n = static_cast<int>(forward_targets_.size());
            if (press == PRESS_UP) {
                if (forward_sel_ > 0) --forward_sel_;
                ensure_forward_visible();
            } else if (press == PRESS_DOWN) {
                if (forward_sel_ + 1 < n) ++forward_sel_;
                ensure_forward_visible();
            } else if (press == PRESS_ACCEPT) {
                confirm_forward();
            } else if (press == PRESS_BACK || press == PRESS_SECOND) {
                forward_open_ = false;
                forward_msg_id_.clear();
            }
            dirty_ = true;
            return;
        }
        if (msg_actions_open_) {
            if (press == PRESS_LEFT) {
                msg_action_sel_ = (msg_action_sel_ + 2) % 3;
            } else if (press == PRESS_RIGHT) {
                msg_action_sel_ = (msg_action_sel_ + 1) % 3;
            } else if (press == PRESS_UP) {
                msg_action_sel_ = (msg_action_sel_ + 2) % 3;
            } else if (press == PRESS_DOWN) {
                msg_action_sel_ = (msg_action_sel_ + 1) % 3;
            } else if (press == PRESS_ACCEPT) {
                if (msg_action_sel_ == 0) open_reaction_picker();
                else if (msg_action_sel_ == 1) start_reply_to_selected();
                else if (msg_action_sel_ == 2) open_forward_picker();
            } else if (press == PRESS_BACK || press == PRESS_SECOND) {
                msg_actions_open_ = false;
            }
            dirty_ = true;
            return;
        }

        // 3. Overlays (on-screen keyboard / emoji picker) capture input.
        if (osk_open_) {
            if (press == PRESS_UP) osk_move(-1, 0);
            else if (press == PRESS_DOWN) osk_move(1, 0);
            else if (press == PRESS_LEFT) osk_move(0, -1);
            else if (press == PRESS_RIGHT) osk_move(0, 1);
            else if (press == PRESS_ACCEPT) osk_activate();
            else if (press == PRESS_FIRST) {
                std::string& f = active_field();
                pop_last_codepoint(f);
                dirty_ = true;
            } else if (press == PRESS_SECOND) {
                // Y with the keyboard open in a chat: send the draft directly (one press); with
                // an empty draft (or on sign-in) it just closes the keyboard like DONE.
                if (screen_ == Screen::Chat) {
                    Conversation* c = current_conv();
                    std::string t = c ? trim_copy(drafts_[c->id]) : std::string();
                    osk_open_ = false;
                    dirty_ = true;
                    if (!t.empty()) send_draft();
                } else {
                    osk_open_ = false;
                    dirty_ = true;
                }
            } else if (press == PRESS_BACK) {
                // BACK only closes the keyboard; it never sends.
                osk_open_ = false;
                dirty_ = true;
            }
            return;
        }
        if (picker_open_) {
            Conversation* c = current_conv();
            const bool has_server = c && !c->emojis.empty();
            if (picker_tab_ == 1 && !has_server) picker_tab_ = 0;
            if (press == PRESS_FIRST && has_server) {
                picker_tab_ = 1 - picker_tab_;
                picker_sel_ = 0;
                picker_scroll_row_ = 0;
                dirty_ = true;
                return;
            }
            const bool server_tab = picker_tab_ == 1 && has_server;
            int n = server_tab ? static_cast<int>(c->emojis.size())
                               : static_cast<int>(emojis_.count());
            if (n > 0) {
                int cols = 8;
                int sel = std::max(0, std::min(picker_sel_, n - 1));
                if (press == PRESS_LEFT) {
                    if (sel % cols > 0) sel--;
                } else if (press == PRESS_RIGHT) {
                    if (sel % cols < cols - 1 && sel + 1 < n) sel++;
                } else if (press == PRESS_UP) {
                    if (sel - cols >= 0) sel -= cols;
                } else if (press == PRESS_DOWN) {
                    if (sel + cols < n) sel += cols;
                } else if (press == PRESS_ACCEPT) {
                    if (picker_mode_ == PickerMode::React) {
                        Message* m = c ? find_message_by_id(c, react_msg_id_) : nullptr;
                        if (m && server_tab) {
                            const CustomEmojiInfo& e = c->emojis[static_cast<size_t>(sel)];
                            bool add = !message_has_my_reaction(*m, e.id, e.name);
                            emit_react(c->id, m->id, e.id, e.name, add);
                            flash(add ? "Reaction added" : "Reaction removed", 0, 1500);
                        } else if (m) {
                            const std::string seq = emojis_.entries()[static_cast<size_t>(sel)].seq;
                            bool add = !message_has_my_reaction(*m, "", seq);
                            emit_react(c->id, m->id, "", seq, add);
                            flash(add ? "Reaction added" : "Reaction removed", 0, 1500);
                        }
                        picker_open_ = false;
                        picker_mode_ = PickerMode::Insert;
                        picker_tab_ = 0;
                        react_msg_id_.clear();
                        dirty_ = true;
                        return;
                    }
                    std::string& d = active_field();
                    if (server_tab) {
                        const CustomEmojiInfo& e = c->emojis[static_cast<size_t>(sel)];
                        d += custom_markup(e.id, e.name, e.animated);
                    } else if (sel < n) {
                        d += emojis_.entries()[static_cast<size_t>(sel)].seq;
                    }
                } else if (press == PRESS_BACK || press == PRESS_SECOND) {
                    picker_open_ = false;
                    picker_sel_ = sel;
                    picker_mode_ = PickerMode::Insert;
                    picker_tab_ = 0;
                    react_msg_id_.clear();
                    dirty_ = true;
                    return;
                }
                picker_sel_ = sel;
                int row = sel / cols;
                int vis = picker_visible_rows();
                if (row < picker_scroll_row_) picker_scroll_row_ = row;
                if (row >= picker_scroll_row_ + vis) picker_scroll_row_ = row - vis + 1;
                picker_scroll_row_ = std::max(0, picker_scroll_row_);
            } else if (press == PRESS_BACK || press == PRESS_SECOND) {
                picker_open_ = false;
                picker_mode_ = PickerMode::Insert;
                picker_tab_ = 0;
                react_msg_id_.clear();
            }
            dirty_ = true;
            return;
        }

        // 4. Per-screen input.
        switch (screen_) {
            case Screen::SignIn: press_signin(press); break;
            case Screen::Status: press_status(press); break;
            case Screen::Home: press_home(press); break;
            case Screen::Guild: press_guild(press); break;
            case Screen::Friends: press_friends(press); break;
            case Screen::Profile: press_profile(press); break;
            case Screen::Chat: press_chat(press); break;
        }
        dirty_ = true;
    }

    void press_signin(uint32_t press) {
        if (press == PRESS_UP) {
            signin_sel_ = std::max(0, signin_sel_ - 1);
        } else if (press == PRESS_DOWN) {
            signin_sel_ = std::min(signin_item_count() - 1, signin_sel_ + 1);
        } else if (press == PRESS_ACCEPT) {
            if (signin_sel_ == 0) {
                emit_cmd("login_open");
                flash("Opening sign-in page on your PC…", 0);
            } else if (signin_sel_ == 1) {
                open_osk();
            } else if (signin_sel_ == 2) {
                submit_token();
            } else if (signin_sel_ == 3 && signin_cancel_visible()) {
                emit_cmd("login_cancel");
                flash("Sign-in cancelled.", 0);
            }
        } else if (press == PRESS_BACK) {
            if (signin_sel_ == 1) signin_sel_ = 0;
        }
    }

    void press_status(uint32_t press) {
        if (press == PRESS_ACCEPT) {
            emit_cmd("reconnect");
            flash("Reconnecting…", 0);
        }
    }

    void press_home(uint32_t press) {
        if (home_col_ == 0) {
            int max_sel = static_cast<int>(servers_.size());
            if (press == PRESS_UP) {
                if (rail_sel_ == 0 && callbar_visible()) {
                    callbar_focus_ = 0;
                    return;
                }
                rail_sel_ = std::max(0, rail_sel_ - 1);
                ensure_rail_visible();
            } else if (press == PRESS_DOWN) {
                if (rail_sel_ < max_sel) {
                    rail_sel_ = std::min(max_sel, rail_sel_ + 1);
                    ensure_rail_visible();
                } else {
                    // The You Bar is the bottom component of the server rail column.
                    home_col_ = 2;
                }
            } else if (press == PRESS_RIGHT) {
                home_col_ = 1;
                ensure_home_visible();
            } else if (press == PRESS_ACCEPT) {
                activate_rail();
            }
            return;
        }
        if (home_col_ == 1) {
            int n = static_cast<int>(dms_.size());
            if (press == PRESS_UP) {
                if (home_sel_ == 0) {
                    if (callbar_visible()) {
                        callbar_focus_ = 0;
                        return;
                    }
                    home_col_ = 0;
                    ensure_rail_visible();
                } else {
                    --home_sel_;
                    ensure_home_visible();
                }
            } else if (press == PRESS_DOWN) {
                if (home_sel_ < n) {
                    ++home_sel_;
                    ensure_home_visible();
                } else {
                    home_col_ = 2;
                }
            } else if (press == PRESS_LEFT) {
                home_col_ = 0;
                ensure_rail_visible();
            } else if (press == PRESS_ACCEPT) {
                if (home_sel_ == 0) {
                    open_friends();
                } else if (home_sel_ - 1 < n) {
                    const DmRow& row = dms_[static_cast<size_t>(home_sel_ - 1)];
                    open_conversation(row.id, row.is_group ? "group" : "dm", row.name, "", row.icon, row.color, true,
                                      Screen::Home);
                }
            }
            return;
        }
        // You Bar focused (bottom component of the rail column)
        if (press == PRESS_ACCEPT) {
            open_profile();
        } else if (press == PRESS_UP) {
            home_col_ = 0;
            rail_sel_ = static_cast<int>(servers_.size());
            ensure_rail_visible();
        } else if (press == PRESS_BACK) {
            home_col_ = 1;
            ensure_home_visible();
        } else if (press == PRESS_LEFT) {
            home_col_ = 0;
            ensure_rail_visible();
        }
    }

    void press_guild(uint32_t press) {
        if (home_col_ == 0) {
            int max_sel = static_cast<int>(servers_.size());
            if (press == PRESS_UP) {
                if (rail_sel_ == 0 && callbar_visible()) {
                    callbar_focus_ = 0;
                    return;
                }
                rail_sel_ = std::max(0, rail_sel_ - 1);
                ensure_rail_visible();
            } else if (press == PRESS_DOWN) {
                if (rail_sel_ < max_sel) {
                    rail_sel_ = std::min(max_sel, rail_sel_ + 1);
                    ensure_rail_visible();
                } else {
                    // The You Bar is the bottom component of the server rail column.
                    home_col_ = 2;
                }
            } else if (press == PRESS_RIGHT) {
                home_col_ = 1;
                ensure_guild_visible();
            } else if (press == PRESS_ACCEPT) {
                activate_rail();
            }
            return;
        }
        if (home_col_ == 1) {
            auto focusable = guild_focusable();
            int n = static_cast<int>(focusable.size());
            if (press == PRESS_UP) {
                if (guild_sel_ == 0) {
                    if (callbar_visible()) {
                        callbar_focus_ = 0;
                        return;
                    }
                    home_col_ = 0;
                    ensure_rail_visible();
                } else {
                    --guild_sel_;
                    ensure_guild_visible();
                }
            } else if (press == PRESS_DOWN) {
                if (guild_sel_ + 1 < n) {
                    ++guild_sel_;
                    ensure_guild_visible();
                } else {
                    home_col_ = 2;
                }
            } else if (press == PRESS_LEFT) {
                home_col_ = 0;
                ensure_rail_visible();
            } else if (press == PRESS_ACCEPT) {
                if (guild_sel_ >= 0 && guild_sel_ < n) activate_channel(focusable[static_cast<size_t>(guild_sel_)]);
            } else if (press == PRESS_BACK) {
                go_home_pane();
            }
            return;
        }
        if (press == PRESS_ACCEPT) {
            open_profile();
        } else if (press == PRESS_UP) {
            home_col_ = 0;
            rail_sel_ = static_cast<int>(servers_.size());
            ensure_rail_visible();
        } else if (press == PRESS_BACK) {
            home_col_ = 1;
            ensure_guild_visible();
        } else if (press == PRESS_LEFT) {
            home_col_ = 0;
            ensure_rail_visible();
        }
    }

    void press_friends(uint32_t press) {
        int n = static_cast<int>(friends_.size());
        if (press == PRESS_UP) {
            if (friends_sel_ > -1) --friends_sel_;
            ensure_friends_visible();
        } else if (press == PRESS_DOWN) {
            if (friends_sel_ < n - 1) ++friends_sel_;
            ensure_friends_visible();
        } else if (press == PRESS_ACCEPT) {
            if (friends_sel_ == -1 || n == 0) {
                screen_ = Screen::Home;
                home_col_ = 1;
                home_sel_ = 0;
                ensure_home_visible();
            } else {
                const FriendRow& f = friends_[static_cast<size_t>(friends_sel_)];
                flash("Open " + f.name + "'s DM from Messages to call.", 0);
            }
        } else if (press == PRESS_BACK) {
            screen_ = Screen::Home;
            home_col_ = 1;
            home_sel_ = 0;
            ensure_home_visible();
        }
    }

    void press_profile(uint32_t press) {
        if (press == PRESS_UP) {
            profile_sel_ = std::max(0, profile_sel_ - 1);
        } else if (press == PRESS_DOWN) {
            profile_sel_ = std::min(3, profile_sel_ + 1);
        } else if (press == PRESS_ACCEPT) {
            switch (profile_sel_) {
                case 0:
                    emit_cmd("reconnect");
                    flash("Reconnecting…", 0);
                    break;
                case 1:
                    emit_cmd("login_open");
                    flash("Opening sign-in page on your PC…", 0);
                    break;
                case 2:
                    emit_cmd("sign_out");
                    flash("Signing out…", 0);
                    break;
                default:
                    leave_profile();
                    break;
            }
        } else if (press == PRESS_BACK) {
            leave_profile();
        }
    }

    void cycle_chat_focus(int dir) {
        std::vector<int> order;
        order.push_back(CF_Back);
        const Conversation* c = current_conv();
        if (c && c->can_call && (c->kind == "dm" || c->kind == "group")) order.push_back(CF_Call);
        order.push_back(CF_Messages);
        order.push_back(CF_Plus);
        order.push_back(CF_Input);
        order.push_back(CF_Kbd);
        order.push_back(CF_Emoji);
        order.push_back(CF_Send);
        int idx = 0;
        for (size_t i = 0; i < order.size(); ++i)
            if (order[i] == chat_focus_) idx = static_cast<int>(i);
        idx = (idx + dir + static_cast<int>(order.size())) % static_cast<int>(order.size());
        chat_focus_ = order[static_cast<size_t>(idx)];
        if (chat_focus_ != CF_Messages && chat_focus_ != CF_Back && chat_focus_ != CF_Call)
            last_chat_focus_ = chat_focus_;
    }

    void press_chat(uint32_t press) {
        Conversation* c = current_conv();
        bool has_call_btn = c && c->can_call && (c->kind == "dm" || c->kind == "group");

        if (press == PRESS_FIRST) {
            if (emojis_.count() > 0) {
                picker_open_ = true;
                picker_sel_ = std::min(picker_sel_, static_cast<int>(emojis_.count()) - 1);
                dirty_ = true;
            } else {
                flash("No emoji available.", 0);
            }
            return;
        }
        if (press == PRESS_SECOND) {
            // Y: send the typed draft immediately when there is one (closing any OSK); only when
            // the draft is empty does it act as the call shortcut in a DM/group. Server text
            // channels ignore an empty-draft Y (no misleading call error).
            std::string t = c ? trim_copy(drafts_[c->id]) : std::string();
            if (!t.empty()) {
                osk_open_ = false;
                picker_open_ = false;
                send_draft();
                return;
            }
            if (c && (c->kind == "dm" || c->kind == "group")) start_call_for_current();
            return;
        }

        if (chat_focus_ == CF_Messages) {
            clamp_chat_selection();
            int nmsg = c ? static_cast<int>(c->messages.size()) : 0;
            if (press == PRESS_UP || press == PRESS_LEFT) {
                if (nmsg <= 0) {
                    chat_focus_ = has_call_btn ? CF_Call : CF_Back;
                    return;
                }
                clamp_chat_selection();
                if (chat_msg_sel_ < 0) chat_msg_sel_ = nmsg - 1;
                if (chat_msg_sel_ > 0) {
                    --chat_msg_sel_;
                    ensure_message_visible(chat_msg_sel_);
                } else if (c && c->has_more) {
                    // At the oldest loaded message with older history available: request it and
                    // stay in the message list on this message; newly loaded older messages are
                    // prepended and the selection index is shifted to keep this message selected
                    // so pressing UP again continues into the older page.
                    request_history();
                    ensure_message_visible(chat_msg_sel_);
                } else {
                    // No more older history: move to the top bar (same path to the call bar).
                    chat_msg_sel_ = -1;
                    chat_focus_ = has_call_btn ? CF_Call : CF_Back;
                }
                dirty_ = true;
                return;
            }
            if (press == PRESS_DOWN || press == PRESS_RIGHT) {
                if (nmsg <= 0) {
                    chat_msg_sel_ = -1;
                    chat_focus_ = last_chat_focus_;
                    return;
                }
                clamp_chat_selection();
                if (chat_msg_sel_ < 0) chat_msg_sel_ = 0;
                if (chat_msg_sel_ + 1 < nmsg) {
                    ++chat_msg_sel_;
                    ensure_message_visible(chat_msg_sel_);
                } else {
                    chat_msg_sel_ = -1;
                    chat_focus_ = last_chat_focus_;
                }
                dirty_ = true;
                return;
            }
            if (press == PRESS_BACK) {
                chat_msg_sel_ = -1;
                chat_focus_ = last_chat_focus_;
            } else if (press == PRESS_ACCEPT) {
                if (chat_msg_sel_ >= 0 && chat_msg_sel_ < nmsg) {
                    msg_actions_open_ = true;
                    msg_action_sel_ = 0;
                } else {
                    chat_focus_ = last_chat_focus_;
                }
            }
            return;
        }

        if (chat_focus_ == CF_Back || chat_focus_ == CF_Call) {
            if (press == PRESS_UP) {
                if (callbar_visible()) {
                    callbar_focus_ = 0;
                    return;
                }
            } else if (press == PRESS_DOWN) {
                chat_focus_ = CF_Messages;
                last_chat_focus_ = CF_Messages;
                if (c && !c->messages.empty()) {
                    chat_msg_sel_ = 0;
                    c->scroll_bottom = chat_max_scroll(*c);
                    ensure_message_visible(chat_msg_sel_);
                }
                return;
            } else if (press == PRESS_LEFT || press == PRESS_RIGHT) {
                if (chat_focus_ == CF_Back) {
                    if (has_call_btn) chat_focus_ = CF_Call;
                } else {
                    chat_focus_ = CF_Back;
                }
                return;
            } else if (press == PRESS_ACCEPT) {
                if (chat_focus_ == CF_Back) leave_chat();
                else start_call_for_current();
                return;
            } else if (press == PRESS_BACK) {
                leave_chat();
                return;
            }
            return;
        }

        // Composer items: [Plus, Input, Kbd, Emoji, Send]
        static const int kBar[] = {CF_Plus, CF_Input, CF_Kbd, CF_Emoji, CF_Send};
        int bar_idx = 1;
        for (int i = 0; i < 5; ++i)
            if (kBar[i] == chat_focus_) bar_idx = i;

        if (press == PRESS_LEFT) {
            if (bar_idx == 0) {
                chat_focus_ = CF_Send;
            } else {
                chat_focus_ = kBar[bar_idx - 1];
            }
            last_chat_focus_ = chat_focus_;
            return;
        }
        if (press == PRESS_RIGHT) {
            chat_focus_ = kBar[(bar_idx + 1) % 5];
            last_chat_focus_ = chat_focus_;
            return;
        }
        if (press == PRESS_UP) {
            last_chat_focus_ = chat_focus_;
            chat_focus_ = CF_Messages;
            if (c && !c->messages.empty()) {
                chat_msg_sel_ = static_cast<int>(c->messages.size()) - 1;
                ensure_message_visible(chat_msg_sel_);
            }
            return;
        }
        if (press == PRESS_BACK) {
            if (c && !c->reply_id.empty()) {
                cancel_reply();
                return;
            }
            leave_chat();
            return;
        }
        if (press == PRESS_ACCEPT) {
            switch (chat_focus_) {
                case CF_Plus:
                    if (c && !c->id.empty()) {
                        emit_attach_open(c->id);
                        flash("Opening PC page — pick a photo or GIF to send.", 0);
                    } else {
                        flash("Attachments aren't supported in Vicord yet.", 0);
                    }
                    break;
                case CF_Input: {
                    std::string t = c ? trim_copy(drafts_[c->id]) : std::string();
                    if (t.empty()) open_osk(); else send_draft();
                    break;
                }
                case CF_Kbd:
                    if (osk_open_) osk_open_ = false; else open_osk();
                    break;
                case CF_Emoji:
                    open_picker_insert();
                    break;
                case CF_Send:
                    send_draft();
                    break;
                default:
                    break;
            }
        }
    }

    // -----------------------------------------------------------------------
    // Input: real keyboard
    // -----------------------------------------------------------------------
    bool wants_text() const {
        if (screen_ == Screen::Chat && !picker_open_ && !msg_actions_open_ && !forward_open_ &&
            !incoming_visible() && callbar_focus_ < 0)
            return true;
        if (screen_ == Screen::SignIn && (signin_sel_ == 1 || osk_open_)) return true;
        return false;
    }

    void on_text(const std::string& utf8) {
        if (!wants_text()) return;
        if (screen_ == Screen::Chat) {
            std::string& d = drafts_[current_conv_id_];
            for (char ch : utf8) {
                if (ch == '\r') continue;
                if (ch == '\n') {
                    d.push_back(' ');
                } else if (static_cast<unsigned char>(ch) >= 0x20 || static_cast<unsigned char>(ch) >= 0x80) {
                    d.push_back(ch);
                }
            }
            flush_focus_for_send();
            dirty_ = true;
        } else if (screen_ == Screen::SignIn) {
            for (char ch : utf8) {
                unsigned char u = static_cast<unsigned char>(ch);
                if (u == ' ' || u == '\t' || u == '\r' || u == '\n') continue;
                if (u < 0x20) continue;
                token_.push_back(ch);
            }
            dirty_ = true;
        }
    }

    bool on_edit_key(uint8_t vk, uint16_t repeats, uint8_t modifiers, int64_t now_ms) {
        (void)repeats;
        (void)modifiers;
        now_ms_ = now_ms;
        const bool is_arrow = vk == 0x25 || vk == 0x26 || vk == 0x27 || vk == 0x28;
        if (vk == 0x1B) {
            // Esc always closes transient overlays, even when they suppress text input.
            if (msg_actions_open_) {
                msg_actions_open_ = false;
                dirty_ = true;
                return true;
            }
            if (forward_open_) {
                forward_open_ = false;
                forward_msg_id_.clear();
                dirty_ = true;
                return true;
            }
            if (osk_open_) {
                osk_open_ = false;
                dirty_ = true;
                return true;
            }
            if (picker_open_) {
                picker_open_ = false;
                picker_mode_ = PickerMode::Insert;
                picker_tab_ = 0;
                react_msg_id_.clear();
                dirty_ = true;
                return true;
            }
        }
        if (!wants_text()) return false;

        if (is_arrow) {
            if (!osk_open_) return false;
            if (vk == 0x26) osk_move(-1, 0);
            else if (vk == 0x28) osk_move(1, 0);
            else if (vk == 0x25) osk_move(0, -1);
            else if (vk == 0x27) osk_move(0, 1);
            return true;
        }
        if (vk == 0x0D) {  // Enter
            if (screen_ == Screen::Chat) {
                Conversation* c = current_conv();
                std::string t = c ? trim_copy(drafts_[c->id]) : std::string();
                if (!t.empty()) {
                    send_draft();
                } else {
                    if (osk_open_) osk_open_ = false; else open_osk();
                    dirty_ = true;
                }
                return true;
            }
            if (screen_ == Screen::SignIn) {
                if (!trim_copy(token_).empty()) {
                    submit_token();
                } else {
                    if (osk_open_) osk_open_ = false; else open_osk();
                    dirty_ = true;
                }
                return true;
            }
            return false;
        }
        if (vk == 0x08 || vk == 0x2E) {  // Backspace / Delete
            if (screen_ == Screen::Chat) {
                pop_last_codepoint(drafts_[current_conv_id_]);
            } else {
                pop_last_codepoint(token_);
            }
            dirty_ = true;
            return true;
        }
        if (vk == 0x1B) {  // Esc
            if (osk_open_) {
                osk_open_ = false;
                dirty_ = true;
                return true;
            }
            if (picker_open_) {
                picker_open_ = false;
                picker_mode_ = PickerMode::Insert;
                picker_tab_ = 0;
                react_msg_id_.clear();
                dirty_ = true;
                return true;
            }
            if (screen_ == Screen::Chat) {
                Conversation* c = current_conv();
                if (c && !c->reply_id.empty()) {
                    cancel_reply();
                    return true;
                }
                leave_chat();
                return true;
            }
            if (screen_ == Screen::SignIn) {
                if (signin_sel_ == 1) signin_sel_ = 0;
                dirty_ = true;
                return true;
            }
            return false;
        }
        if (vk == 0x09) {  // Tab
            if (screen_ == Screen::Chat) {
                if (osk_open_) return false;
                cycle_chat_focus(1);
                dirty_ = true;
                return true;
            }
            if (screen_ == Screen::SignIn) {
                signin_sel_ = (signin_sel_ + 1) % signin_item_count();
                dirty_ = true;
                return true;
            }
            return false;
        }
        return false;
    }

    // -----------------------------------------------------------------------
    // Rendering helpers
    // -----------------------------------------------------------------------
    static float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

    std::string pretty_status(const std::string& s) const {
        if (s == "online" || s == "idle" || s == "dnd" || s == "offline" || s == "streaming" ||
            s == "invisible")
            return status_label(s);
        return s;
    }

    Color color_for(const std::string& name, int color_int) const {
        if (color_int != 0) {
            Color c{static_cast<uint8_t>((color_int >> 16) & 0xFF),
                    static_cast<uint8_t>((color_int >> 8) & 0xFF),
                    static_cast<uint8_t>(color_int & 0xFF), 255};
            if (static_cast<int>(c.r) + c.g + c.b >= 96) return c;
            return C_BLURPLE;
        }
        static const Color pal[8] = {rgb(88, 101, 242), rgb(35, 165, 90),  rgb(240, 178, 50),
                                     rgb(235, 69, 158),  rgb(242, 63, 67),  rgb(26, 188, 156),
                                     rgb(230, 126, 34),  rgb(155, 89, 182)};
        uint32_t h = 2166136261u;
        for (unsigned char ch : name) {
            h ^= ch;
            h *= 16777619u;
        }
        return pal[h % 8];
    }

    const Image* image_for(uint32_t id) {
        if (id == 0) return nullptr;
        const Image* im = cache_.get(id);
        if (!im && requested_images_.insert(id).second) emit_image_need(id);
        return im;
    }

    void draw_icon(const std::string& name, float cx, float cy, float size, Color color,
                   float opacity = 1.0f, const ClipRect* clip = nullptr) {
        const Image* ic = atlas_.icon(name);
        if (!ic) return;
        blit_image_tinted(canvas_, *ic, cx - size * 0.5f, cy - size * 0.5f, size, size, color, opacity, clip);
    }

    void draw_status_dot(float cx, float cy, float r, const std::string& status, Color ring) {
        fill_circle(canvas_, cx, cy, r + 2.6f, ring);
        Color c = status_color(status);
        fill_circle(canvas_, cx, cy, r, c);
        if (status == "dnd") {
            fill_rounded(canvas_, cx - r * 0.52f * SCREEN_SQUEEZE, cy - r * 0.17f,
                         r * 1.04f * SCREEN_SQUEEZE, r * 0.34f, r * 0.17f, rgb(255, 255, 255));
        } else if (status == "idle") {
            fill_circle(canvas_, cx + r * 0.40f * SCREEN_SQUEEZE, cy - r * 0.30f, r * 0.80f, ring);
        }
    }

    void draw_avatar(float cx, float cy, float r, uint32_t img_id, const std::string& name, int color_int,
                     const std::string& status = std::string(), bool show_status = false,
                     Color ring = C_BASE, const ClipRect* clip = nullptr) {
        const Image* im = image_for(img_id);
        if (im) {
            blit_image(canvas_, *im, cx - r * SCREEN_SQUEEZE, cy - r, 2.0f * r * SCREEN_SQUEEZE,
                       2.0f * r, r, 1.0f, clip);
        } else {
            Color c = color_for(name, color_int);
            fill_circle(canvas_, cx, cy, r, c);
            std::string init = utf8_upper_first(name);
            float fs = r * 0.92f;
            float w = tr_.width(TextRenderer::BOLD, fs, init);
            tr_.draw(canvas_, TextRenderer::BOLD, fs, init, cx - w * 0.5f, cy + fs * 0.35f,
                     rgb(255, 255, 255));
        }
        if (show_status) {
            float dx = r * SCREEN_SQUEEZE * 0.72f;
            float dy = r * 0.72f;
            float dr = std::max(5.0f, r * 0.30f);
            draw_status_dot(cx + dx, cy + dy, dr, status, ring);
        }
    }

    void draw_group_circle(float cx, float cy, float r, uint32_t img_id, const std::string& name,
                           int color_int) {
        const Image* im = image_for(img_id);
        if (im) {
            blit_image(canvas_, *im, cx - r * SCREEN_SQUEEZE, cy - r, 2.0f * r * SCREEN_SQUEEZE,
                       2.0f * r, r, 1.0f);
            return;
        }
        fill_circle(canvas_, cx, cy, r, color_for(name, color_int));
        draw_icon("users", cx, cy, r * 1.28f, rgb(255, 255, 255));
    }

    void draw_squircle(float x, float y, float size, float radius, uint32_t img_id,
                       const std::string& name, int color_int) {
        const Image* im = image_for(img_id);
        if (im) {
            blit_image(canvas_, *im, x, y, size, size, radius);
            return;
        }
        fill_rounded(canvas_, x, y, size, size, radius, color_for(name, color_int));
        std::string init = utf8_upper_first(name);
        float fs = size * 0.36f;
        float w = tr_.width(TextRenderer::BOLD, fs, init);
        tr_.draw(canvas_, TextRenderer::BOLD, fs, init, x + size * 0.5f - w * 0.5f,
                 y + size * 0.5f + fs * 0.36f, rgb(255, 255, 255));
    }

    void draw_logo(float cx, float cy, float size) {
        if (!app_icon_.rgba.empty()) {
            blit_image(canvas_, app_icon_, cx - size * 0.5f, cy - size * 0.5f, size, size, -1.0f);
        } else {
            fill_circle(canvas_, cx, cy, size * 0.5f, C_BLURPLE);
        }
    }

    void draw_scrollbar(float top, float bottom, int scroll, int total, int view) {
        if (total <= view) return;
        float track_h = bottom - top - 8.0f;
        float thumb_h = std::max(28.0f, track_h * static_cast<float>(view) / static_cast<float>(total));
        int max_scroll = total - view;
        float t = max_scroll > 0 ? static_cast<float>(scroll) / static_cast<float>(max_scroll) : 0.0f;
        float y = top + 4.0f + (track_h - thumb_h) * t;
        fill_rounded(canvas_, 504.0f, y, 3.0f, thumb_h, 1.5f, rgb(255, 255, 255, 40));
    }

    // ---- custom emoji / reaction helpers ----
    bool draw_unicode_emoji_at(const std::string& seq, float x, float y, float size) {
        std::vector<uint32_t> cps = decode_utf8(seq);
        if (cps.empty()) return false;
        std::string key = normalize_emoji_key(cps, 0, cps.size());
        const Image* im = emojis_.lookup_key(key);
        if (!im) return false;
        blit_image(canvas_, *im, x, y, size, size, -1.0f);
        return true;
    }

    bool draw_custom_emoji_image_at(uint32_t image, const std::string& id, const std::string& name,
                                    float x, float y, float size,
                                    const ClipRect* clip = nullptr) {
        uint32_t img = image;
        std::string nm = name;
        if (!id.empty()) {
            auto it = custom_emoji_index_.find(id);
            if (it != custom_emoji_index_.end()) {
                if (img == 0) img = it->second.image;
                if (nm.empty()) nm = it->second.name;
            }
        }
        (void)nm;
        if (img == 0) return false;
        const Image* im = image_for(img);
        if (!im) return false;
        blit_image(canvas_, *im, x, y, size, size, -1.0f, 1.0f, clip);
        return true;
    }

    void draw_reactions(const Message& m, float x, float top) {
        if (m.reactions.empty()) return;
        const int kMaxChips = 4;
        float xcur = x;
        int shown = 0;
        for (const auto& r : m.reactions) {
            if (shown >= kMaxChips) break;
            std::string cnt = std::to_string(std::max(1, r.count));
            float cw = tr_.width(TextRenderer::BOLD, 13.5f, cnt);
            float w = 7.0f + 18.0f + 5.0f + cw + 9.0f;
            if (xcur + w > x + CHAT_TEXT_W) break;
            fill_rounded(canvas_, xcur, top, w, 24.0f, 12.0f, r.me ? C_MENTION_BG : C_ELEV);
            if (r.me) outline_rounded(canvas_, xcur, top, w, 24.0f, 12.0f, 1.2f, C_BLURPLE);
            bool drawn = false;
            if (!r.emoji_id.empty()) {
                drawn = draw_custom_emoji_image_at(r.image, r.emoji_id, r.emoji_name, xcur + 7.0f,
                                                   top + 3.0f, 18.0f);
            } else {
                drawn = draw_unicode_emoji_at(r.emoji_name, xcur + 7.0f, top + 3.0f, 18.0f);
            }
            if (!drawn) {
                std::string fb = !r.emoji_id.empty()
                                     ? (r.emoji_name.empty() ? "?" : ":" + r.emoji_name + ":")
                                     : (r.emoji_name.empty() ? "?" : r.emoji_name);
                fb = tr_.ellipsize(TextRenderer::REGULAR, 11.5f, fb, 16.0f);
                tr_.draw(canvas_, TextRenderer::REGULAR, 11.5f, fb, xcur + 6.0f, top + 16.5f, C_MUTED);
            }
            tr_.draw(canvas_, TextRenderer::BOLD, 13.5f, cnt, xcur + 7.0f + 18.0f + 5.0f, top + 17.0f,
                     r.me ? C_MENTION_TEXT : C_BODY);
            xcur += w + 6.0f;
            ++shown;
        }
        if (shown < static_cast<int>(m.reactions.size())) {
            std::string more = "+" + std::to_string(m.reactions.size() - shown);
            tr_.draw(canvas_, TextRenderer::MEDIUM, 13.5f, more, xcur + 2.0f, top + 17.0f, C_MUTED);
        }
    }

    void draw_forwarded_label(const Message& m, float x, float top) {
        std::string s = "Forwarded";
        if (!m.forwarded_from.empty()) s += " from " + m.forwarded_from;
        if (atlas_.has("arrow-right")) draw_icon("arrow-right", x + 7.0f, top + 10.0f, 15.0f, C_FAINT);
        tr_.draw(canvas_, TextRenderer::MEDIUM, 13.5f,
                 tr_.ellipsize(TextRenderer::MEDIUM, 13.5f, s, CHAT_TEXT_W - 20.0f), x + 20.0f,
                 top + 15.0f, C_FAINT);
    }

    // ---- rich text drawing ----
    void draw_rich(const std::vector<RichRow>& rows, float x, float y, int clip_y0, int clip_y1,
                   Color base_color, const std::vector<Message::MediaItem>* media = nullptr) {
        for (const RichRow& row : rows) {
            float top = y + row.top;
            float bottom = top + row.h;
            if (bottom < clip_y0 - 2 || top > clip_y1 + 2) continue;
            if (row.kind == RichRow::Line) {
                if (row.blank) continue;
                float base = top + 20.5f;
                for (size_t i = 0; i < row.items.size(); ++i) {
                    const RichItem& it = row.items[i];
                    if (it.emoji) continue;
                    if (it.flags & RF_MENTION) {
                        fill_rounded(canvas_, x + it.x - 4.0f, top + 0.5f, it.w + 8.0f, 25.0f, 6.0f,
                                     C_MENTION_BG);
                    } else if (it.flags & RF_CODE) {
                        float sx = x + it.x;
                        float sw = it.w;
                        size_t j = i;
                        while (j + 1 < row.items.size()) {
                            const RichItem& nx = row.items[j + 1];
                            if (nx.emoji || !(nx.flags & RF_CODE)) break;
                            float gap = (x + nx.x) - (sx + sw);
                            if (gap > 4.0f) break;
                            sw = (x + nx.x + nx.w) - sx;
                            ++j;
                        }
                        fill_rounded(canvas_, sx - 3.0f, top + 0.5f, sw + 6.0f, 25.0f, 6.0f,
                                     rgb(30, 31, 35));
                    } else if (it.flags & RF_SPOILER) {
                        fill_rounded(canvas_, x + it.x - 1.0f, top + 1.5f, it.w + 2.0f, 23.0f, 4.0f,
                                     rgb(60, 63, 70));
                    }
                }
                for (const RichItem& it : row.items) {
                    float ix = x + it.x;
                    if (it.emoji) {
                        if (it.custom_emoji) {
                            if (!draw_custom_emoji_image_at(0, it.custom_id, it.custom_name, ix,
                                                             top + 1.0f, EMOJI_SIZE)) {
                                tr_.draw(canvas_, TextRenderer::REGULAR, 16.0f,
                                         ":" + it.custom_name + ":", ix, top + 18.0f, C_MUTED,
                                         clip_y0, clip_y1);
                            }
                        } else {
                            const Image* im = emojis_.lookup_key(it.key);
                            if (im) {
                                blit_image(canvas_, *im, ix, top + 1.0f, EMOJI_SIZE, EMOJI_SIZE, -1.0f);
                            }
                        }
                        continue;
                    }
                    uint8_t f = it.flags;
                    int font = token_font(f);
                    float size = token_size(f);
                    Color col = base_color;
                    if (f & RF_MENTION) col = C_MENTION_TEXT;
                    else if (f & RF_LINK) col = C_LINK;
                    else if (f & RF_CODE) col = rgb(227, 229, 232);
                    else if (f & RF_BOLD) col = rgb(242, 243, 245);
                    if (f & RF_SPOILER) col = rgb(30, 31, 35);
                    float bl = base;
                    if (f & RF_CODE) bl = top + 20.0f;
                    float skew = (f & RF_ITALIC) ? 0.20f : 0.0f;
                    tr_.draw(canvas_, font, size, it.text, ix, bl, col, clip_y0, clip_y1, 0, SCREEN_W,
                             skew);
                    if (f & RF_UNDERLINE) {
                        fill_rounded(canvas_, ix, bl + 2.6f, it.w, 1.6f, 0.8f, col);
                    }
                    if (f & RF_STRIKE) {
                        fill_rounded(canvas_, ix, bl - 7.0f, it.w, 1.8f, 0.9f, col);
                    }
                    if (f & RF_LINK) {
                        fill_rounded(canvas_, ix, bl + 2.6f, it.w, 1.4f, 0.7f, col);
                    }
                }
            } else if (row.kind == RichRow::Code) {
                fill_rounded(canvas_, x, top + 2.0f, row.code_w, row.h - 4.0f, 10.0f, rgb(17, 18, 21));
                outline_rounded(canvas_, x, top + 2.0f, row.code_w, row.h - 4.0f, 10.0f, 1.0f,
                                rgb(46, 48, 56));
                for (size_t i = 0; i < row.code_lines.size(); ++i) {
                    float bl = top + 11.0f + static_cast<float>(i + 1) * 20.0f - 5.0f;
                    tr_.draw(canvas_, TextRenderer::MEDIUM, 16.5f, row.code_lines[i], x + 13.0f, bl,
                             rgb(219, 222, 225), clip_y0, clip_y1, static_cast<int>(x) + 2,
                             static_cast<int>(x + row.code_w) - 2);
                }
            } else if (row.kind == RichRow::Attach) {
                std::string nm = row.attach;
                if (nm.size() >= 2 && nm.front() == '[' && nm.back() == ']')
                    nm = nm.substr(1, nm.size() - 2);
                float tw = tr_.width(TextRenderer::MEDIUM, 17.5f, row.attach);
                float bw = std::min<float>(CHAT_TEXT_W, 48.0f + tw);
                float by = top + 4.0f;
                fill_rounded(canvas_, x, by, bw, 34.0f, 10.0f, rgb(255, 255, 255, 13));
                outline_rounded(canvas_, x, by, bw, 34.0f, 10.0f, 1.0f, rgb(255, 255, 255, 24));
                const char* icon = "file";
                if (nm.find("image") != std::string::npos) icon = "file-image";
                else if (nm.find("video") != std::string::npos) icon = "file-video";
                else if (nm.find("audio") != std::string::npos) icon = "file-audio";
                else if (nm.find("code") != std::string::npos) icon = "file-code";
                draw_icon(icon, x + 22.0f, by + 17.0f, 22.0f, C_MUTED);
                tr_.draw(canvas_, TextRenderer::MEDIUM, 17.5f, row.attach, x + 38.0f, by + 22.5f,
                         rgb(181, 186, 193), clip_y0, clip_y1, static_cast<int>(x) + 32,
                         static_cast<int>(x + bw) - 2);
            } else if (row.kind == RichRow::Media) {
                const Message::MediaItem* mi = nullptr;
                if (media && row.media_index >= 0 &&
                    static_cast<size_t>(row.media_index) < media->size()) {
                    mi = &(*media)[static_cast<size_t>(row.media_index)];
                }
                const uint32_t media_id = mi ? mi->image : 0;
                const bool is_gif = mi && mi->gif;
                const float bx = x;
                const float by = top + 2.0f;
                const float bw = row.media_w;
                const float bh = row.media_h;
                if (bw <= 0.0f || bh <= 0.0f) continue;
                ClipRect clip;
                clip.x0 = static_cast<int>(x);
                clip.y0 = clip_y0;
                clip.x1 = static_cast<int>(x + CHAT_TEXT_W);
                clip.y1 = clip_y1;
                auto blit_fitted = [&](const Image& img) {
                    if (!img.valid()) return;
                    const float img_ar =
                        static_cast<float>(img.width) / static_cast<float>(img.height);
                    const float box_ar = bw / bh;
                    float dw = bw;
                    float dh = bh;
                    if (img_ar > box_ar) dh = bw / img_ar;
                    else dw = bh * img_ar;
                    const float dx = bx + (bw - dw) * 0.5f;
                    const float dy = by + (bh - dh) * 0.5f;
                    blit_image(canvas_, img, dx, dy, dw, dh, 12.0f, 1.0f, &clip);
                };
                // Dark rounded backing card (also letterboxes aspect-mismatched images).
                fill_rounded(canvas_, bx, by, bw, bh, 12.0f, rgb(17, 18, 21));
                const AnimEntry* anim = media_id ? touch_animation(media_id) : nullptr;
                if (anim && !anim->frames.empty()) {
                    int64_t total = 0;
                    for (size_t i = 0; i < anim->frames.size(); ++i) {
                        const uint16_t d = i < anim->durations.size() ? anim->durations[i] : 0;
                        total += d > 0 ? d : 100;
                    }
                    int64_t t = total > 0 ? now_ms_ % total : 0;
                    if (t < 0) t += total;
                    size_t frame_idx = 0;
                    int64_t acc = 0;
                    for (size_t i = 0; i < anim->frames.size(); ++i) {
                        const uint16_t d = i < anim->durations.size() ? anim->durations[i] : 0;
                        acc += d > 0 ? d : 100;
                        frame_idx = i;
                        if (t < acc) break;
                    }
                    blit_fitted(anim->frames[frame_idx]);
                } else {
                    const Image* im = image_for(media_id);
                    if (im) {
                        blit_fitted(*im);
                    } else {
                        fill_rounded(canvas_, bx, by, bw, bh, 12.0f, rgb(30, 31, 35));
                        outline_rounded(canvas_, bx, by, bw, bh, 12.0f, 1.0f,
                                        rgb(255, 255, 255, 24));
                        const char* label = is_gif ? "GIF" : "Photo";
                        const char* icon_name = nullptr;
                        if (is_gif) {
                            if (atlas_.has("film-strip")) icon_name = "film-strip";
                            else if (atlas_.has("image")) icon_name = "image";
                        } else if (atlas_.has("image")) {
                            icon_name = "image";
                        }
                        const float cx = bx + bw * 0.5f;
                        const float cy = by + bh * 0.5f;
                        const float lw = tr_.width(TextRenderer::MEDIUM, 16.0f, label);
                        const int tx0 = static_cast<int>(bx);
                        const int tx1 = static_cast<int>(bx + bw);
                        if (icon_name) {
                            draw_icon(icon_name, cx, cy - 14.0f, 28.0f, C_MUTED, 1.0f, &clip);
                            tr_.draw(canvas_, TextRenderer::MEDIUM, 16.0f, label, cx - lw * 0.5f,
                                     cy + 20.0f, C_MUTED, clip_y0, clip_y1, tx0, tx1);
                        } else {
                            tr_.draw(canvas_, TextRenderer::MEDIUM, 16.0f, label, cx - lw * 0.5f,
                                     cy + 5.5f, C_MUTED, clip_y0, clip_y1, tx0, tx1);
                        }
                    }
                }
            }
        }
    }

    void draw_reply_ref(const Message& m, float x, float top) {
        std::string author = m.reply;
        if (author.empty()) author = m.reply_deleted ? "Deleted message" : "a message";
        fill_rounded(canvas_, x - 12.0f, top + 4.0f, 2.6f, 20.0f, 1.3f, rgb(78, 80, 88));
        float r = 8.0f;
        float cx = x + 10.0f, cy = top + 13.0f;
        fill_circle(canvas_, cx, cy, r, color_for(author, 0));
        std::string init = utf8_upper_first(author);
        float fs = 10.0f;
        float iw = tr_.width(TextRenderer::BOLD, fs, init);
        tr_.draw(canvas_, TextRenderer::BOLD, fs, init, cx - iw * 0.5f, cy + 3.6f,
                 rgb(255, 255, 255));
        std::string s = "Replying to " + author;
        if (!m.reply_deleted && !m.reply_text.empty()) s += ": " + m.reply_text;
        s = tr_.ellipsize(TextRenderer::REGULAR, 15.5f, s, CHAT_TEXT_W - 28.0f);
        tr_.draw(canvas_, TextRenderer::REGULAR, 15.5f, s, x + 24.0f, top + 19.0f, C_MUTED);
    }

    // ---- inline field text (draft / token) with Twemoji support and tail clipping ----
    struct FieldPiece {
        bool emoji = false;
        bool custom = false;
        std::string text;
        std::string key;
        std::string custom_id;
        std::string custom_name;
        bool custom_animated = false;
        float w = 0.0f;
    };

    std::vector<FieldPiece> field_pieces(const std::string& text, float size,
                                         int font = TextRenderer::REGULAR) {
        std::vector<FieldPiece> out;
        std::string run;
        auto flush = [&]() {
            if (run.empty()) return;
            FieldPiece p;
            p.text = run;
            p.w = tr_.width(font, size, run);
            out.push_back(p);
            run.clear();
        };
        auto add_segment = [&](const std::string& seg) {
            std::vector<uint32_t> cps = decode_utf8(seg);
            size_t i = 0;
            while (i < cps.size()) {
                uint32_t cp = cps[i];
                if (is_emoji_candidate(cp)) {
                    size_t consumed = 0;
                    const Image* img = emojis_.lookup_cluster(cps, i, consumed);
                    if (img && consumed > 0) {
                        flush();
                        FieldPiece p;
                        p.emoji = true;
                        p.key = normalize_emoji_key(cps, i, i + consumed);
                        p.w = size + 1.0f;
                        out.push_back(std::move(p));
                        i += consumed;
                        continue;
                    }
                    if (consumed > 1) {
                        for (size_t k = 0; k < consumed; ++k) run += encode_utf8(cps[i + k]);
                        i += consumed;
                        continue;
                    }
                }
                run += encode_utf8(cp);
                ++i;
            }
            flush();
        };
        size_t pos = 0;
        while (pos < text.size()) {
            size_t tag_start = std::string::npos, tag_end = 0;
            std::string id, name;
            bool anim = false;
            for (size_t k = pos; k < text.size(); ++k) {
                if (text[k] != '<') continue;
                size_t te = 0;
                std::string tid, tname;
                bool tanim = false;
                if (parse_custom_tag_at(text, k, text.size(), te, tid, tname, tanim)) {
                    tag_start = k;
                    tag_end = te;
                    id = tid;
                    name = tname;
                    anim = tanim;
                    break;
                }
            }
            if (tag_start == std::string::npos) {
                add_segment(text.substr(pos));
                break;
            }
            if (tag_start > pos) add_segment(text.substr(pos, tag_start - pos));
            FieldPiece p;
            p.custom = true;
            p.custom_id = id;
            p.custom_name = name;
            p.custom_animated = anim;
            p.w = size + 1.0f;
            out.push_back(std::move(p));
            pos = tag_end;
        }
        return out;
    }

    // Draws a custom-emoji FieldPiece at (x, baseline); returns true (falls back to :name: text
    // when the image has not arrived / is unknown).
    bool draw_custom_field_piece(const FieldPiece& p, float x, float baseline, float size,
                                 const ClipRect& clip, int font, Color color) {
        if (draw_custom_emoji_image_at(0, p.custom_id, p.custom_name, x, baseline - size * 0.88f,
                                       size, &clip)) {
            return true;
        }
        std::string fb = ":" + p.custom_name + ":";
        tr_.draw(canvas_, font, size * 0.82f, fb, x, baseline - 1.0f, C_MUTED, clip.y0, clip.y1,
                 clip.x0, clip.x1);
        (void)color;
        return true;
    }

    // Draws text left aligned, or shifted to show the tail when wider than max_w. Returns the x
    // coordinate just after the last drawn piece.
    float draw_inline_field(const std::string& text, float x, float baseline, float max_w, float size,
                            Color color) {
        auto pieces = field_pieces(text, size);
        float total = 0.0f;
        for (const auto& p : pieces) total += p.w;
        size_t start = 0;
        if (total > max_w) {
            float rem = total;
            while (start < pieces.size() && rem > max_w - 2.0f) {
                if (pieces[start].emoji) {
                    rem -= pieces[start].w;
                    ++start;
                } else {
                    if (rem - pieces[start].w >= max_w - 2.0f) {
                        rem -= pieces[start].w;
                        ++start;
                    } else {
                        std::vector<uint32_t> cps = decode_utf8(pieces[start].text);
                        size_t k = 0;
                        float cur = pieces[start].w;
                        while (k < cps.size() && cur > max_w - 2.0f) {
                            std::string rest;
                            for (size_t q = k + 1; q < cps.size(); ++q) rest += encode_utf8(cps[q]);
                            cur = tr_.width(TextRenderer::REGULAR, size, rest);
                            ++k;
                        }
                        std::string rest;
                        for (size_t q = k; q < cps.size(); ++q) rest += encode_utf8(cps[q]);
                        pieces[start].text = rest;
                        pieces[start].w = cur;
                        break;
                    }
                }
            }
        }
        ClipRect clip{static_cast<int>(x), static_cast<int>(baseline - size * 1.25f),
                      static_cast<int>(x + max_w + 1.0f), static_cast<int>(baseline + size * 0.7f)};
        float pen = x;
        for (size_t i = start; i < pieces.size(); ++i) {
            const FieldPiece& p = pieces[i];
            if (p.custom) {
                draw_custom_field_piece(p, pen, baseline, size, clip, TextRenderer::REGULAR, color);
                pen += p.w;
            } else if (p.emoji) {
                const Image* im = emojis_.lookup_key(p.key);
                if (im) {
                    blit_image(canvas_, *im, pen, baseline - size * 0.88f, size + 1.0f, size + 1.0f,
                               -1.0f, 1.0f, &clip);
                }
                pen += p.w;
            } else {
                tr_.draw(canvas_, TextRenderer::REGULAR, size, p.text, pen, baseline, color, clip.y0,
                         clip.y1, clip.x0, clip.x1);
                pen += p.w;
            }
        }
        return pen;
    }

    // Draws inline text (Twemoji-aware) ellipsized with "..." at the end when wider than max_w.
    float draw_inline_ellipsis(const std::string& text, float x, float baseline, float max_w, float size,
                               int font, Color color, float skew = 0.0f) {
        auto pieces = field_pieces(text, size, font);
        float total = 0.0f;
        for (const auto& p : pieces) total += p.w;
        ClipRect clip{static_cast<int>(x), static_cast<int>(baseline - size * 1.25f),
                      static_cast<int>(x + max_w + 1.0f), static_cast<int>(baseline + size * 0.7f)};
        if (total <= max_w) {
            float pen = x;
            for (const auto& p : pieces) {
                if (p.custom) {
                    draw_custom_field_piece(p, pen, baseline, size, clip, font, color);
                    pen += p.w;
                } else if (p.emoji) {
                    const Image* im = emojis_.lookup_key(p.key);
                    if (im)
                        blit_image(canvas_, *im, pen, baseline - size * 0.88f, size + 1.0f, size + 1.0f,
                                   -1.0f, 1.0f, &clip);
                    pen += p.w;
                } else {
                    tr_.draw(canvas_, font, size, p.text, pen, baseline, color, clip.y0, clip.y1, clip.x0,
                             clip.x1, skew);
                    pen += p.w;
                }
            }
            return pen - x;
        }
        float dots_w = tr_.width(font, size, "...");
        float budget = std::max(0.0f, max_w - dots_w);
        float pen = x;
        float used = 0.0f;
        for (const auto& p : pieces) {
            if (used + p.w <= budget) {
                if (p.custom) {
                    draw_custom_field_piece(p, pen, baseline, size, clip, font, color);
                } else if (p.emoji) {
                    const Image* im = emojis_.lookup_key(p.key);
                    if (im)
                        blit_image(canvas_, *im, pen, baseline - size * 0.88f, size + 1.0f, size + 1.0f,
                                   -1.0f, 1.0f, &clip);
                } else {
                    tr_.draw(canvas_, font, size, p.text, pen, baseline, color, clip.y0, clip.y1, clip.x0,
                             clip.x1, skew);
                }
                pen += p.w;
                used += p.w;
                continue;
            }
            if (p.emoji || p.custom) break;
            // Fit as many leading codepoints of this text piece as possible.
            std::vector<uint32_t> cps = decode_utf8(p.text);
            std::string part;
            for (uint32_t cp : cps) {
                std::string next = part + encode_utf8(cp);
                if (used + tr_.width(font, size, next) > budget) break;
                part = next;
            }
            if (!part.empty()) {
                tr_.draw(canvas_, font, size, part, pen, baseline, color, clip.y0, clip.y1, clip.x0, clip.x1,
                         skew);
                pen += tr_.width(font, size, part);
            }
            break;
        }
        tr_.draw(canvas_, font, size, "...", pen, baseline, color, clip.y0, clip.y1, clip.x0, clip.x1, skew);
        return pen + dots_w - x;
    }

    bool focus_visible() const { return callbar_focus_ < 0 && !incoming_visible(); }

    // ---- server rail ----
    void draw_rail(int inset) {
        canvas_.fill(0, 0, RAIL_W, YOU_Y, C_BG);
        int total = static_cast<int>(servers_.size()) + 1;
        int vis = rail_visible_count();
        int max_scroll = std::max(0, total - vis);
        rail_scroll_ = std::max(0, std::min(rail_scroll_, max_scroll));
        const float x = 16.0f;
        for (int i = rail_scroll_; i < std::min(total, rail_scroll_ + vis); ++i) {
            float y = static_cast<float>(inset) + 22.0f +
                      static_cast<float>(i - rail_scroll_) * RAIL_PITCH;
            if (y + RAIL_ITEM > YOU_Y - 4.0f) break;
            bool selected = (rail_sel_ == i);
            bool focused = (home_col_ == 0 && rail_sel_ == i && focus_visible());
            if (i == 0) {
                fill_rounded(canvas_, x, y, RAIL_ITEM, RAIL_ITEM, 17.0f, selected ? C_BLURPLE : C_ELEV);
                draw_icon("chats", x + RAIL_ITEM * 0.5f, y + RAIL_ITEM * 0.5f, 31.0f,
                          selected ? rgb(255, 255, 255) : rgb(219, 222, 225));
            } else {
                const ServerRow& sv = servers_[static_cast<size_t>(i - 1)];
                draw_squircle(x, y, RAIL_ITEM, 17.0f, sv.icon, sv.name, sv.color);
                if (sv.mention > 0) {
                    std::string cnt = sv.mention > 99 ? "99+" : std::to_string(sv.mention);
                    float tw = tr_.width(TextRenderer::BOLD, 13.0f, cnt);
                    float bw = std::max(22.0f, tw + 12.0f);
                    float bx = x + RAIL_ITEM - bw * 0.5f;
                    float by = y + RAIL_ITEM - 15.0f;
                    fill_circle(canvas_, bx + bw * 0.5f, by + 11.0f, 11.0f, C_BG);
                    fill_rounded(canvas_, bx, by, bw, 22.0f, 11.0f, C_RED);
                    tr_.draw(canvas_, TextRenderer::BOLD, 13.0f, cnt, bx + bw * 0.5f - tw * 0.5f,
                             by + 15.5f, rgb(255, 255, 255));
                }
            }
            if (selected) {
                fill_rounded(canvas_, 2.0f, y + RAIL_ITEM * 0.5f - 17.0f, 5.0f, 34.0f, 2.5f,
                             rgb(255, 255, 255));
            } else if (i > 0 && servers_[static_cast<size_t>(i - 1)].unread > 0) {
                fill_rounded(canvas_, 3.0f, y + RAIL_ITEM * 0.5f - 8.0f, 4.0f, 16.0f, 2.0f,
                             rgb(255, 255, 255));
            }
            if (focused) {
                outline_rounded(canvas_, x - 2.5f, y - 2.5f, RAIL_ITEM + 5.0f, RAIL_ITEM + 5.0f, 19.5f,
                                2.4f, C_BLURPLE);
            }
            if (i > 0 && servers_[static_cast<size_t>(i - 1)].voice_active) {
                // Green speaker badge on the icon's top-right corner: this server has people in
                // voice (or the account is connected to one of its voice channels).
                float bx = x + RAIL_ITEM - 9.0f;
                float by = y + 9.0f;
                fill_circle(canvas_, bx, by, 12.4f, C_BG);
                fill_circle(canvas_, bx, by, 10.2f, C_GREEN);
                if (atlas_.icon("speaker-high")) {
                    draw_icon("speaker-high", bx, by, 19.0f, rgb(255, 255, 255));
                } else {
                    // Primitive fallback speaker glyph (only if the icon atlas is unavailable).
                    fill_rounded(canvas_, bx - 5.0f * SCREEN_SQUEEZE, by - 2.5f, 5.0f * SCREEN_SQUEEZE, 5.0f,
                                 1.2f, rgb(255, 255, 255));
                    fill_rounded(canvas_, bx - 1.5f * SCREEN_SQUEEZE, by - 4.5f, 4.5f * SCREEN_SQUEEZE, 9.0f,
                                 1.5f, rgb(255, 255, 255));
                }
            }
        }
    }

    // ---- You Bar (floating card at bottom: 378x58 at (96,938), avatar overlapping left) ----
    void draw_you_bar() {
        bool focused = (home_col_ == 2 && focus_visible());
        fill_rounded(canvas_, static_cast<float>(YOU_X), static_cast<float>(YOU_Y),
                     static_cast<float>(YOU_W), static_cast<float>(YOU_H), static_cast<float>(YOU_R),
                     focused ? rgb(35, 36, 41) : C_SURFACE);
        outline_rounded(canvas_, static_cast<float>(YOU_X), static_cast<float>(YOU_Y),
                        static_cast<float>(YOU_W), static_cast<float>(YOU_H), static_cast<float>(YOU_R),
                        focused ? 2.4f : 1.0f, focused ? C_BLURPLE : C_LINE);
        std::string name = !you_.display.empty() ? you_.display : (!you_.name.empty() ? you_.name : "You");
        std::string st = you_.status.empty() ? "offline" : you_.status;
        // Avatar overlaps the card's left edge (68px circle centred around x=65).
        fill_circle(canvas_, YOU_AV_CX, YOU_AV_CY, YOU_AV_R + 3.0f, C_BASE);
        draw_avatar(YOU_AV_CX, YOU_AV_CY, YOU_AV_R, you_.avatar, name, you_.color, st, true, C_SURFACE);
        float name_x = 118.0f;
        float name_max = 404.0f - name_x;
        tr_.draw(canvas_, TextRenderer::BOLD, FS_NAME, tr_.ellipsize(TextRenderer::BOLD, FS_NAME, name, name_max),
                 name_x, 966.0f, C_TEXT);
        tr_.draw(canvas_, TextRenderer::REGULAR, FS_SUB,
                 tr_.ellipsize(TextRenderer::REGULAR, FS_SUB, status_label(st), name_max), name_x, 988.0f,
                 C_MUTED);
        // Bell button (52px circle centred at x=448).
        fill_circle(canvas_, YOU_BELL_CX, YOU_BELL_CY, YOU_BELL_R, focused ? C_ROW_SEL : C_ELEV);
        draw_icon("bell", YOU_BELL_CX, YOU_BELL_CY, 30.0f, rgb(228, 229, 232));
        if (unread_total_ > 0) {
            fill_circle(canvas_, YOU_BELL_CX + 15.0f, YOU_BELL_CY - 14.0f, 6.5f, C_BASE);
            fill_circle(canvas_, YOU_BELL_CX + 15.0f, YOU_BELL_CY - 14.0f, 4.5f, C_RED);
        }
    }

    // ---- DM row ----
    void draw_dm_row(const DmRow& row, int y, bool focused) {
        float x = 92.0f, w = 412.0f;
        if (focused) {
            fill_rounded(canvas_, x, y + 2.0f, w, DM_ROW_H - 3.0f, 12.0f, C_ROW_SEL);
            outline_rounded(canvas_, x, y + 2.0f, w, DM_ROW_H - 3.0f, 12.0f, 2.4f, C_BLURPLE);
        }
        float cx = 131.0f, cy = y + 36.0f, r = 25.0f;
        Color ring = focused ? C_ROW_SEL : C_BASE;
        if (row.is_group) {
            draw_group_circle(cx, cy, r, row.icon, row.name, row.color);
        } else {
            draw_avatar(cx, cy, r, row.icon, row.name, row.color, row.status, !row.status.empty(), ring);
        }
        float tx = 170.0f;
        float right = 498.0f;
        float time_w = 0.0f;
        if (!row.time.empty()) {
            time_w = tr_.width(TextRenderer::REGULAR, FS_TIME, row.time);
            tr_.draw(canvas_, TextRenderer::REGULAR, FS_TIME, row.time, right - time_w, y + 31.0f, C_MUTED);
        }
        float name_max = std::max(40.0f, right - tx - (row.time.empty() ? 0.0f : time_w + 10.0f));
        tr_.draw(canvas_, TextRenderer::BOLD, FS_NAME,
                 tr_.ellipsize(TextRenderer::BOLD, FS_NAME, row.name, name_max), tx, y + 32.0f, C_TEXT);
        bool unread = row.unread > 0 || row.mention;
        Color pc = unread ? rgb(219, 222, 225) : C_MUTED;
        float prev_max = right - tx - (row.unread > 0 ? 42.0f : 0.0f);
        draw_inline_ellipsis(row.preview, tx, y + 58.0f, prev_max, FS_PREVIEW, TextRenderer::REGULAR, pc);
        if (row.unread > 0) {
            std::string cnt = row.unread > 99 ? "99+" : std::to_string(row.unread);
            float tw = tr_.width(TextRenderer::BOLD, FS_BADGE, cnt);
            float bw = std::max(26.0f, tw + 14.0f);
            float bx = right - bw;
            float by = y + 42.0f;
            fill_rounded(canvas_, bx, by, bw, 24.0f, 12.0f, C_RED);
            tr_.draw(canvas_, TextRenderer::BOLD, FS_BADGE, cnt, bx + bw * 0.5f - tw * 0.5f,
                     by + 17.5f, rgb(255, 255, 255));
        } else if (row.mention) {
            fill_circle(canvas_, right - 9.0f, y + 54.0f, 5.0f, C_RED);
        }
    }

    // ---- Home (Messages) screen ----
    void draw_home(int inset) {
        draw_rail(inset);
        tr_.draw(canvas_, TextRenderer::BOLD, FS_TITLE, "Messages", 104.0f, inset + 46.0f, C_TEXT);
        float pill_x = 96.0f, pill_y = inset + 60.0f, pill_w = 340.0f, pill_h = 42.0f;
        bool pill_focus = (home_col_ == 1 && home_sel_ == 0 && focus_visible());
        fill_rounded(canvas_, pill_x, pill_y, pill_w, pill_h, 21.0f, pill_focus ? C_ROW_SEL : C_ELEV);
        if (pill_focus)
            outline_rounded(canvas_, pill_x, pill_y, pill_w, pill_h, 21.0f, 2.4f, C_BLURPLE);
        draw_icon("user-plus", pill_x + 25.0f, pill_y + 21.0f, 26.0f, rgb(228, 229, 232));
        tr_.draw(canvas_, TextRenderer::MEDIUM, 19.0f, "Friends", pill_x + 44.0f, pill_y + 27.5f, C_TEXT);
        if (friends_loaded_) {
            int online = 0;
            for (const auto& f : friends_)
                if (f.status == "online" || f.status == "idle" || f.status == "dnd") ++online;
            std::string s = std::to_string(online) + " online";
            float w = tr_.width(TextRenderer::REGULAR, 15.0f, s);
            tr_.draw(canvas_, TextRenderer::REGULAR, 15.0f, s, pill_x + pill_w - 16.0f - w,
                     pill_y + 26.5f, C_MUTED);
        }
        fill_rounded(canvas_, 446.0f, pill_y, 42.0f, 42.0f, 14.0f, C_BLURPLE);
        draw_icon("pencil-simple", 467.0f, pill_y + 21.0f, 26.0f, rgb(255, 255, 255));

        tr_.draw(canvas_, TextRenderer::BOLD, 14.0f, "DIRECT MESSAGES", 104.0f, inset + 127.0f, C_MUTED);

        int list_top = home_list_top();
        int list_bot = home_list_bottom();
        if (!dms_.empty()) {
            ensure_home_visible();
            canvas_.set_clip(0, list_top, SCREEN_W, list_bot);
            for (size_t i = 0; i < dms_.size(); ++i) {
                int y = list_top + static_cast<int>(i) * DM_ROW_H - home_scroll_;
                if (y + DM_ROW_H < list_top || y > list_bot) continue;
                draw_dm_row(dms_[i], y,
                            home_col_ == 1 && home_sel_ == static_cast<int>(i) + 1 && focus_visible());
            }
            canvas_.reset_clip();
            draw_scrollbar(static_cast<float>(list_top), static_cast<float>(list_bot), home_scroll_,
                           static_cast<int>(dms_.size()) * DM_ROW_H, list_bot - list_top);
        } else if (home_loaded_) {
            std::string a = "No conversations yet";
            float w = tr_.width(TextRenderer::BOLD, 20.0f, a);
            tr_.draw(canvas_, TextRenderer::BOLD, 20.0f, a, 300.0f - w * 0.5f, list_top + 120.0f, C_TEXT);
            std::string b = "DMs and group chats will show up here.";
            float w2 = tr_.width(TextRenderer::REGULAR, 16.0f, b);
            tr_.draw(canvas_, TextRenderer::REGULAR, 16.0f, b, 300.0f - w2 * 0.5f, list_top + 148.0f, C_MUTED);
        } else {
            std::string a = "Loading…";
            float w = tr_.width(TextRenderer::REGULAR, 17.0f, a);
            tr_.draw(canvas_, TextRenderer::REGULAR, 17.0f, a, 300.0f - w * 0.5f, list_top + 80.0f, C_MUTED);
        }
        draw_you_bar();
    }

    bool voice_connected(const ChannelRow& ch) const {
        if (!call_.active() || call_.kind != "guild" || call_.state != "connected") return false;
        const GuildView* g = current_guild();
        if (!active_voice_channel_id_.empty() && active_voice_channel_id_ == ch.id) return true;
        if (g && (call_.title == "#" + ch.name || call_.title == ch.name)) {
            return call_.subtitle.empty() || call_.subtitle == g->name;
        }
        return false;
    }

    // ---- Guild (server channel list) screen ----
    void draw_guild(int inset) {
        draw_rail(inset);
        const GuildView* g = current_guild();
        if (!g) {
            tr_.draw(canvas_, TextRenderer::BOLD, FS_HEADER, "Server", 104.0f, inset + 46.0f, C_TEXT);
            draw_you_bar();
            return;
        }
        draw_squircle(98.0f, inset + 18.0f, 44.0f, 13.0f, g->icon, g->name, g->color);
        float name_x = 152.0f;
        std::string nm = tr_.ellipsize(TextRenderer::BOLD, FS_HEADER, g->name, 320.0f);
        tr_.draw(canvas_, TextRenderer::BOLD, FS_HEADER, nm, name_x, inset + 45.0f, C_TEXT);
        float nw = tr_.width(TextRenderer::BOLD, FS_HEADER, nm);
        draw_icon("caret-down", name_x + nw + 12.0f, inset + 36.0f, 18.0f, C_MUTED);
        int n_text = 0, n_voice = 0;
        for (const auto& ch : g->channels) {
            if (ch.type == "text") ++n_text;
            else if (ch.type == "voice") ++n_voice;
        }
        std::string sub = std::to_string(n_text) + " text · " + std::to_string(n_voice) + " voice";
        tr_.draw(canvas_, TextRenderer::REGULAR, 15.0f, sub, name_x, inset + 68.0f, C_MUTED);

        fill_rounded(canvas_, 98.0f, inset + 82.0f, 402.0f, 40.0f, 10.0f, C_INPUT);
        outline_rounded(canvas_, 98.0f, inset + 82.0f, 402.0f, 40.0f, 10.0f, 1.0f, C_LINE);
        draw_icon("magnifying-glass", 118.0f, inset + 102.0f, 24.0f, C_MUTED2);
        tr_.draw(canvas_, TextRenderer::REGULAR, 17.0f, "Search", 136.0f, inset + 108.0f, C_MUTED2);

        float total_h = 0.0f;
        auto boxes = guild_row_boxes(g, total_h);
        int list_top = guild_list_top(), list_bot = guild_list_bottom();
        int view_h = list_bot - list_top;
        int max_scroll = std::max(0, static_cast<int>(std::ceil(total_h)) - view_h);
        guild_scroll_ = std::max(0, std::min(guild_scroll_, max_scroll));
        auto focusable = guild_focusable();
        std::map<int, int> f_index;
        for (size_t i = 0; i < focusable.size(); ++i) f_index[focusable[i]] = static_cast<int>(i);

        canvas_.set_clip(0, list_top, SCREEN_W, list_bot);
        for (const auto& b : boxes) {
            float y = static_cast<float>(list_top) + b.y - static_cast<float>(guild_scroll_);
            if (y + b.h < list_top || y > list_bot) continue;
            if (b.channel_index < 0 || b.channel_index >= static_cast<int>(g->channels.size())) continue;
            const ChannelRow& ch = g->channels[static_cast<size_t>(b.channel_index)];
            if (b.member_index >= 0) {
                if (b.member_index >= static_cast<int>(ch.members.size())) continue;
                const VoiceMember& vm = ch.members[static_cast<size_t>(b.member_index)];
                // 26px circular avatar: real profile picture from the image cache when available
                // (requested via image_need when missing), colored initial circle otherwise.
                draw_avatar(132.0f, y + 16.0f, 13.0f, vm.avatar, vm.name, 0, "", false, C_BASE);
                tr_.draw(canvas_, TextRenderer::REGULAR, 18.0f,
                         tr_.ellipsize(TextRenderer::REGULAR, 18.0f, vm.name, 300.0f), 154.0f, y + 21.5f,
                         C_MUTED);
                continue;
            }
            if (ch.type == "category") {
                draw_icon("caret-down", 103.0f, y + 15.0f, 16.0f, C_MUTED);
                tr_.draw(canvas_, TextRenderer::BOLD, 14.0f, uppercase_ascii(ch.name), 114.0f, y + 20.0f,
                         C_MUTED);
                continue;
            }
            int fi = -1;
            auto fit = f_index.find(b.channel_index);
            if (fit != f_index.end()) fi = fit->second;
            bool focused = (home_col_ == 1 && fi >= 0 && guild_sel_ == fi && focus_visible());
            const float rx = 94.0f, rw = 410.0f;
            if (focused) {
                fill_rounded(canvas_, rx, y + 1.0f, rw, 40.0f, 10.0f, C_ROW_SEL);
                outline_rounded(canvas_, rx, y + 1.0f, rw, 40.0f, 10.0f, 2.4f, C_BLURPLE);
            }
            bool unread = ch.unread > 0;
            float name_x = 136.0f;
            float name_max = 486.0f - name_x;
            float badge_w = 0.0f;
            if (ch.mention > 0) {
                std::string cnt = ch.mention > 99 ? "99+" : std::to_string(ch.mention);
                float tw = tr_.width(TextRenderer::BOLD, 13.0f, cnt);
                badge_w = std::max(24.0f, tw + 12.0f);
                float bx = 498.0f - badge_w;
                fill_rounded(canvas_, bx, y + 10.0f, badge_w, 22.0f, 11.0f, C_RED);
                tr_.draw(canvas_, TextRenderer::BOLD, 13.0f, cnt, bx + badge_w * 0.5f - tw * 0.5f,
                         y + 25.0f, rgb(255, 255, 255));
                name_max -= badge_w + 8.0f;
            }
            if (ch.type == "text") {
                draw_icon("hash", 111.0f, y + 21.0f, 24.0f, unread ? C_TEXT : C_MUTED);
                if (unread) fill_circle(canvas_, 125.0f, y + 21.0f, 3.8f, rgb(255, 255, 255));
                Color nc = unread ? C_TEXT : rgb(200, 203, 208);
                tr_.draw(canvas_, unread ? TextRenderer::BOLD : TextRenderer::MEDIUM, 19.0f,
                         tr_.ellipsize(unread ? TextRenderer::BOLD : TextRenderer::MEDIUM, 19.0f, ch.name,
                                       name_max),
                         name_x, y + 27.5f, nc);
            } else if (ch.type == "voice") {
                bool conn = voice_connected(ch);
                Color ic = conn ? C_GREEN : (unread ? C_TEXT : C_MUTED);
                draw_icon("speaker-high", 111.0f, y + 21.0f, 24.0f, ic);
                if (conn) {
                    std::string tag = "Voice";
                    float tw = tr_.width(TextRenderer::BOLD, 13.5f, tag);
                    tr_.draw(canvas_, TextRenderer::BOLD, 13.5f, tag, 486.0f - tw, y + 26.0f, C_GREEN);
                    name_max -= tw + 10.0f;
                }
                Color nc = conn ? C_TEXT : (unread ? C_TEXT : rgb(200, 203, 208));
                tr_.draw(canvas_, conn || unread ? TextRenderer::BOLD : TextRenderer::MEDIUM, 19.0f,
                         tr_.ellipsize(TextRenderer::MEDIUM, 19.0f, ch.name, name_max), name_x, y + 27.5f,
                         nc);
            } else {
                tr_.draw(canvas_, TextRenderer::MEDIUM, 19.0f,
                         tr_.ellipsize(TextRenderer::MEDIUM, 19.0f, ch.name, name_max), name_x, y + 27.5f,
                         C_MUTED);
            }
        }
        canvas_.reset_clip();
        if (total_h > view_h) {
            draw_scrollbar(static_cast<float>(list_top), static_cast<float>(list_bot), guild_scroll_,
                           static_cast<int>(std::ceil(total_h)), view_h);
        }
        if (focusable.empty()) {
            std::string a = "No channels";
            float w = tr_.width(TextRenderer::BOLD, 19.0f, a);
            tr_.draw(canvas_, TextRenderer::BOLD, 19.0f, a, 300.0f - w * 0.5f, list_top + 90.0f, C_MUTED);
        }
        draw_you_bar();
    }

    // ---- Friends screen ----
    void draw_friends(int inset) {
        float top = static_cast<float>(inset);
        bool back_focus = (friends_sel_ == -1 && focus_visible());
        if (back_focus) {
            fill_circle(canvas_, 34.0f, top + 34.0f, 22.0f, C_ELEV);
            outline_circle(canvas_, 34.0f, top + 34.0f, 24.0f, 2.4f, C_BLURPLE);
        }
        draw_icon("arrow-left", 34.0f, top + 34.0f, 26.0f, C_TEXT);
        tr_.draw(canvas_, TextRenderer::BOLD, FS_TITLE, "Friends", 74.0f, top + 46.0f, C_TEXT);
        if (friends_loaded_) {
            int online = 0;
            for (const auto& f : friends_)
                if (f.status == "online" || f.status == "idle" || f.status == "dnd") ++online;
            std::string s = std::to_string(friends_.size()) + " friends · " + std::to_string(online) + " online";
            float w = tr_.width(TextRenderer::REGULAR, 15.0f, s);
            if (w < 240.0f) tr_.draw(canvas_, TextRenderer::REGULAR, 15.0f, s, 496.0f - w, top + 44.0f, C_MUTED);
        }
        // Decorative tabs (All / Online / Pending); the full list is shown in one feed.
        struct Tab {
            const char* label;
            float x, w;
            bool active;
        };
        Tab tabs[3] = {{"All", 20.0f, 58.0f, true}, {"Online", 86.0f, 84.0f, false}, {"Pending", 178.0f, 92.0f, false}};
        for (const auto& tb : tabs) {
            fill_rounded(canvas_, tb.x, top + 64.0f, tb.w, 34.0f, 17.0f, tb.active ? C_ROW_SEL : C_SURFACE);
            float tw = tr_.width(TextRenderer::MEDIUM, 16.0f, tb.label);
            tr_.draw(canvas_, TextRenderer::MEDIUM, 16.0f, tb.label, tb.x + tb.w * 0.5f - tw * 0.5f,
                     top + 86.5f, tb.active ? C_TEXT : C_MUTED);
        }
        int list_top = friends_list_top(), list_bot = friends_list_bottom();
        if (friends_.empty()) {
            std::string a = friends_loaded_ ? "No friends to show" : "Loading friends…";
            float w = tr_.width(TextRenderer::REGULAR, 18.0f, a);
            tr_.draw(canvas_, TextRenderer::REGULAR, 18.0f, a, 256.0f - w * 0.5f, list_top + 90.0f, C_MUTED);
            return;
        }
        ensure_friends_visible();
        canvas_.set_clip(0, list_top, SCREEN_W, list_bot);
        for (size_t i = 0; i < friends_.size(); ++i) {
            float y = static_cast<float>(list_top) + static_cast<float>(i * FRIEND_ROW_H) -
                      static_cast<float>(friends_scroll_);
            if (y + FRIEND_ROW_H < list_top || y > list_bot) continue;
            const FriendRow& f = friends_[i];
            bool focused = (friends_sel_ == static_cast<int>(i) && focus_visible());
            if (focused) {
                fill_rounded(canvas_, 8.0f, y + 2.0f, 496.0f, FRIEND_ROW_H - 4.0f, 14.0f, C_ROW_SEL);
                outline_rounded(canvas_, 8.0f, y + 2.0f, 496.0f, FRIEND_ROW_H - 4.0f, 14.0f, 2.4f, C_BLURPLE);
            }
            Color ring = focused ? C_ROW_SEL : C_BASE;
            draw_avatar(46.0f, y + 38.0f, 25.0f, f.avatar, f.name, 0, f.status, true, ring);
            tr_.draw(canvas_, TextRenderer::BOLD, FS_NAME, tr_.ellipsize(TextRenderer::BOLD, FS_NAME, f.name, 360.0f),
                     86.0f, y + 33.0f, C_TEXT);
            std::string sub = !f.activity.empty() ? f.activity : status_label(f.status);
            draw_inline_ellipsis(sub, 86.0f, y + 59.0f, 360.0f, FS_PREVIEW, TextRenderer::REGULAR, C_MUTED);
            fill_circle(canvas_, 472.0f, y + 38.0f, 20.0f, focused ? C_ELEV : C_SURFACE);
            draw_icon("phone", 472.0f, y + 38.0f, 24.0f, focused ? C_TEXT : C_MUTED2);
        }
        canvas_.reset_clip();
    }

    // ---- Profile / Settings screen ----
    void draw_profile(int inset) {
        float top = static_cast<float>(inset);
        draw_icon("arrow-left", 34.0f, top + 34.0f, 26.0f, C_TEXT);
        tr_.draw(canvas_, TextRenderer::BOLD, 28.0f, "Profile", 68.0f, top + 44.0f, C_TEXT);

        std::string name = !account_.display.empty() ? account_.display
                                                      : (!you_.display.empty() ? you_.display
                                                                               : (!you_.name.empty() ? you_.name : "You"));
        std::string uname = !account_.name.empty() ? account_.name : you_.name;
        std::string st = !account_.status.empty() ? account_.status : you_.status;
        if (st.empty()) st = "offline";
        uint32_t av = account_.valid ? account_.avatar : you_.avatar;
        int col = account_.valid ? account_.color : you_.color;
        float av_cy = top + 118.0f;
        draw_avatar(256.0f, av_cy, 42.0f, av, name, col, st, true, C_BASE);
        float nw = tr_.width(TextRenderer::BOLD, 28.0f, tr_.ellipsize(TextRenderer::BOLD, 28.0f, name, 440.0f));
        std::string name_s = tr_.ellipsize(TextRenderer::BOLD, 28.0f, name, 440.0f);
        tr_.draw(canvas_, TextRenderer::BOLD, 28.0f, name_s, 256.0f - nw * 0.5f, top + 196.0f, C_TEXT);
        if (!uname.empty()) {
            std::string us = "@" + uname;
            float uw = tr_.width(TextRenderer::REGULAR, 17.0f, us);
            tr_.draw(canvas_, TextRenderer::REGULAR, 17.0f, us, 256.0f - uw * 0.5f, top + 220.0f, C_MUTED);
        }
        // Status pill
        {
            std::string sl = status_label(st);
            float tw = tr_.width(TextRenderer::MEDIUM, 16.0f, sl);
            float pw = tw + 46.0f;
            float px = 256.0f - pw * 0.5f, py = top + 234.0f;
            fill_rounded(canvas_, px, py, pw, 32.0f, 16.0f, C_ELEV);
            fill_circle(canvas_, px + 18.0f, py + 16.0f, 5.5f, status_color(st));
            tr_.draw(canvas_, TextRenderer::MEDIUM, 16.0f, sl, px + 30.0f, py + 21.5f, C_TEXT);
        }
        // Connection card
        float card_y = top + 286.0f;
        fill_rounded(canvas_, 20.0f, card_y, 472.0f, 108.0f, 18.0f, C_SURFACE);
        outline_rounded(canvas_, 20.0f, card_y, 472.0f, 108.0f, 18.0f, 1.0f, C_LINE);
        tr_.draw(canvas_, TextRenderer::BOLD, 13.5f, "CONNECTION", 40.0f, card_y + 27.0f, C_MUTED);
        std::string cs = conn_state_;
        std::string clabel = "Connected";
        Color ccol = C_GREEN;
        if (cs == "online") {
            clabel = "Connected";
            ccol = C_GREEN;
        } else if (cs == "connecting") {
            clabel = "Connecting…";
            ccol = C_YELLOW;
        } else if (cs == "offline") {
            clabel = "Offline";
            ccol = C_RED;
        } else if (cs == "signed_out") {
            clabel = "Signed out";
            ccol = C_OFFLINE;
        } else if (cs == "auth_required") {
            clabel = "Sign in again";
            ccol = C_YELLOW;
        } else {
            clabel = cs;
        }
        fill_circle(canvas_, 48.0f, card_y + 55.0f, 6.0f, ccol);
        tr_.draw(canvas_, TextRenderer::BOLD, FS_NAME, clabel, 66.0f, card_y + 62.0f, C_TEXT);
        std::string reason = conn_reason_;
        if (!reason.empty())
            tr_.draw(canvas_, TextRenderer::REGULAR, 16.0f, tr_.ellipsize(TextRenderer::REGULAR, 16.0f, reason, 432.0f),
                     40.0f, card_y + 92.0f, C_MUTED);
        else if (cs == "online")
            tr_.draw(canvas_, TextRenderer::REGULAR, 16.0f, "Discord gateway connected", 40.0f, card_y + 92.0f,
                     C_MUTED);
        // Buttons
        struct Btn {
            const char* label;
            const char* icon;
            bool danger;
        };
        Btn btns[4] = {{"Reconnect", "arrow-clockwise", false},
                       {"Sign in again", "arrow-square-out", false},
                       {"Sign out", "sign-out", true},
                       {"Back", "arrow-left", false}};
        float by = top + 412.0f;
        for (int i = 0; i < 4; ++i) {
            bool focused = (profile_sel_ == i && focus_visible());
            float y = by + static_cast<float>(i) * 64.0f;
            fill_rounded(canvas_, 20.0f, y, 472.0f, 54.0f, 14.0f, focused ? rgb(35, 36, 41) : C_SURFACE);
            outline_rounded(canvas_, 20.0f, y, 472.0f, 54.0f, 14.0f, focused ? 2.4f : 1.0f,
                            focused ? C_BLURPLE : C_LINE);
            Color tc = btns[i].danger ? rgb(255, 122, 126) : C_TEXT;
            draw_icon(btns[i].icon, 48.0f, y + 27.0f, 26.0f, tc);
            tr_.draw(canvas_, TextRenderer::MEDIUM, 19.0f, btns[i].label, 74.0f, y + 34.5f, tc);
            draw_icon("caret-right", 470.0f, y + 27.0f, 18.0f, C_FAINT);
        }
    }

    // ---- Sign-in screen ----
    float draw_token_field(float x, float y, float w, float h, bool focused) {
        fill_rounded(canvas_, x, y, w, h, 14.0f, C_INPUT);
        outline_rounded(canvas_, x, y, w, h, 14.0f, focused ? 2.4f : 1.0f, focused ? C_BLURPLE : C_LINE_STRONG);
        draw_icon("lock-simple", x + 26.0f, y + h * 0.5f, 24.0f, C_MUTED);
        float tx = x + 46.0f, maxw = w - 46.0f - 16.0f, base = y + h * 0.5f + 6.5f;
        if (token_.empty()) {
            tr_.draw(canvas_, TextRenderer::REGULAR, 18.0f,
                     tr_.ellipsize(TextRenderer::REGULAR, 18.0f, "Paste your Discord token", maxw), tx, base,
                     C_MUTED2, 0, SCREEN_H, static_cast<int>(tx), static_cast<int>(tx + maxw));
            if (focused && !osk_open_ && ((now_ms_ / 530) % 2 == 0)) {
                fill_rounded(canvas_, tx, y + h * 0.5f - 12.0f, 2.0f, 24.0f, 1.0f, C_TEXT);
            }
            return tx;
        }
        float end = draw_inline_field(token_, tx, base, maxw, 18.0f, C_TEXT);
        if (focused && !osk_open_ && ((now_ms_ / 530) % 2 == 0)) {
            float cx = std::min(tx + maxw - 2.0f, end + 1.0f);
            fill_rounded(canvas_, cx, y + h * 0.5f - 11.0f, 2.0f, 22.0f, 1.0f, C_TEXT);
        }
        return end;
    }

    std::string signin_title() const {
        if (conn_state_ == "auth_required" && login_.state == "idle") return "Session expired";
        switch (login_.state[0]) {
            case 'w': return "Waiting for you to sign in…";
            case 'o': return "Sign-in page opened on your PC";
            case 'n': return "Discord needs a CAPTCHA";
            case 'e': return "Sign-in failed";
            default: return "Sign in to Discord";
        }
    }

    std::string signin_message() const {
        if (!login_.message.empty()) return login_.message;
        if (conn_state_ == "auth_required" && login_.state == "idle")
            return "Your Discord login expired. Sign in again to reconnect.";
        if (login_.state == "waiting") return "Finish signing in on the PC window (QR code or email + password).";
        if (login_.state == "opened") return "Scan the QR code with the Discord app on your phone, or log in there.";
        if (login_.state == "needs_captcha") return "Use the QR code on the page or enter a token below.";
        if (login_.state == "error") return "Something went wrong. Try again.";
        return "Open the sign-in page on your PC, or enter a token below.";
    }

    std::string signin_primary_label() const {
        if (login_.state == "waiting" || login_.state == "opened" || login_.state == "needs_captcha")
            return "Reopen sign-in page";
        return "Open sign-in page";
    }

    void draw_signin(int inset) {
        float top = static_cast<float>(inset);
        bool token_focus = (signin_sel_ == 1);
        if (osk_open_) {
            // Compact layout while the keyboard covers the lower part of the screen.
            draw_logo(48.0f, 56.0f, 48.0f);
            tr_.draw(canvas_, TextRenderer::BOLD, 24.0f, "Sign in with token", 84.0f, 64.0f, C_TEXT);
            draw_token_field(24.0f, 88.0f, 464.0f, 52.0f, true);
            bool sub_focus = signin_sel_ == 2;
            bool has_tok = !trim_copy(token_).empty();
            fill_rounded(canvas_, 24.0f, 152.0f, 464.0f, 50.0f, 16.0f, has_tok ? C_BLURPLE : C_ROW_SEL);
            if (sub_focus) outline_rounded(canvas_, 24.0f, 152.0f, 464.0f, 50.0f, 16.0f, 2.4f, rgb(255, 255, 255, 235));
            {
                std::string l = "Sign in with token";
                float lw = tr_.width(TextRenderer::BOLD, 19.0f, l);
                tr_.draw(canvas_, TextRenderer::BOLD, 19.0f, l, 256.0f - lw * 0.5f, 184.0f, C_TEXT);
            }
            {
                std::string h = "Type with your keyboard or the keys below. DONE closes the keyboard.";
                float hw = tr_.width(TextRenderer::REGULAR, 14.5f, h);
                if (hw > 470.0f) h = tr_.ellipsize(TextRenderer::REGULAR, 14.5f, h, 470.0f);
                hw = tr_.width(TextRenderer::REGULAR, 14.5f, h);
                tr_.draw(canvas_, TextRenderer::REGULAR, 14.5f, h, 256.0f - hw * 0.5f, 230.0f, C_MUTED);
            }
            return;
        }

        draw_logo(256.0f, top + 92.0f, 90.0f);
        {
            std::string t = "Vicord";
            float w = tr_.width(TextRenderer::BOLD, 36.0f, t);
            tr_.draw(canvas_, TextRenderer::BOLD, 36.0f, t, 256.0f - w * 0.5f, top + 174.0f, C_TEXT);
        }
        {
            std::string t = "Sign in to Discord on your PC";
            float w = tr_.width(TextRenderer::REGULAR, 19.0f, t);
            tr_.draw(canvas_, TextRenderer::REGULAR, 19.0f, t, 256.0f - w * 0.5f, top + 204.0f, C_MUTED);
        }

        // Status card (dynamic height).
        std::string title = signin_title();
        std::string msg = signin_message();
        std::vector<std::string> lines = tr_.wrap(TextRenderer::REGULAR, 16.5f, msg, 396.0f);
        if (lines.size() > 4) {
            lines.resize(4);
            lines[3] = tr_.ellipsize(TextRenderer::REGULAR, 16.5f, lines[3] + "…", 396.0f);
        }
        float card_x = 24.0f, card_y = top + 226.0f, card_w = 464.0f;
        float ycur = card_y + 16.0f;
        // Compute height first.
        float h_est = 16.0f + 44.0f + static_cast<float>(lines.size()) * 22.0f;
        if (!login_.url.empty()) h_est += 4.0f + 38.0f + 22.0f;
        h_est += 12.0f;
        fill_rounded(canvas_, card_x, card_y, card_w, h_est, 18.0f, C_SURFACE);
        outline_rounded(canvas_, card_x, card_y, card_w, h_est, 18.0f, 1.0f, C_LINE);
        // Icon circle
        Color ic_bg = C_ELEV;
        const char* ic_name = "chat-teardrop-dots";
        Color ic_col = rgb(228, 229, 232);
        if (login_.state == "error") {
            ic_name = "shield-warning";
            ic_col = rgb(255, 122, 126);
        } else if (login_.state == "needs_captcha") {
            ic_name = "shield-warning";
            ic_col = C_YELLOW;
        } else if (login_.state == "waiting" || login_.state == "opened") {
            ic_name = "arrow-square-out";
            ic_col = C_BLURPLE;
        } else if (conn_state_ == "auth_required") {
            ic_name = "lock-simple";
            ic_col = C_YELLOW;
        }
        fill_circle(canvas_, card_x + 38.0f, ycur + 20.0f, 20.0f, ic_bg);
        draw_icon(ic_name, card_x + 38.0f, ycur + 20.0f, 25.0f, ic_col);
        tr_.draw(canvas_, TextRenderer::BOLD, FS_NAME,
                 tr_.ellipsize(TextRenderer::BOLD, FS_NAME, title, card_w - 82.0f), card_x + 68.0f,
                 ycur + 27.0f, login_.state == "error" ? rgb(255, 138, 142) : C_TEXT);
        ycur += 44.0f;
        for (const auto& ln : lines) {
            tr_.draw(canvas_, TextRenderer::REGULAR, 16.5f, ln, card_x + 18.0f, ycur + 15.0f, C_MUTED);
            ycur += 22.0f;
        }
        if (!login_.url.empty()) {
            ycur += 2.0f;
            float bx = card_x + 18.0f, bw = card_w - 36.0f, by = ycur, bh = 36.0f;
            fill_rounded(canvas_, bx, by, bw, bh, 10.0f, C_INPUT);
            outline_rounded(canvas_, bx, by, bw, bh, 10.0f, 1.0f, C_LINE);
            draw_icon("link", bx + 18.0f, by + bh * 0.5f, 20.0f, C_LINK);
            tr_.draw(canvas_, TextRenderer::REGULAR, 15.5f,
                     tr_.ellipsize(TextRenderer::REGULAR, 15.5f, login_.url, bw - 48.0f), bx + 34.0f,
                     by + 23.0f, C_LINK);
            ycur += bh + 4.0f;
            tr_.draw(canvas_, TextRenderer::REGULAR, 14.0f,
                     tr_.ellipsize(TextRenderer::REGULAR, 14.0f,
                                   "Open this address on your PC if the browser didn't open.", bw - 2.0f),
                     card_x + 18.0f, ycur + 14.0f, C_FAINT);
            ycur += 20.0f;
        }
        float card_bottom = card_y + h_est;

        // Primary button
        float btn_y = card_bottom + 14.0f;
        bool primary_focus = (signin_sel_ == 0);
        fill_rounded(canvas_, 24.0f, btn_y, 464.0f, 56.0f, 16.0f, C_BLURPLE);
        if (primary_focus) outline_rounded(canvas_, 24.0f, btn_y, 464.0f, 56.0f, 16.0f, 2.4f, rgb(255, 255, 255, 240));
        {
            std::string lbl = signin_primary_label();
            float lw = tr_.width(TextRenderer::BOLD, 20.0f, lbl);
            float total = 22.0f + 8.0f + lw;
            float sx = 256.0f - total * 0.5f;
            draw_icon("arrow-square-out", sx + 11.0f, btn_y + 28.0f, 26.0f, rgb(255, 255, 255));
            tr_.draw(canvas_, TextRenderer::BOLD, 20.0f, lbl, sx + 30.0f, btn_y + 35.0f, rgb(255, 255, 255));
        }
        float next_y = btn_y + 56.0f + 10.0f;
        if (signin_cancel_visible()) {
            bool cf = signin_sel_ == 3;
            fill_rounded(canvas_, 24.0f, next_y, 464.0f, 48.0f, 14.0f, C_SURFACE);
            outline_rounded(canvas_, 24.0f, next_y, 464.0f, 48.0f, 14.0f, cf ? 2.4f : 1.0f, cf ? C_BLURPLE : C_LINE);
            float lw = tr_.width(TextRenderer::MEDIUM, 18.0f, "Cancel sign-in");
            draw_icon("x", 256.0f - lw * 0.5f - 14.0f, next_y + 24.0f, 22.0f, C_MUTED);
            tr_.draw(canvas_, TextRenderer::MEDIUM, 18.0f, "Cancel sign-in", 256.0f - lw * 0.5f + 4.0f,
                     next_y + 30.5f, C_TEXT);
            next_y += 48.0f + 10.0f;
        }
        // Token entry
        float label_y = next_y + 8.0f;
        tr_.draw(canvas_, TextRenderer::BOLD, 13.5f, "OR ENTER A TOKEN", 28.0f, label_y, C_MUTED);
        float field_y = label_y + 10.0f;
        draw_token_field(24.0f, field_y, 464.0f, 52.0f, token_focus);
        float tok_btn_y = field_y + 52.0f + 10.0f;
        bool tok_focus = signin_sel_ == 2;
        bool has_tok = !trim_copy(token_).empty();
        fill_rounded(canvas_, 24.0f, tok_btn_y, 464.0f, 52.0f, 16.0f, has_tok ? C_BLURPLE : C_ROW_SEL);
        if (tok_focus) outline_rounded(canvas_, 24.0f, tok_btn_y, 464.0f, 52.0f, 16.0f, 2.4f,
                                       has_tok ? rgb(255, 255, 255, 235) : C_BLURPLE);
        {
            std::string lbl = "Sign in with token";
            float lw = tr_.width(TextRenderer::BOLD, 19.0f, lbl);
            tr_.draw(canvas_, TextRenderer::BOLD, 19.0f, lbl, 256.0f - lw * 0.5f, tok_btn_y + 32.0f,
                     has_tok ? rgb(255, 255, 255) : C_MUTED);
        }
    }

    // ---- Connecting / Offline status screen ----
    void draw_status(int inset) {
        float top = static_cast<float>(inset);
        draw_logo(256.0f, top + 196.0f, 86.0f);
        bool offline = conn_state_ == "offline";
        std::string title = offline ? "You're offline" : "Connecting…";
        {
            float w = tr_.width(TextRenderer::BOLD, 30.0f, title);
            tr_.draw(canvas_, TextRenderer::BOLD, 30.0f, title, 256.0f - w * 0.5f, top + 300.0f, C_TEXT);
        }
        float y = top + 332.0f;
        std::vector<std::string> lines =
            tr_.wrap(TextRenderer::REGULAR, 18.0f, conn_reason_.empty() ? "Reaching Discord…" : conn_reason_, 420.0f);
        if (lines.size() > 3) {
            lines.resize(3);
            lines[2] = tr_.ellipsize(TextRenderer::REGULAR, 18.0f, lines[2] + "…", 420.0f);
        }
        for (const auto& ln : lines) {
            float w = tr_.width(TextRenderer::REGULAR, 18.0f, ln);
            tr_.draw(canvas_, TextRenderer::REGULAR, 18.0f, ln, 256.0f - w * 0.5f, y + 16.0f, C_MUTED);
            y += 24.0f;
        }
        y += 8.0f;
        {
            std::string h = "Vicord reconnects automatically.";
            float w = tr_.width(TextRenderer::REGULAR, 16.0f, h);
            tr_.draw(canvas_, TextRenderer::REGULAR, 16.0f, h, 256.0f - w * 0.5f, y + 14.0f, C_MUTED2);
        }
        y += 36.0f;
        bool focused = status_sel_ == 0;
        float bx = 146.0f, bw = 220.0f, bh = 52.0f;
        fill_rounded(canvas_, bx, y, bw, bh, 16.0f, focused ? C_ROW_SEL : C_SURFACE);
        outline_rounded(canvas_, bx, y, bw, bh, 16.0f, focused ? 2.4f : 1.0f, focused ? C_BLURPLE : C_LINE_STRONG);
        {
            std::string lbl = "Retry now";
            float lw = tr_.width(TextRenderer::MEDIUM, 19.0f, lbl);
            float total = 22.0f + 8.0f + lw;
            float sx = 256.0f - total * 0.5f;
            draw_icon("arrow-clockwise", sx + 11.0f, y + bh * 0.5f, 25.0f, C_TEXT);
            tr_.draw(canvas_, TextRenderer::MEDIUM, 19.0f, lbl, sx + 30.0f, y + bh * 0.5f + 6.5f, C_TEXT);
        }
    }

    // ---- Chat screen ----
    std::string composer_placeholder(const Conversation* c) const {
        if (!c) return "Message";
        std::string t = c->title;
        if (c->kind == "text") {
            if (!t.empty() && t[0] == '#') t = t.substr(1);
            return "Message #" + t;
        }
        if (c->kind == "group") return "Message " + t;
        return "Message @" + t;
    }

    void draw_typing(const Conversation* c, float y0, float y1) {
        std::string s;
        if (c->typing.size() == 1) s = c->typing[0] + " is typing";
        else if (c->typing.size() == 2) s = c->typing[0] + " and " + c->typing[1] + " are typing";
        else s = "Several people are typing";
        float tw = tr_.width(TextRenderer::MEDIUM, 16.0f, s);
        float mid = (y0 + y1) * 0.5f + 1.0f;
        tr_.draw(canvas_, TextRenderer::MEDIUM, 16.0f, s, 72.0f, mid + 5.5f, C_MUTED);
        int phase = static_cast<int>((now_ms_ / 280) % 3);
        for (int k = 0; k < 3; ++k) {
            bool on = (k == phase);
            Color dc = rgb(148, 155, 164, on ? 255 : 110);
            fill_circle(canvas_, 72.0f + tw + 12.0f + k * 9.0f, mid + (on ? -1.5f : 0.5f), 2.7f, dc);
        }
    }

    void draw_composer(Conversation* c) {
        float x = 12.0f, y = static_cast<float>(chat_composer_y());
        float w = 488.0f, h = static_cast<float>(COMPOSER_H);
        bool any_overlay = osk_open_ || picker_open_ || !focus_visible();
        bool input_focus = (chat_focus_ == CF_Input && !any_overlay);
        std::string draft = c ? drafts_[c->id] : std::string();
        fill_rounded(canvas_, x, y, w, h, 16.0f, C_CHATBOX);
        outline_rounded(canvas_, x, y, w, h, 16.0f, input_focus ? 2.4f : 1.0f,
                        input_focus ? C_BLURPLE : C_LINE);

        // Plus button
        bool plus_focus = (chat_focus_ == CF_Plus && !any_overlay);
        if (plus_focus) {
            fill_circle(canvas_, 40.0f, y + 36.0f, 20.0f, C_ROW_SEL);
            outline_circle(canvas_, 40.0f, y + 36.0f, 22.0f, 2.4f, C_BLURPLE);
        }
        draw_icon("plus", 40.0f, y + 36.0f, 30.0f, plus_focus ? C_TEXT : rgb(200, 203, 208));

        // Text field
        const float tx = 72.0f, tmax = 294.0f, base = y + 44.0f;
        if (draft.empty()) {
            std::string ph = tr_.ellipsize(TextRenderer::REGULAR, FS_BODY, composer_placeholder(c), tmax);
            tr_.draw(canvas_, TextRenderer::REGULAR, FS_BODY, ph, tx, base, C_MUTED2, 0, SCREEN_H,
                     static_cast<int>(tx), static_cast<int>(tx + tmax + 2.0f));
            if (input_focus && ((now_ms_ / 530) % 2 == 0)) {
                fill_rounded(canvas_, tx, y + 20.0f, 2.0f, 28.0f, 1.0f, C_TEXT);
            }
        } else {
            float end = draw_inline_field(draft, tx, base, tmax, FS_BODY, C_TEXT);
            if (input_focus && ((now_ms_ / 530) % 2 == 0)) {
                float cx = std::min(tx + tmax - 2.0f, end + 1.0f);
                fill_rounded(canvas_, cx, y + 20.0f, 2.0f, 28.0f, 1.0f, C_TEXT);
            }
        }
        // Remaining character count near the 2000 limit.
        size_t count = codepoint_count(draft);
        if (count > 1800) {
            std::string cs;
            Color cc = C_YELLOW;
            if (count > 2000) {
                cs = "-" + std::to_string(count - 2000);
                cc = C_RED;
            } else {
                cs = std::to_string(2000 - count);
            }
            float cw = tr_.width(TextRenderer::BOLD, 12.5f, cs);
            tr_.draw(canvas_, TextRenderer::BOLD, 12.5f, cs, tx + tmax - cw, y + 18.0f, cc);
        }

        // Keyboard toggle button
        {
            bool f = (chat_focus_ == CF_Kbd && !any_overlay);
            if (f) {
                fill_circle(canvas_, 390.0f, y + 36.0f, 18.0f, C_ROW_SEL);
                outline_circle(canvas_, 390.0f, y + 36.0f, 20.0f, 2.2f, C_BLURPLE);
            }
            draw_icon("keyboard", 390.0f, y + 36.0f, 25.0f, osk_open_ ? C_BLURPLE : (f ? C_TEXT : C_MUTED));
        }
        // Emoji button
        {
            bool f = (chat_focus_ == CF_Emoji && !any_overlay);
            if (f) {
                fill_circle(canvas_, 428.0f, y + 36.0f, 19.0f, C_ROW_SEL);
                outline_circle(canvas_, 428.0f, y + 36.0f, 21.0f, 2.2f, C_BLURPLE);
            }
            draw_icon("smiley", 428.0f, y + 36.0f, 28.0f, picker_open_ ? C_BLURPLE : (f ? C_TEXT : C_MUTED));
        }
        // Send button
        {
            bool f = (chat_focus_ == CF_Send && !any_overlay);
            bool can_send = !trim_copy(draft).empty();
            fill_circle(canvas_, 470.0f, y + 36.0f, 21.0f, can_send ? C_BLURPLE : C_ROW_SEL);
            if (f) outline_circle(canvas_, 470.0f, y + 36.0f, 23.5f, 2.4f, can_send ? rgb(255, 255, 255, 235) : C_BLURPLE);
            draw_icon("paper-plane-right", 470.0f, y + 36.0f, 26.0f, can_send ? rgb(255, 255, 255) : C_MUTED2);
        }
    }

    void draw_reply_banner(Conversation* c) {
        if (!c || c->reply_id.empty()) return;
        float x = 12.0f, y = static_cast<float>(chat_composer_y() - chat_reply_h());
        float w = 488.0f, h = 34.0f;
        fill_rounded(canvas_, x, y, w, h, 12.0f, rgb(30, 31, 35));
        outline_rounded(canvas_, x, y, w, h, 12.0f, 1.0f, C_LINE_STRONG);
        fill_rounded(canvas_, x, y + 5.0f, 3.0f, h - 10.0f, 1.5f, C_BLURPLE);
        std::string author = c->reply_author.empty() ? "message" : c->reply_author;
        fill_circle(canvas_, x + 24.0f, y + h * 0.5f, 11.0f, color_for(author, 0));
        std::string init = utf8_upper_first(author);
        float iw = tr_.width(TextRenderer::BOLD, 12.0f, init);
        tr_.draw(canvas_, TextRenderer::BOLD, 12.0f, init, x + 24.0f - iw * 0.5f, y + h * 0.5f + 4.2f,
                 rgb(255, 255, 255));
        std::string label = "Replying to " + author;
        if (!c->reply_preview.empty()) label += ": " + c->reply_preview;
        std::string right = "BACK Cancel";
        float rw = tr_.width(TextRenderer::MEDIUM, 12.0f, right);
        tr_.draw(canvas_, TextRenderer::MEDIUM, 12.0f, right, x + w - rw - 12.0f, y + h * 0.5f + 4.0f,
                 C_FAINT);
        float maxw = w - 42.0f - rw - 22.0f;
        label = tr_.ellipsize(TextRenderer::REGULAR, 15.0f, label, maxw);
        tr_.draw(canvas_, TextRenderer::REGULAR, 15.0f, label, x + 42.0f, y + h * 0.5f + 5.0f, C_TEXT);
    }

    void draw_msg_actions() {
        if (!msg_actions_open_) return;
        Conversation* c = current_conv();
        const Message* m = selected_message_const();
        float x = 40.0f, w = 432.0f, h = 244.0f;
        float y = std::max(static_cast<float>(inset_height()) + 16.0f,
                           static_cast<float>(chat_composer_y()) - h - 12.0f);
        fill_rounded(canvas_, x - 2.0f, y + 3.0f, w + 4.0f, h + 4.0f, 22.0f, rgb(0, 0, 0, 130));
        fill_rounded(canvas_, x, y, w, h, 20.0f, C_CARD);
        outline_rounded(canvas_, x, y, w, h, 20.0f, 1.2f, C_LINE_STRONG);
        tr_.draw(canvas_, TextRenderer::BOLD, 19.0f, "Message actions", x + 18.0f, y + 30.0f, C_TEXT);
        std::string excerpt;
        if (m) {
            excerpt = (m->author.empty() ? "Unknown" : m->author) + ": " +
                      (m->text.empty() ? m->attachment : plain_snippet(m->text, 48));
        }
        if (!excerpt.empty()) {
            excerpt = tr_.ellipsize(TextRenderer::REGULAR, 14.0f, excerpt, w - 36.0f);
            tr_.draw(canvas_, TextRenderer::REGULAR, 14.0f, excerpt, x + 18.0f, y + 52.0f, C_MUTED);
        }
        static const char* kLabels[] = {"Add reaction", "Reply", "Forward"};
        static const char* kIcons[] = {"smiley", "arrow-left", "arrow-right"};
        for (int i = 0; i < 3; ++i) {
            float ry = y + 68.0f + i * 50.0f;
            bool sel = (msg_action_sel_ == i);
            fill_rounded(canvas_, x + 12.0f, ry, w - 24.0f, 44.0f, 12.0f, sel ? C_ROW_SEL : C_ELEV);
            if (sel) outline_rounded(canvas_, x + 12.0f, ry, w - 24.0f, 44.0f, 12.0f, 2.0f, C_BLURPLE);
            draw_icon(kIcons[i], x + 38.0f, ry + 22.0f, 24.0f, sel ? C_TEXT : C_MUTED);
            tr_.draw(canvas_, sel ? TextRenderer::BOLD : TextRenderer::MEDIUM, 18.0f, kLabels[i],
                     x + 62.0f, ry + 27.5f, sel ? C_TEXT : C_BODY);
        }
        std::string hint = "←→ Action · ACCEPT Select · BACK Close";
        float hw = tr_.width(TextRenderer::MEDIUM, 12.5f, hint);
        tr_.draw(canvas_, TextRenderer::MEDIUM, 12.5f, hint, x + (w - hw) * 0.5f, y + h - 10.0f, C_FAINT);
        (void)c;
    }

    void draw_forward_picker() {
        if (!forward_open_) return;
        float x = 20.0f, w = 472.0f;
        float top = std::max(static_cast<float>(inset_height()) + 40.0f, static_cast<float>(chat_topbar_y()) + 66.0f);
        float bottom = SCREEN_H - 18.0f;
        float h = bottom - top;
        fill_rounded(canvas_, x, top, w, h, 20.0f, C_CARD);
        outline_rounded(canvas_, x, top, w, h, 20.0f, 1.2f, C_LINE_STRONG);
        tr_.draw(canvas_, TextRenderer::BOLD, 21.0f, "Forward to", x + 18.0f, top + 34.0f, C_TEXT);
        int n = static_cast<int>(forward_targets_.size());
        int vis = forward_visible_rows();
        int cols_pad = 52;
        float list_top = top + 52.0f;
        float list_bottom = bottom - 34.0f;
        int rows_that_fit = std::max(1, static_cast<int>((list_bottom - list_top) / cols_pad));
        vis = std::min(vis, rows_that_fit);
        ensure_forward_visible();
        canvas_.set_clip(0, static_cast<int>(list_top), SCREEN_W, static_cast<int>(list_bottom));
        for (int r = 0; r < vis; ++r) {
            int idx = forward_scroll_ + r;
            if (idx >= n) break;
            const ForwardTarget& t = forward_targets_[static_cast<size_t>(idx)];
            float ry = list_top + r * cols_pad;
            bool sel = (idx == forward_sel_);
            if (sel) {
                fill_rounded(canvas_, x + 10.0f, ry + 2.0f, w - 20.0f, cols_pad - 4.0f, 12.0f, C_ROW_SEL);
                outline_rounded(canvas_, x + 10.0f, ry + 2.0f, w - 20.0f, cols_pad - 4.0f, 12.0f, 2.2f, C_BLURPLE);
            }
            if (t.is_channel) {
                fill_circle(canvas_, x + 38.0f, ry + 26.0f, 17.0f, C_ELEV);
                draw_icon("hash", x + 38.0f, ry + 26.0f, 22.0f, C_TEXT);
            } else {
                draw_avatar(x + 38.0f, ry + 26.0f, 17.0f, t.icon, t.name, t.color, "", false, C_CARD);
            }
            float name_max = w - 76.0f - 12.0f;
            tr_.draw(canvas_, TextRenderer::BOLD, 17.5f,
                     tr_.ellipsize(TextRenderer::BOLD, 17.5f, t.name, name_max), x + 66.0f, ry + 24.0f,
                     C_TEXT);
            tr_.draw(canvas_, TextRenderer::REGULAR, 13.5f,
                     tr_.ellipsize(TextRenderer::REGULAR, 13.5f, t.subtitle, name_max), x + 66.0f,
                     ry + 42.0f, C_MUTED);
        }
        canvas_.reset_clip();
        if (n > vis) {
            float track_top = list_top, track_h = list_bottom - list_top;
            float thumb_h = std::max(24.0f, track_h * static_cast<float>(vis) / static_cast<float>(n));
            float frac = n > vis ? static_cast<float>(forward_scroll_) / static_cast<float>(n - vis) : 0.0f;
            fill_rounded(canvas_, x + w - 8.0f, track_top + (track_h - thumb_h) * frac, 3.0f, thumb_h,
                         1.5f, C_FAINT);
        }
        std::string hint = "↑↓ Select · ACCEPT Forward · BACK Cancel";
        float hw = tr_.width(TextRenderer::MEDIUM, 12.5f, hint);
        tr_.draw(canvas_, TextRenderer::MEDIUM, 12.5f, hint, x + (w - hw) * 0.5f, bottom - 10.0f, C_FAINT);
    }

    void draw_messages(Conversation* c, int msgs_top, int msgs_bot) {
        if (!c) {
            std::string s = "Loading messages…";
            float w = tr_.width(TextRenderer::REGULAR, 17.0f, s);
            tr_.draw(canvas_, TextRenderer::REGULAR, 17.0f, s, 256.0f - w * 0.5f, msgs_top + 110.0f, C_MUTED);
            return;
        }
        if (!c->loaded) {
            std::string s = "Loading messages…";
            float w = tr_.width(TextRenderer::REGULAR, 17.0f, s);
            tr_.draw(canvas_, TextRenderer::REGULAR, 17.0f, s, 256.0f - w * 0.5f, msgs_top + 110.0f, C_MUTED);
            return;
        }
        if (c->messages.empty()) {
            std::string s = "No messages yet — say hi!";
            float w = tr_.width(TextRenderer::REGULAR, 17.0f, s);
            tr_.draw(canvas_, TextRenderer::REGULAR, 17.0f, s, 256.0f - w * 0.5f, msgs_top + 110.0f, C_MUTED);
            return;
        }
        std::vector<MsgBox> boxes;
        float total = 0.0f, divider_y = -1.0f;
        build_chat_geom(*c, boxes, total, &divider_y);
        float view_h = static_cast<float>(msgs_bot - msgs_top);
        float max_scroll = std::max(0.0f, total - view_h);
        c->scroll_bottom = std::max(0.0, std::min<double>(c->scroll_bottom, max_scroll));
        float content_top = static_cast<float>(msgs_bot) - total + static_cast<float>(c->scroll_bottom);
        int div = c->unread_divider;
        if (div >= static_cast<int>(c->messages.size())) div = -1;

        canvas_.set_clip(0, msgs_top, SCREEN_W, msgs_bot);
        if (div >= 0 && divider_y >= 0.0f) {
            float dy = content_top + divider_y;
            if (dy + 26.0f > msgs_top && dy < msgs_bot) {
                std::string lbl = "NEW";
                float lw = tr_.width(TextRenderer::BOLD, 13.5f, lbl);
                tr_.draw(canvas_, TextRenderer::BOLD, 13.5f, lbl, 72.0f, dy + 17.5f, C_RED);
                fill_rounded(canvas_, 72.0f + lw + 10.0f, dy + 12.5f, 498.0f - (72.0f + lw + 10.0f), 1.6f,
                             0.8f, C_RED);
            }
        }
        for (size_t i = 0; i < c->messages.size(); ++i) {
            Message& m = c->messages[i];
            const MsgBox& box = boxes[i];
            float y = content_top + box.y;
            if (y + box.h < msgs_top - 40 || y > msgs_bot + 20) continue;
            if (m.layout->system) {
                float yy = y;
                for (const auto& ln : m.layout->sys_lines) {
                    std::string ls = tr_.ellipsize(TextRenderer::MEDIUM, 16.0f, ln, CHAT_TEXT_W);
                    float w = tr_.width(TextRenderer::MEDIUM, 16.0f, ls);
                    tr_.draw(canvas_, TextRenderer::MEDIUM, 16.0f, ls, 256.0f - w * 0.5f, yy + 16.0f, C_MUTED);
                    yy += 21.0f;
                }
                continue;
            }
            if (chat_msg_sel_ == static_cast<int>(i)) {
                fill_rounded(canvas_, 64.0f, y - 2.0f, 446.0f, box.h + 4.0f, 12.0f, rgb(255, 255, 255, 14));
                fill_rounded(canvas_, 64.0f, y + 4.0f, 3.0f, box.h - 8.0f, 1.5f, C_BLURPLE);
            }
            float cy = y;
            if (box.group_start) {
                if (m.layout->has_reply) {
                    draw_reply_ref(m, CHAT_TEXT_X, cy);
                    cy += m.layout->reply_h;
                }
                if (m.layout->has_forwarded) {
                    draw_forwarded_label(m, CHAT_TEXT_X, cy);
                    cy += m.layout->forwarded_h;
                }
                draw_avatar(37.0f, cy + 26.0f, 25.0f, m.avatar, m.author, m.color, "", false, C_BASE);
                Color nc = m.color != 0 ? color_for(m.author, m.color) : C_TEXT;
                std::string author = tr_.ellipsize(TextRenderer::BOLD, FS_NAME,
                                                   m.author.empty() ? "Unknown" : m.author, 260.0f);
                tr_.draw(canvas_, TextRenderer::BOLD, FS_NAME, author, CHAT_TEXT_X, cy + 20.0f, nc);
                float ax = CHAT_TEXT_X + tr_.width(TextRenderer::BOLD, FS_NAME, author) + 9.0f;
                if (!m.time.empty()) {
                    tr_.draw(canvas_, TextRenderer::REGULAR, FS_TIME, m.time, ax, cy + 19.5f, C_MUTED);
                    ax += tr_.width(TextRenderer::REGULAR, FS_TIME, m.time) + 6.0f;
                }
                if (m.edited)
                    tr_.draw(canvas_, TextRenderer::REGULAR, 13.5f, "(edited)", ax, cy + 19.5f, C_FAINT);
                cy += 26.0f;
            } else {
                if (!m.time.empty() && m.time.size() <= 8) {
                    float tw = tr_.width(TextRenderer::REGULAR, 11.5f, m.time);
                    tr_.draw(canvas_, TextRenderer::REGULAR, 11.5f, m.time, 64.0f - tw, cy + 17.0f, C_FAINT);
                }
            }
            draw_rich(m.layout->rows, CHAT_TEXT_X, cy, msgs_top, msgs_bot, C_BODY, &m.media);
            if (m.layout->has_reactions) {
                draw_reactions(m, CHAT_TEXT_X, cy + m.layout->body_h + 4.0f);
            }
        }
        canvas_.reset_clip();

        // Scrollbar (scroll_bottom: 0 = bottom, max_scroll = top).
        if (max_scroll > 1.0f) {
            float track_top = msgs_top + 6.0f;
            float track_h = view_h - 12.0f;
            float thumb_h = std::max(36.0f, track_h * std::min(1.0f, view_h / total));
            float frac = 1.0f - static_cast<float>(c->scroll_bottom) / max_scroll;  // 0 top .. 1 bottom
            float ty = track_top + (track_h - thumb_h) * frac;
            fill_rounded(canvas_, 504.0f, ty, 3.0f, thumb_h, 1.5f, rgb(255, 255, 255, 46));
        }
    }

    void draw_chat(int inset) {
        Conversation* c = current_conv();
        int top = inset;
        float t = static_cast<float>(top);
        bool any_overlay = osk_open_ || picker_open_ || msg_actions_open_ || forward_open_ ||
                           !focus_visible();
        bool has_call_btn = c && c->can_call && (c->kind == "dm" || c->kind == "group");

        // Top bar
        bool back_focus = (chat_focus_ == CF_Back && !any_overlay);
        if (back_focus) {
            fill_circle(canvas_, 32.0f, t + 36.0f, 22.0f, C_ELEV);
            outline_circle(canvas_, 32.0f, t + 36.0f, 24.0f, 2.4f, C_BLURPLE);
        }
        draw_icon("arrow-left", 32.0f, t + 36.0f, 26.0f, C_TEXT);
        float av_cx = 78.0f, av_cy = t + 36.0f;
        bool is_text = c && c->kind == "text";
        if (is_text) {
            fill_circle(canvas_, av_cx, av_cy, 18.0f, C_ELEV);
            draw_icon("hash", av_cx, av_cy, 24.0f, rgb(219, 222, 225));
        } else if (c && c->kind == "group") {
            draw_group_circle(av_cx, av_cy, 18.0f, c->icon, c->title, c->color);
        } else {
            draw_avatar(av_cx, av_cy, 18.0f, c ? c->icon : 0, c ? c->title : "", c ? c->color : 0,
                        c ? c->subtitle : "", false, C_BASE);
        }
        float title_x = 104.0f;
        float title_max = (has_call_btn ? 440.0f : 496.0f) - title_x;
        std::string title = c ? c->title : "Loading…";
        if (title.empty()) title = "Conversation";
        if (c && c->kind == "text" && !title.empty() && title[0] == '#') title = title.substr(1);
        tr_.draw(canvas_, TextRenderer::BOLD, 23.0f,
                 tr_.ellipsize(TextRenderer::BOLD, 23.0f, title, title_max), title_x, t + 33.0f, C_TEXT);
        if (c) {
            std::string sub = c->subtitle;
            if (c->kind == "dm") {
                sub = sub.empty() ? "" : pretty_status(sub);
            } else if (c->kind == "group") {
                if (sub.empty() && !c->voice_members.empty()) sub = join_names(c->voice_members, 3);
            }
            if (!sub.empty()) {
                tr_.draw(canvas_, TextRenderer::REGULAR, 15.0f,
                         tr_.ellipsize(TextRenderer::REGULAR, 15.0f, sub, title_max), title_x, t + 55.0f,
                         C_MUTED);
            }
        }
        if (has_call_btn) {
            float bx = 474.0f, by = t + 36.0f;
            bool cf = (chat_focus_ == CF_Call && !any_overlay);
            fill_circle(canvas_, bx, by, 22.0f, cf ? C_ROW_SEL : C_ELEV);
            if (cf) outline_circle(canvas_, bx, by, 24.0f, 2.4f, C_BLURPLE);
            draw_icon("phone", bx, by, 26.0f, C_TEXT);
        }

        // Messages + typing + composer
        int msgs_top = chat_msgs_top(), msgs_bot = chat_msgs_bottom();
        draw_messages(c, msgs_top, msgs_bot);
        if (c && !c->typing.empty() && !c->messages.empty()) {
            draw_typing(c, static_cast<float>(msgs_bot) + 2.0f,
                        static_cast<float>(chat_composer_y()) - 8.0f - static_cast<float>(chat_reply_h()));
        }
        draw_reply_banner(c);
        draw_composer(c);
    }

    // ---- Overlays ----
    void draw_osk() {
        if (!osk_open_) return;
        float top = static_cast<float>(chat_overlay_top());
        canvas_.fill(0, static_cast<int>(top), SCREEN_W, SCREEN_H - static_cast<int>(top), rgb(10, 10, 12));
        canvas_.fill(0, static_cast<int>(top), SCREEN_W, 1, C_LINE_STRONG);
        tr_.draw(canvas_, TextRenderer::BOLD, 15.0f, "Keyboard", 16.0f, top + 23.0f, C_MUTED);
        {
            std::string h = "X Delete · Y Done";
            if (screen_ == Screen::Chat) {
                Conversation* c = current_conv();
                if (c && !trim_copy(drafts_[c->id]).empty()) h = "X Delete · Y Send";
            }
            float w = tr_.width(TextRenderer::MEDIUM, 14.0f, h);
            tr_.draw(canvas_, TextRenderer::MEDIUM, 14.0f, h, 496.0f - w, top + 23.0f, C_FAINT);
        }
        auto rows = osk_rows();
        float y0 = top + 34.0f, kh = 54.0f, gap = 8.0f;
        for (size_t r = 0; r < rows.size(); ++r) {
            float ky = y0 + static_cast<float>(r) * (kh + gap);
            for (size_t c2 = 0; c2 < rows[r].size(); ++c2) {
                const OskKey& k = rows[r][c2];
                bool focused = (static_cast<int>(r) == kb_row_ && static_cast<int>(c2) == kb_col_);
                bool special = k.code != 0;
                Color bg = focused ? C_BLURPLE : (special ? rgb(30, 31, 35) : rgb(43, 45, 49));
                if (k.code == -1 && kb_shift_) bg = focused ? C_BLURPLE : rgb(64, 78, 190);
                if (k.code == -3) bg = focused ? C_BLURPLE : rgb(28, 120, 72);
                fill_rounded(canvas_, k.x, ky, k.w, kh, 8.0f, bg);
                if (focused) outline_rounded(canvas_, k.x, ky, k.w, kh, 8.0f, 1.8f, rgb(255, 255, 255, 235));
                std::string lbl = k.label;
                if (k.code == 0 && kb_shift_ && lbl.size() == 1 && lbl[0] >= 'a' && lbl[0] <= 'z')
                    lbl[0] = static_cast<char>(lbl[0] - 'a' + 'A');
                int font = special ? TextRenderer::BOLD : TextRenderer::MEDIUM;
                float size = special ? 15.0f : 21.0f;
                Color tc = rgb(255, 255, 255);
                if (k.code == -4 && !focused) tc = C_MUTED;
                float tw = tr_.width(font, size, lbl);
                tr_.draw(canvas_, font, size, lbl, k.x + k.w * 0.5f - tw * 0.5f, ky + kh * 0.5f + size * 0.36f,
                         tc);
            }
        }
    }

    void draw_picker() {
        if (!picker_open_) return;
        float top = static_cast<float>(chat_overlay_top());
        const Conversation* c = current_conv();
        const bool has_server = c && !c->emojis.empty();
        if (picker_tab_ == 1 && !has_server) picker_tab_ = 0;
        const bool server_tab = picker_tab_ == 1 && has_server;
        const bool react = picker_mode_ == PickerMode::React;
        canvas_.fill(0, static_cast<int>(top), SCREEN_W, SCREEN_H - static_cast<int>(top), rgb(10, 10, 12));
        canvas_.fill(0, static_cast<int>(top), SCREEN_W, 1, C_LINE_STRONG);
        tr_.draw(canvas_, TextRenderer::BOLD, 19.0f, react ? "Add reaction" : "Emoji", 16.0f, top + 29.0f,
                 C_TEXT);
        {
            std::string h = react ? "ACCEPT React · BACK Close" : "ACCEPT Add · BACK Close";
            if (has_server) h = std::string("X ") + (server_tab ? "Emoji" : "Server") + " · " + h;
            float w = tr_.width(TextRenderer::MEDIUM, 13.5f, h);
            tr_.draw(canvas_, TextRenderer::MEDIUM, 13.5f, h, 496.0f - w, top + 28.0f, C_FAINT);
        }
        float grid_top = top + 42.0f;
        if (has_server) {
            float ty = top + 38.0f;
            const char* tabs[2] = {"Emoji", "Server"};
            for (int i = 0; i < 2; ++i) {
                bool sel = (picker_tab_ == i);
                float tx = 16.0f + i * 92.0f;
                fill_rounded(canvas_, tx, ty, 84.0f, 28.0f, 14.0f, sel ? C_ROW_SEL : C_ELEV);
                if (sel) outline_rounded(canvas_, tx, ty, 84.0f, 28.0f, 14.0f, 1.6f, C_BLURPLE);
                float tw = tr_.width(sel ? TextRenderer::BOLD : TextRenderer::MEDIUM, 14.5f, tabs[i]);
                tr_.draw(canvas_, sel ? TextRenderer::BOLD : TextRenderer::MEDIUM, 14.5f, tabs[i],
                         tx + (84.0f - tw) * 0.5f, ty + 19.5f, sel ? C_TEXT : C_MUTED);
            }
            grid_top = top + 74.0f;
        }
        int n = server_tab ? static_cast<int>(c->emojis.size()) : static_cast<int>(emojis_.count());
        if (n == 0) return;
        int cols = 8, vis = picker_visible_rows();
        int sel = std::max(0, std::min(picker_sel_, n - 1));
        int sel_row = sel / cols;
        int total_rows = (n + cols - 1) / cols;
        int max_scroll_row = std::max(0, total_rows - vis);
        if (sel_row < picker_scroll_row_) picker_scroll_row_ = sel_row;
        if (sel_row >= picker_scroll_row_ + vis) picker_scroll_row_ = sel_row - vis + 1;
        picker_scroll_row_ = std::max(0, std::min(picker_scroll_row_, max_scroll_row));
        float gx = 8.0f, gy = grid_top, cw = 62.0f, ch = 56.0f;
        canvas_.set_clip(0, static_cast<int>(gy), SCREEN_W, SCREEN_H);
        for (int r = 0; r < vis; ++r) {
            int row = picker_scroll_row_ + r;
            for (int c2 = 0; c2 < cols; ++c2) {
                int idx = row * cols + c2;
                if (idx >= n) break;
                float x = gx + c2 * cw, y = gy + r * ch;
                if (idx == sel) {
                    fill_rounded(canvas_, x + 4.0f, y + 2.0f, cw - 8.0f, ch - 4.0f, 11.0f, C_ROW_SEL);
                    outline_rounded(canvas_, x + 4.0f, y + 2.0f, cw - 8.0f, ch - 4.0f, 11.0f, 2.0f, C_BLURPLE);
                }
                if (server_tab) {
                    const CustomEmojiInfo& e = c->emojis[static_cast<size_t>(idx)];
                    const float ix = x + (cw - 40.0f) * 0.5f, iy = y + (ch - 40.0f) * 0.5f;
                    if (!draw_custom_emoji_image_at(e.image, e.id, e.name, ix, iy, 40.0f)) {
                        fill_rounded(canvas_, ix, iy, 40.0f, 40.0f, 10.0f, C_ELEV);
                        std::string init = tr_.ellipsize(TextRenderer::BOLD, 15.0f,
                                                         e.name.empty() ? "?" : e.name, 34.0f);
                        float tw = tr_.width(TextRenderer::BOLD, 15.0f, init);
                        tr_.draw(canvas_, TextRenderer::BOLD, 15.0f, init, ix + (40.0f - tw) * 0.5f,
                                 iy + 25.5f, C_MUTED);
                    }
                } else {
                    const Image* im = emojis_.picker_image(static_cast<size_t>(idx));
                    if (im) blit_image(canvas_, *im, x + (cw - 40.0f) * 0.5f, y + (ch - 40.0f) * 0.5f, 40.0f, 40.0f, -1.0f);
                }
            }
        }
        canvas_.reset_clip();
        if (total_rows > vis) {
            float track_top = gy, track_h = vis * ch;
            float thumb_h = std::max(28.0f, track_h * static_cast<float>(vis) / static_cast<float>(total_rows));
            float thumb_y = track_top + (track_h - thumb_h) *
                                              (static_cast<float>(picker_scroll_row_) /
                                               static_cast<float>(std::max(1, total_rows - vis)));
            fill_rounded(canvas_, 504.0f, thumb_y, 3.0f, thumb_h, 1.5f, C_FAINT);
        }
    }

    // ---- Call bar / incoming card / banner / flash / footer ----
    void draw_call_bar() {
        if (!callbar_visible()) return;
        canvas_.fill(0, 0, SCREEN_W, CALLBAR_H, C_SURFACE);
        canvas_.fill(0, CALLBAR_H - 1, SCREEN_W, 1, C_LINE_STRONG);
        if (callbar_focus_ >= 0) canvas_.fill(0, CALLBAR_H - 2, SCREEN_W, 2, C_BLURPLE);
        float cx = 36.0f, cy = 36.0f, r = 21.0f;
        if (call_.kind == "guild") {
            if (call_.avatar != 0) {
                float sz = 2.0f * r * SCREEN_SQUEEZE;
                draw_squircle(cx - sz * 0.5f, cy - sz * 0.5f, sz, sz * 0.32f, call_.avatar, call_.title, 0);
            } else {
                fill_circle(canvas_, cx, cy, r, C_ELEV);
                draw_icon("speaker-high", cx, cy, 26.0f, C_GREEN);
            }
        } else if (call_.kind == "group") {
            draw_group_circle(cx, cy, r, call_.avatar, call_.title, 0);
        } else {
            draw_avatar(cx, cy, r, call_.avatar, call_.title, 0, "", false, C_SURFACE);
        }
        const float mute_x = 428.0f, hang_x = 481.0f, btn_y = 36.0f, btn_r = 21.0f;
        std::string right_txt;
        Color right_col = C_MUTED;
        if (call_.state == "connected") {
            right_txt = format_timer(call_.started_at, now_ms_);
            right_col = C_GREEN;
        } else if (call_.state == "ringing_out") {
            right_txt = "Ringing…";
        } else {
            right_txt = "Connecting…";
        }
        float rw = tr_.width(TextRenderer::MEDIUM, 15.0f, right_txt);
        float text_right = mute_x - btn_r * SCREEN_SQUEEZE - 10.0f;
        tr_.draw(canvas_, TextRenderer::MEDIUM, 15.0f, right_txt, text_right - rw, 34.0f, right_col);
        float title_x = 68.0f;
        float title_max = std::max(80.0f, text_right - rw - 8.0f - title_x);
        std::string title = call_.title.empty() ? call_.subtitle : call_.title;
        tr_.draw(canvas_, TextRenderer::BOLD, FS_NAME,
                 tr_.ellipsize(TextRenderer::BOLD, FS_NAME, title, title_max), title_x, 34.0f, C_TEXT);
        std::string sub = call_.subtitle;
        if (!call_.participants.empty()) {
            std::string p = join_names(call_.participants, 4);
            if (!sub.empty()) sub += " · ";
            sub += p;
        }
        if (!sub.empty()) {
            tr_.draw(canvas_, TextRenderer::REGULAR, 15.0f,
                     tr_.ellipsize(TextRenderer::REGULAR, 15.0f, sub, std::max(80.0f, text_right - title_x)),
                     title_x, 56.0f, C_MUTED);
        }
        bool mf = callbar_focus_ == 0;
        fill_circle(canvas_, mute_x, btn_y, btn_r, call_.muted ? C_RED : rgb(43, 45, 49));
        if (mf) outline_circle(canvas_, mute_x, btn_y, btn_r + 2.8f, 2.4f, rgb(255, 255, 255, 240));
        draw_icon(call_.muted ? "microphone-slash" : "microphone", mute_x, btn_y, 26.0f, rgb(255, 255, 255));
        bool hf = callbar_focus_ == 1;
        fill_circle(canvas_, hang_x, btn_y, btn_r, C_RED);
        if (hf) outline_circle(canvas_, hang_x, btn_y, btn_r + 2.8f, 2.4f, rgb(255, 255, 255, 240));
        draw_icon("phone-disconnect", hang_x, btn_y, 26.0f, rgb(255, 255, 255));
    }

    void draw_incoming_card() {
        if (!incoming_visible()) return;
        float x = 10.0f, y = 8.0f, w = 492.0f, h = 268.0f;
        fill_rounded(canvas_, x - 2.0f, y + 3.0f, w + 4.0f, h + 4.0f, 26.0f, rgb(0, 0, 0, 130));
        fill_rounded(canvas_, x, y, w, h, 24.0f, C_CARD);
        outline_rounded(canvas_, x, y, w, h, 24.0f, 1.2f, C_LINE_STRONG);
        float cx = 256.0f, av_cy = y + 56.0f, r = 40.0f;
        float pulse = 0.5f + 0.5f * std::sin(static_cast<float>(now_ms_ % 2000) / 2000.0f * 6.2831853f);
        float pr = r + 6.0f + pulse * 5.0f;
        Color ring_c = rgb(35, 165, 90, static_cast<uint8_t>(80 + pulse * 120));
        outline_circle(canvas_, cx, av_cy, pr, 2.4f, ring_c);
        if (call_.kind == "group") draw_group_circle(cx, av_cy, r, call_.avatar, call_.title, 0);
        else draw_avatar(cx, av_cy, r, call_.avatar, call_.title, 0, "", false, C_CARD);
        std::string title = call_.title.empty() ? "Incoming call" : call_.title;
        title = tr_.ellipsize(TextRenderer::BOLD, 26.0f, title, 436.0f);
        float tw = tr_.width(TextRenderer::BOLD, 26.0f, title);
        tr_.draw(canvas_, TextRenderer::BOLD, 26.0f, title, cx - tw * 0.5f, y + 124.0f, C_TEXT);
        std::string sub;
        if (call_.kind == "group") {
            sub = "Incoming group call";
            if (!call_.participants.empty()) sub += " · " + join_names(call_.participants, 3);
        } else {
            sub = "Incoming voice call";
        }
        sub = tr_.ellipsize(TextRenderer::REGULAR, 18.0f, sub, 440.0f);
        float sw = tr_.width(TextRenderer::REGULAR, 18.0f, sub);
        tr_.draw(canvas_, TextRenderer::REGULAR, 18.0f, sub, cx - sw * 0.5f, y + 150.0f, C_MUTED);
        float by = y + 198.0f, br = 32.0f, dx = 200.0f, ax = 312.0f;
        bool df = incoming_focus_ == 0;
        fill_circle(canvas_, dx, by, br, C_RED);
        if (df) outline_circle(canvas_, dx, by, br + 4.0f, 3.0f, rgb(255, 255, 255));
        draw_icon("phone-disconnect", dx, by, 36.0f, rgb(255, 255, 255));
        bool af = incoming_focus_ == 1;
        fill_circle(canvas_, ax, by, br, C_GREEN);
        if (af) outline_circle(canvas_, ax, by, br + 4.0f, 3.0f, rgb(255, 255, 255));
        draw_icon("phone", ax, by, 36.0f, rgb(255, 255, 255));
        {
            const char* l1 = "Decline";
            float w1 = tr_.width(TextRenderer::MEDIUM, 16.0f, l1);
            tr_.draw(canvas_, TextRenderer::MEDIUM, 16.0f, l1, dx - w1 * 0.5f, y + 260.0f,
                     df ? C_TEXT : C_MUTED);
            const char* l2 = "Answer";
            float w2 = tr_.width(TextRenderer::MEDIUM, 16.0f, l2);
            tr_.draw(canvas_, TextRenderer::MEDIUM, 16.0f, l2, ax - w2 * 0.5f, y + 260.0f,
                     af ? C_TEXT : C_MUTED);
        }
    }

    void draw_banner() {
        if (!banner_visible()) return;
        float y = (callbar_visible() ? CALLBAR_H : 0) + (incoming_visible() ? INCOMING_H : 0);
        bool off = conn_state_ == "offline";
        Color bg = off ? rgb(52, 26, 29) : rgb(56, 43, 17);
        Color dot = off ? C_RED : C_YELLOW;
        canvas_.fill(0, static_cast<int>(y), SCREEN_W, BANNER_H, bg);
        canvas_.fill(0, static_cast<int>(y) + BANNER_H - 1, SCREEN_W, 1, C_LINE);
        fill_circle(canvas_, 20.0f, y + 14.0f, 5.0f, dot);
        std::string s = off ? "Offline" : "Connecting…";
        if (!conn_reason_.empty()) s += " — " + conn_reason_;
        s += "  ·  Settings → Reconnect";
        tr_.draw(canvas_, TextRenderer::MEDIUM, 14.5f,
                 tr_.ellipsize(TextRenderer::MEDIUM, 14.5f, s, 460.0f), 34.0f, y + 19.0f, C_TEXT);
    }

    void draw_flash() {
        while (!flashes_.empty() && now_ms_ >= flashes_.front().expires_at) flashes_.pop_front();
        if (flashes_.empty()) return;
        const Flash& f = flashes_.front();
        int64_t left = f.expires_at - now_ms_;
        float alpha = left < 350 ? clampf(static_cast<float>(left) / 350.0f, 0.0f, 1.0f) : 1.0f;
        std::string s = tr_.ellipsize(TextRenderer::MEDIUM, 15.5f, f.text, 408.0f);
        float tw = tr_.width(TextRenderer::MEDIUM, 15.5f, s);
        float w = std::min(472.0f, tw + 60.0f);
        float x = (SCREEN_W - w) * 0.5f;
        float y;
        if (screen_ == Screen::Chat) y = static_cast<float>(chat_composer_y()) - 52.0f;
        else if (screen_ == Screen::Home || screen_ == Screen::Guild) y = static_cast<float>(YOU_Y) - 54.0f;
        else y = 930.0f;
        y = std::max<float>(y, static_cast<float>(inset_height()) + 12.0f);
        Color bg = rgb(34, 35, 39, static_cast<uint8_t>(242 * alpha));
        Color dot = f.kind == 1 ? C_RED : (f.kind == 2 ? C_GREEN : C_BLURPLE);
        Color txt = rgb(242, 243, 245, static_cast<uint8_t>(255 * alpha));
        fill_rounded(canvas_, x, y, w, 42.0f, 13.0f, bg);
        outline_rounded(canvas_, x, y, w, 42.0f, 13.0f, 1.0f, rgb(255, 255, 255, static_cast<uint8_t>(28 * alpha)));
        fill_circle(canvas_, x + 22.0f, y + 21.0f, 5.0f, dot);
        tr_.draw(canvas_, TextRenderer::MEDIUM, 15.5f, s, x + 38.0f, y + 26.5f, txt);
    }

    std::string current_hints() const {
        if (incoming_visible()) return "←→ Decline / Answer · ACCEPT Confirm · X Answer · Y Decline";
        if (callbar_focus_ >= 0) return "←→ Mute / Hang up · ACCEPT Confirm · ↓ Back to Vicord";
        if (screen_ == Screen::Chat) {
            if (osk_open_ || picker_open_) return "";
            if (chat_focus_ == CF_Back || chat_focus_ == CF_Call)
                return "←→ Back / Call · ↓ Messages · ↑ Call bar";
            if (chat_focus_ == CF_Messages)
                return "↑↓ Select Message · ACCEPT Actions · BACK Composer";
            {
                const Conversation* c = current_conv();
                if (c && !c->reply_id.empty())
                    return "Replying · BACK Cancel · X Emoji · Y Send · ↑ Scroll";
                bool has_draft = c && !trim_copy(drafts_.count(c->id) ? drafts_.at(c->id) : std::string()).empty();
                return has_draft ? "X Emoji · Y Send · Enter Send · ↑ Scroll"
                                 : "X Emoji · Y Call · Enter Keyboard · ↑ Scroll";
            }
        }
        switch (screen_) {
            case Screen::Home:
                if (home_col_ == 0) return "↑ Call · ↓ Server / You · → Messages · ACCEPT Open";
                if (home_col_ == 2) return "ACCEPT Profile · ↑ Servers";
                return "↑↓ Select · ← Servers · ACCEPT Open";
            case Screen::Guild:
                if (home_col_ == 0) return "↑ Call · ↓ Server / You · → Channels · ACCEPT Open";
                if (home_col_ == 2) return "ACCEPT Profile · ↑ Servers";
                return "↑↓ Channels · ACCEPT Open / Join · BACK Messages";
            case Screen::Friends: return "↑↓ Select · ACCEPT Call hint · BACK Messages";
            case Screen::Profile: return "↑↓ Select · ACCEPT Confirm · BACK Back";
            case Screen::SignIn: return "↑↓ Select · ACCEPT Confirm · Type token with keyboard";
            case Screen::Status: return "ACCEPT Retry";
            default: return "";
        }
    }

    void draw_footer(const std::string& hints) {
        if (hints.empty()) return;
        std::string s = tr_.ellipsize(TextRenderer::MEDIUM, FS_HINT, hints, 480.0f);
        float w = tr_.width(TextRenderer::MEDIUM, FS_HINT, s);
        tr_.draw(canvas_, TextRenderer::MEDIUM, FS_HINT, s, 256.0f - w * 0.5f, 1018.0f, C_FAINT);
    }

    void render(int64_t now_ms) {
        now_ms_ = now_ms;
        dirty_ = false;
        canvas_.reset_clip();
        canvas_.fill(0, 0, SCREEN_W, SCREEN_H, C_BASE);
        int inset = inset_height();
        switch (screen_) {
            case Screen::SignIn: draw_signin(inset); break;
            case Screen::Status: draw_status(inset); break;
            case Screen::Home: draw_home(inset); break;
            case Screen::Guild: draw_guild(inset); break;
            case Screen::Friends: draw_friends(inset); break;
            case Screen::Profile: draw_profile(inset); break;
            case Screen::Chat: draw_chat(inset); break;
        }
        draw_call_bar();
        draw_incoming_card();
        draw_banner();
        if (osk_open_) draw_osk();
        if (screen_ == Screen::Chat && picker_open_) draw_picker();
        if (screen_ == Screen::Chat && msg_actions_open_) draw_msg_actions();
        if (screen_ == Screen::Chat && forward_open_) draw_forward_picker();
        draw_flash();
        bool overlay = osk_open_ ||
                       (screen_ == Screen::Chat &&
                        (picker_open_ || msg_actions_open_ || forward_open_));
        if (!overlay) draw_footer(current_hints());
    }
};

// ---------------------------------------------------------------------------
// Ui public wrapper
// ---------------------------------------------------------------------------
Ui::Ui() : impl_(new Impl()) {}
Ui::~Ui() { delete impl_; }

bool Ui::init(const std::string& mod_dir, std::string& err) {
    Impl& im = *impl_;
    err.clear();
    if (!im.tr_.load_full(mod_dir + "/fonts/Inter-Regular.ttf", mod_dir + "/fonts/Inter-Medium.ttf",
                          mod_dir + "/fonts/Inter-SemiBold.ttf", err)) {
        return false;
    }
    std::string ignored;
    im.atlas_.load(mod_dir, ignored);
    im.emojis_.load(mod_dir, ignored);
    im.canvas_ = Canvas(SCREEN_W, SCREEN_H, C_BASE);
    im.app_icon_.width = 128;
    im.app_icon_.height = 128;
    im.app_icon_.rgba = make_app_icon(128);
    im.inited_ = true;
    im.dirty_ = true;
    return true;
}

void Ui::set_send(SendFn fn) { impl_->send_fn_ = std::move(fn); }

void Ui::apply_event(const JsonValue& ev) { impl_->apply_event(ev); }

void Ui::apply_image(uint32_t id, uint16_t width, uint16_t height, const std::vector<uint8_t>& rgba) {
    impl_->apply_image(id, width, height, rgba);
}

void Ui::apply_animation(uint32_t id, uint16_t width, uint16_t height,
                         const std::vector<uint16_t>& durations,
                         const std::vector<uint8_t>& frames) {
    impl_->apply_animation(id, width, height, durations, frames);
}

void Ui::on_opened(int64_t now_ms) {
    Impl& im = *impl_;
    im.now_ms_ = now_ms;
    im.app_open_ = true;
    im.osk_open_ = false;
    im.picker_open_ = false;
    im.callbar_focus_ = -1;
    im.dirty_ = true;
    // Reopening the phone keeps the current screen and re-sends its open command so the helper
    // resumes the view (and live updates) for whatever is showing (channel, dms, friends, guild).
    if (im.conn_state_ == "online") im.emit_open_for_current_screen();
}

void Ui::on_closed(uint32_t why, int64_t now_ms) {
    (void)why;
    Impl& im = *impl_;
    im.now_ms_ = now_ms;
    im.app_open_ = false;
    im.osk_open_ = false;
    im.picker_open_ = false;
    im.callbar_focus_ = -1;
    im.dirty_ = true;
    // The helper treats the phone as closed: no conversation is open (no notification
    // suppression / auto mark_read) until on_opened() re-sends the open for the visible screen.
    im.emit_cmd("app_closed");
}

void Ui::open_conversation(const std::string& channel_id) { impl_->open_conversation_external(channel_id); }

void Ui::on_press(uint32_t press, bool again, int64_t now_ms) { impl_->on_press(press, again, now_ms); }


bool Ui::wants_text() const { return impl_->wants_text(); }

void Ui::on_text(const std::string& utf8) { impl_->on_text(utf8); }

bool Ui::on_edit_key(uint8_t vk, uint16_t repeats, uint8_t modifiers, int64_t now_ms) {
    return impl_->on_edit_key(vk, repeats, modifiers, now_ms);
}

void Ui::render(int64_t now_ms) { impl_->render(now_ms); }

const uint8_t* Ui::pixels() const { return impl_->canvas_.rgba.data(); }

bool Ui::dirty() const { return impl_->dirty_; }

void Ui::mark_dirty() { impl_->dirty_ = true; }

bool Ui::animating() const { return impl_->animating(); }

bool Ui::unread_dot() const { return impl_->unread_total_ > 0; }

bool Ui::app_open() const { return impl_->app_open_; }

// Test-only helper (not part of the public ui.hpp interface): lays out a message body through
// the real markdown-lite layout and returns the wrapped rows as item texts + row widths. Used by
// ui_tests to verify long-word/URL breaking without drawing.
namespace ui_test {
bool wrap_for_test(const std::string& mod_dir, const std::string& text, float max_w,
                   std::vector<std::vector<std::string>>& rows, std::vector<float>& widths) {
    rows.clear();
    widths.clear();
    TextRenderer tr;
    std::string err;
    if (!tr.load_full(mod_dir + "/fonts/Inter-Regular.ttf", mod_dir + "/fonts/Inter-Medium.ttf",
                      mod_dir + "/fonts/Inter-SemiBold.ttf", err)) {
        return false;
    }
    EmojiStore emojis;
    std::string ignored;
    emojis.load(mod_dir, ignored);
    Message m;
    m.text = text;
    build_message_layout(m, tr, emojis, max_w);
    if (!m.layout) return false;
    for (const auto& row : m.layout->rows) {
        if (row.kind != RichRow::Line || row.blank) continue;
        std::vector<std::string> items;
        float w = 0.0f;
        for (const auto& it : row.items) {
            items.push_back(it.emoji ? std::string(":emoji:") + it.key : it.text);
            w = std::max(w, it.x + it.w);
        }
        rows.push_back(std::move(items));
        widths.push_back(w);
    }
    return true;
}
}  // namespace ui_test

}  // namespace vicord
