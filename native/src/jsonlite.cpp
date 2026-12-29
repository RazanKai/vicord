#include "jsonlite.hpp"

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace fp {
namespace {

void skip_ws(std::string_view s, std::size_t& i) {
    while (i < s.size()) {
        const char c = s[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            ++i;
        } else {
            break;
        }
    }
}

int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

bool parse_hex4(std::string_view s, std::size_t& i, uint32_t& out) {
    if (i + 4 > s.size()) return false;
    uint32_t v = 0;
    for (int k = 0; k < 4; ++k) {
        const int h = hex_value(s[i + static_cast<std::size_t>(k)]);
        if (h < 0) return false;
        v = (v << 4) | static_cast<uint32_t>(h);
    }
    i += 4;
    out = v;
    return true;
}

bool parse_string(std::string_view s, std::size_t& i, std::string& out) {
    if (i >= s.size() || s[i] != '"') return false;
    ++i;
    out.clear();
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == '"') {
            ++i;
            return true;
        }
        if (c < 0x20u) return false; // raw control character is invalid JSON
        if (c != '\\') {
            out.push_back(static_cast<char>(c));
            ++i;
            continue;
        }
        ++i;
        if (i >= s.size()) return false;
        const char esc = s[i++];
        switch (esc) {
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
            if (!parse_hex4(s, i, cp)) return false;
            if (cp >= 0xD800u && cp <= 0xDBFFu) {
                if (i + 2 > s.size() || s[i] != '\\' || s[i + 1] != 'u') return false;
                i += 2;
                uint32_t low = 0;
                if (!parse_hex4(s, i, low)) return false;
                if (low < 0xDC00u || low > 0xDFFFu) return false;
                cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
            } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                return false;
            }
            append_utf8(out, cp);
            break;
        }
        default:
            return false;
        }
    }
    return false;
}

bool parse_number(std::string_view s, std::size_t& i, double& out) {
    const std::size_t start = i;
    if (i < s.size() && (s[i] == '-' || s[i] == '+')) ++i;
    bool digits = false;
    while (i < s.size()) {
        const char c = s[i];
        if ((c >= '0' && c <= '9')) {
            digits = true;
            ++i;
        } else if (c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-') {
            ++i;
        } else {
            break;
        }
    }
    if (!digits || i == start) return false;
    const std::string token(s.substr(start, i - start));
    char* end = nullptr;
    errno = 0;
    const double v = std::strtod(token.c_str(), &end);
    if (errno != 0 || end == nullptr || *end != '\0' || !std::isfinite(v)) return false;
    out = v;
    return true;
}

bool parse_value(std::string_view s, std::size_t& i, JsonField& field) {
    skip_ws(s, i);
    if (i >= s.size()) return false;
    const char c = s[i];
    if (c == '"') {
        field.type = JsonField::Type::String;
        return parse_string(s, i, field.str);
    }
    if (c == '-' || c == '+' || (c >= '0' && c <= '9')) {
        field.type = JsonField::Type::Number;
        return parse_number(s, i, field.num);
    }
    if (s.substr(i, 4) == "true") {
        i += 4;
        field.type = JsonField::Type::Bool;
        field.boolean = true;
        return true;
    }
    if (s.substr(i, 5) == "false") {
        i += 5;
        field.type = JsonField::Type::Bool;
        field.boolean = false;
        return true;
    }
    if (s.substr(i, 4) == "null") {
        i += 4;
        field.type = JsonField::Type::Null;
        return true;
    }
    return false; // nested objects/arrays and anything else are rejected
}

} // namespace

bool parse_flat_object(std::string_view json, std::vector<JsonField>& out) {
    out.clear();
    std::size_t i = 0;
    skip_ws(json, i);
    if (i >= json.size() || json[i] != '{') return false;
    ++i;
    skip_ws(json, i);
    if (i < json.size() && json[i] == '}') {
        ++i;
        skip_ws(json, i);
        return i == json.size();
    }
    while (i < json.size()) {
        skip_ws(json, i);
        JsonField field;
        if (!parse_string(json, i, field.key)) return false;
        skip_ws(json, i);
        if (i >= json.size() || json[i] != ':') return false;
        ++i;
        if (!parse_value(json, i, field)) return false;
        out.push_back(std::move(field));
        skip_ws(json, i);
        if (i >= json.size()) return false;
        if (json[i] == ',') {
            ++i;
            continue;
        }
        if (json[i] == '}') {
            ++i;
            skip_ws(json, i);
            return i == json.size();
        }
        return false;
    }
    return false;
}

const JsonField* find_field(const std::vector<JsonField>& fields, std::string_view key) {
    for (auto it = fields.rbegin(); it != fields.rend(); ++it) {
        if (it->key == key) return &*it;
    }
    return nullptr;
}

bool field_string(const std::vector<JsonField>& fields, std::string_view key, std::string& out) {
    const JsonField* f = find_field(fields, key);
    if (!f || f->type != JsonField::Type::String) return false;
    out = f->str;
    return true;
}

bool field_number(const std::vector<JsonField>& fields, std::string_view key, double& out) {
    const JsonField* f = find_field(fields, key);
    if (!f || f->type != JsonField::Type::Number) return false;
    out = f->num;
    return true;
}

bool field_int(const std::vector<JsonField>& fields, std::string_view key, int64_t& out) {
    double v = 0.0;
    if (!field_number(fields, key, v)) return false;
    if (!(v >= -9007199254740992.0 && v <= 9007199254740992.0)) return false;
    if (std::floor(v) != v) return false;
    out = static_cast<int64_t>(v);
    return true;
}

std::string escape_json_string(std::string_view text) {
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(text.size() + 8);
    for (const char raw : text) {
        const unsigned char c = static_cast<unsigned char>(raw);
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20u) {
                out += "\\u00";
                out.push_back(kHex[(c >> 4) & 0x0Fu]);
                out.push_back(kHex[c & 0x0Fu]);
            } else {
                out.push_back(raw);
            }
            break;
        }
    }
    return out;
}

JsonBuilder::JsonBuilder() : out_("{") {}

void JsonBuilder::key_prefix(std::string_view key) {
    if (!first_) out_.push_back(',');
    first_ = false;
    out_.push_back('"');
    out_ += escape_json_string(key);
    out_ += "\":";
}

JsonBuilder& JsonBuilder::add_string(std::string_view key, std::string_view value) {
    key_prefix(key);
    out_.push_back('"');
    out_ += escape_json_string(value);
    out_.push_back('"');
    return *this;
}

JsonBuilder& JsonBuilder::add_number(std::string_view key, int64_t value) {
    key_prefix(key);
    out_ += std::to_string(value);
    return *this;
}

JsonBuilder& JsonBuilder::add_bool(std::string_view key, bool value) {
    key_prefix(key);
    out_ += value ? "true" : "false";
    return *this;
}

std::string JsonBuilder::str() const {
    return out_ + "}";
}

} // namespace fp
