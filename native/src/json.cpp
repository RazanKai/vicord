#include "json.hpp"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace vicord {

namespace {

struct Parser {
    const std::string& s;
    size_t i = 0;
    int depth = 0;

    explicit Parser(const std::string& text) : s(text) {}

    void ws() {
        while (i < s.size()) {
            unsigned char c = static_cast<unsigned char>(s[i]);
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++i;
            } else {
                break;
            }
        }
    }

    bool lit(const char* w) {
        size_t n = 0;
        while (w[n]) ++n;
        if (s.compare(i, n, w) == 0) {
            i += n;
            return true;
        }
        return false;
    }

    static int hexval(char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }

    static void append_utf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool parse_hex4(uint32_t& out) {
        if (i + 4 > s.size()) return false;
        uint32_t v = 0;
        for (int k = 0; k < 4; ++k) {
            int h = hexval(s[i + static_cast<size_t>(k)]);
            if (h < 0) return false;
            v = (v << 4) | static_cast<uint32_t>(h);
        }
        i += 4;
        out = v;
        return true;
    }

    bool parse_string(std::string& out) {
        if (i >= s.size() || s[i] != '"') return false;
        ++i;
        out.clear();
        while (i < s.size()) {
            char c = s[i++];
            if (c == '"') return true;
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (i >= s.size()) return false;
            char e = s[i++];
            switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!parse_hex4(cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF && i + 2 <= s.size() && s[i] == '\\' &&
                        s[i + 1] == 'u') {
                        i += 2;
                        uint32_t lo = 0;
                        if (!parse_hex4(lo)) return false;
                        if (lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        } else {
                            append_utf8(out, 0xFFFD);
                            cp = lo;
                        }
                    } else if (cp >= 0xD800 && cp <= 0xDFFF) {
                        cp = 0xFFFD;
                    }
                    append_utf8(out, cp);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }

    bool parse_number(JsonValue& out) {
        size_t start = i;
        if (i < s.size() && s[i] == '-') ++i;
        bool digits = false;
        while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
            ++i;
            digits = true;
        }
        if (!digits) return false;
        if (i < s.size() && s[i] == '.') {
            ++i;
            while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
        }
        if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
            ++i;
            if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
            while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
        }
        std::string num = s.substr(start, i - start);
        out.type = JsonValue::Type::Number;
        out.number = std::strtod(num.c_str(), nullptr);
        return std::isfinite(out.number);
    }

    bool parse_value(JsonValue& out) {
        if (++depth > 64) return false;
        ws();
        if (i >= s.size()) return false;
        bool ok = false;
        char c = s[i];
        if (c == '{') {
            out.type = JsonValue::Type::Object;
            ++i;
            ws();
            if (i < s.size() && s[i] == '}') {
                ++i;
                ok = true;
            } else {
                while (true) {
                    ws();
                    std::string key;
                    if (!parse_string(key)) break;
                    ws();
                    if (i >= s.size() || s[i] != ':') break;
                    ++i;
                    JsonValue val;
                    if (!parse_value(val)) break;
                    out.object.emplace_back(std::move(key), std::move(val));
                    ws();
                    if (i < s.size() && s[i] == ',') {
                        ++i;
                        continue;
                    }
                    if (i < s.size() && s[i] == '}') {
                        ++i;
                        ok = true;
                    }
                    break;
                }
            }
        } else if (c == '[') {
            out.type = JsonValue::Type::Array;
            ++i;
            ws();
            if (i < s.size() && s[i] == ']') {
                ++i;
                ok = true;
            } else {
                while (true) {
                    JsonValue val;
                    if (!parse_value(val)) break;
                    out.array.push_back(std::move(val));
                    ws();
                    if (i < s.size() && s[i] == ',') {
                        ++i;
                        continue;
                    }
                    if (i < s.size() && s[i] == ']') {
                        ++i;
                        ok = true;
                    }
                    break;
                }
            }
        } else if (c == '"') {
            out.type = JsonValue::Type::String;
            ok = parse_string(out.string);
        } else if (c == 't') {
            out.type = JsonValue::Type::Bool;
            out.boolean = true;
            ok = lit("true");
        } else if (c == 'f') {
            out.type = JsonValue::Type::Bool;
            out.boolean = false;
            ok = lit("false");
        } else if (c == 'n') {
            out.type = JsonValue::Type::Null;
            ok = lit("null");
        } else {
            ok = parse_number(out);
        }
        --depth;
        return ok;
    }
};

}  // namespace

const JsonValue* JsonValue::get(const char* key) const {
    if (type != Type::Object) return nullptr;
    for (const auto& kv : object) {
        if (kv.first == key) return &kv.second;
    }
    return nullptr;
}

std::string JsonValue::str(const char* key, const std::string& def) const {
    const JsonValue* v = get(key);
    return (v && v->type == Type::String) ? v->string : def;
}

long long JsonValue::integer(const char* key, long long def) const {
    const JsonValue* v = get(key);
    if (!v || v->type != Type::Number) return def;
    return static_cast<long long>(v->number);
}

double JsonValue::real(const char* key, double def) const {
    const JsonValue* v = get(key);
    return (v && v->type == Type::Number) ? v->number : def;
}

bool JsonValue::flag(const char* key, bool def) const {
    const JsonValue* v = get(key);
    if (!v) return def;
    if (v->type == Type::Bool) return v->boolean;
    if (v->type == Type::Number) return v->number != 0;
    return def;
}

JsonValue JsonValue::parse(const std::string& text, bool* ok) {
    Parser p(text);
    JsonValue out;
    bool good = p.parse_value(out);
    if (good) {
        p.ws();
        if (p.i != text.size()) good = false;
    }
    if (ok) *ok = good;
    if (!good) return JsonValue{};
    return out;
}

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

}  // namespace vicord
