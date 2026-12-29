#pragma once

// Tiny flat JSON helpers for the Friends Phone (WhatsUp) network bridge.
// The bridge protocol (server lines and VISE event payloads) uses flat JSON
// objects with string / number / boolean values; no nested objects/arrays.

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fp {

struct JsonField {
    enum class Type { String, Number, Bool, Null };
    std::string key;
    Type type = Type::Null;
    std::string str;
    double num = 0.0;
    bool boolean = false;
};

bool parse_flat_object(std::string_view json, std::vector<JsonField>& out);

const JsonField* find_field(const std::vector<JsonField>& fields, std::string_view key);

bool field_string(const std::vector<JsonField>& fields, std::string_view key, std::string& out);
bool field_number(const std::vector<JsonField>& fields, std::string_view key, double& out);
bool field_int(const std::vector<JsonField>& fields, std::string_view key, int64_t& out);

std::string escape_json_string(std::string_view text);

class JsonBuilder {
public:
    JsonBuilder();
    JsonBuilder& add_string(std::string_view key, std::string_view value);
    JsonBuilder& add_number(std::string_view key, int64_t value);
    JsonBuilder& add_bool(std::string_view key, bool value);
    [[nodiscard]] std::string str() const;

private:
    void key_prefix(std::string_view key);
    std::string out_;
    bool first_ = true;
};

} // namespace fp
