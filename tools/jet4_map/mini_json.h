#pragma once
// Minimal, dependency-free JSON reader used by the jet4 mapping CLI.
// It intentionally supports only the subset needed by schema_mapping.json:
// objects, arrays, strings (with \u escapes), numbers, booleans and null.
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace minijson {

struct Value {
    enum class Type { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    bool boolean = false;
    double number = 0.0;
    std::string string;
    std::vector<Value> array;
    std::vector<std::pair<std::string, Value>> object;

    bool is_null() const { return type == Type::Null; }
    bool is_string() const { return type == Type::String; }
    bool is_array() const { return type == Type::Array; }
    bool is_object() const { return type == Type::Object; }

    const Value* find(const std::string& key) const {
        if (type != Type::Object) return nullptr;
        for (const auto& kv : object)
            if (kv.first == key) return &kv.second;
        return nullptr;
    }
};

class Parser {
public:
    explicit Parser(const std::string& text) : s_(text) {}

    bool parse(Value& out, std::string& error) {
        skip_ws();
        if (!parse_value(out, error)) return false;
        skip_ws();
        if (pos_ != s_.size()) {
            error = "trailing characters at offset " + std::to_string(pos_);
            return false;
        }
        return true;
    }

private:
    const std::string& s_;
    std::size_t pos_ = 0;

    void skip_ws() {
        while (pos_ < s_.size() &&
               (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n'))
            ++pos_;
    }

    bool fail(std::string& error, const std::string& msg) {
        error = msg + " at offset " + std::to_string(pos_);
        return false;
    }

    bool parse_value(Value& out, std::string& error) {
        if (pos_ >= s_.size()) return fail(error, "unexpected end of input");
        char c = s_[pos_];
        switch (c) {
            case '{': return parse_object(out, error);
            case '[': return parse_array(out, error);
            case '"':
                out.type = Value::Type::String;
                return parse_string(out.string, error);
            case 't':
                if (s_.compare(pos_, 4, "true") != 0) return fail(error, "expected true");
                pos_ += 4;
                out.type = Value::Type::Bool;
                out.boolean = true;
                return true;
            case 'f':
                if (s_.compare(pos_, 5, "false") != 0) return fail(error, "expected false");
                pos_ += 5;
                out.type = Value::Type::Bool;
                out.boolean = false;
                return true;
            case 'n':
                if (s_.compare(pos_, 4, "null") != 0) return fail(error, "expected null");
                pos_ += 4;
                out.type = Value::Type::Null;
                return true;
            default:
                return parse_number(out, error);
        }
    }

    bool parse_number(Value& out, std::string& error) {
        const std::size_t start = pos_;
        if (pos_ < s_.size() && (s_[pos_] == '-' || s_[pos_] == '+')) ++pos_;
        while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '-' || s_[pos_] == '+')) ++pos_;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        if (pos_ == start) return fail(error, "invalid value");
        const std::string token = s_.substr(start, pos_ - start);
        char* end = nullptr;
        out.number = std::strtod(token.c_str(), &end);
        if (!end || *end != '\0') return fail(error, "invalid number");
        out.type = Value::Type::Number;
        return true;
    }

    static void append_utf8(std::string& out, std::uint32_t cp) {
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

    bool parse_hex4(std::uint32_t& cp, std::string& error) {
        if (pos_ + 4 > s_.size()) return fail(error, "truncated \\u escape");
        cp = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s_[pos_ + i];
            cp <<= 4;
            if (c >= '0' && c <= '9') cp |= static_cast<std::uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') cp |= static_cast<std::uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') cp |= static_cast<std::uint32_t>(c - 'A' + 10);
            else return fail(error, "invalid \\u escape");
        }
        pos_ += 4;
        return true;
    }

    bool parse_string(std::string& out, std::string& error) {
        if (s_[pos_] != '"') return fail(error, "expected string");
        ++pos_;
        out.clear();
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '"') return true;
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (pos_ >= s_.size()) return fail(error, "truncated escape");
            char e = s_[pos_++];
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
                    std::uint32_t cp = 0;
                    if (!parse_hex4(cp, error)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF && pos_ + 6 <= s_.size() &&
                        s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
                        pos_ += 2;
                        std::uint32_t low = 0;
                        if (!parse_hex4(low, error)) return false;
                        if (low >= 0xDC00 && low <= 0xDFFF)
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    }
                    append_utf8(out, cp);
                    break;
                }
                default: return fail(error, "invalid escape");
            }
        }
        return fail(error, "unterminated string");
    }

    bool parse_array(Value& out, std::string& error) {
        ++pos_; // [
        out.type = Value::Type::Array;
        out.array.clear();
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == ']') { ++pos_; return true; }
        while (true) {
            Value v;
            skip_ws();
            if (!parse_value(v, error)) return false;
            out.array.push_back(std::move(v));
            skip_ws();
            if (pos_ >= s_.size()) return fail(error, "unterminated array");
            if (s_[pos_] == ',') { ++pos_; continue; }
            if (s_[pos_] == ']') { ++pos_; return true; }
            return fail(error, "expected , or ]");
        }
    }

    bool parse_object(Value& out, std::string& error) {
        ++pos_; // {
        out.type = Value::Type::Object;
        out.object.clear();
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == '}') { ++pos_; return true; }
        while (true) {
            skip_ws();
            std::string key;
            if (pos_ >= s_.size() || s_[pos_] != '"')
                return fail(error, "expected object key");
            if (!parse_string(key, error)) return false;
            skip_ws();
            if (pos_ >= s_.size() || s_[pos_] != ':')
                return fail(error, "expected :");
            ++pos_;
            Value v;
            skip_ws();
            if (!parse_value(v, error)) return false;
            out.object.emplace_back(std::move(key), std::move(v));
            skip_ws();
            if (pos_ >= s_.size()) return fail(error, "unterminated object");
            if (s_[pos_] == ',') { ++pos_; continue; }
            if (s_[pos_] == '}') { ++pos_; return true; }
            return fail(error, "expected , or }");
        }
    }
};

inline bool parse(const std::string& text, Value& out, std::string& error) {
    Parser p(text);
    return p.parse(out, error);
}

inline std::string get_string(const Value& v, const std::string& key, const std::string& fallback = {}) {
    const Value* p = v.find(key);
    return (p && p->is_string()) ? p->string : fallback;
}

inline bool get_bool(const Value& v, const std::string& key, bool fallback = false) {
    const Value* p = v.find(key);
    return (p && p->type == Value::Type::Bool) ? p->boolean : fallback;
}

inline double get_number(const Value& v, const std::string& key, double fallback = 0.0) {
    const Value* p = v.find(key);
    return (p && p->type == Value::Type::Number) ? p->number : fallback;
}

} // namespace minijson
