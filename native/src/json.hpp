#pragma once

// Small recursive JSON value/parser for the Vicord bridge protocol (objects, arrays, strings,
// numbers, bool, null). No external dependencies; tolerant of unknown fields.

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace vicord {

struct JsonValue {
    enum class Type { Null, Bool, Number, String, Array, Object };

    Type type = Type::Null;
    bool boolean = false;
    double number = 0.0;
    std::string string;
    std::vector<JsonValue> array;
    std::vector<std::pair<std::string, JsonValue>> object;

    bool is_null() const { return type == Type::Null; }
    bool is_bool() const { return type == Type::Bool; }
    bool is_number() const { return type == Type::Number; }
    bool is_string() const { return type == Type::String; }
    bool is_array() const { return type == Type::Array; }
    bool is_object() const { return type == Type::Object; }

    // Object member lookup; returns nullptr when missing or not an object.
    const JsonValue* get(const char* key) const;
    bool has(const char* key) const { return get(key) != nullptr; }
    std::string str(const char* key, const std::string& def = std::string()) const;
    long long integer(const char* key, long long def = 0) const;
    double real(const char* key, double def = 0.0) const;
    bool flag(const char* key, bool def = false) const;

    static JsonValue parse(const std::string& text, bool* ok = nullptr);
};

// Escapes a UTF-8 string for embedding inside JSON double quotes (without the quotes).
std::string json_escape(const std::string& s);

}  // namespace vicord
