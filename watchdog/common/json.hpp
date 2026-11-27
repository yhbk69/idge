#pragma once
// Minimal UTF-8 JSON value + parser/serializer. Header-only, C++17, no deps.
// Numbers are stored as double; all integers used by the protocol (ms
// timestamps, byte counts) are well within the 2^53 exact-integer range.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace wd {

class Json {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };
    using Ptr = std::shared_ptr<Json>;
    using Members = std::map<std::string, Ptr>;
    using Items = std::vector<Ptr>;

    Json() = default;
    Json(bool v) : type_(Type::Bool), boolean_(v) {}
    Json(double v) : type_(Type::Number), number_(v) {}
    Json(float v) : type_(Type::Number), number_(static_cast<double>(v)) {}
    Json(const std::string& v) : type_(Type::String), string_(v) {}
    Json(std::string&& v) : type_(Type::String), string_(std::move(v)) {}
    Json(const char* v) : type_(Type::String), string_(v ? v : "") {}

    template <typename T, typename std::enable_if<
        std::is_integral<T>::value &&
        !std::is_same<typename std::decay<T>::type, bool>::value, int>::type = 0>
    Json(T v) : type_(Type::Number), number_(static_cast<double>(v)) {}

    static Json object() { Json j; j.type_ = Type::Object; return j; }
    static Json array()  { Json j; j.type_ = Type::Array;  return j; }
    static Json null()   { return Json(); }

    static Json parse(const std::string& text, std::string* err = nullptr);

    Type type() const { return type_; }
    bool isNull()   const { return type_ == Type::Null; }
    bool isBool()   const { return type_ == Type::Bool; }
    bool isNumber() const { return type_ == Type::Number; }
    bool isString() const { return type_ == Type::String; }
    bool isArray()  const { return type_ == Type::Array; }
    bool isObject() const { return type_ == Type::Object; }

    bool has(const std::string& key) const {
        return type_ == Type::Object && members_.find(key) != members_.end();
    }
    Json get(const std::string& key) const {
        if (type_ != Type::Object) return Json();
        auto it = members_.find(key);
        return it == members_.end() ? Json() : *it->second;
    }
    void set(const std::string& key, Json value) {
        type_ = Type::Object;
        members_[key] = std::make_shared<Json>(std::move(value));
    }
    void erase(const std::string& key) {
        if (type_ == Type::Object) members_.erase(key);
    }
    void push(Json value) {
        type_ = Type::Array;
        items_.push_back(std::make_shared<Json>(std::move(value)));
    }
    Json at(size_t index) const {
        if (type_ != Type::Array || index >= items_.size()) return Json();
        return *items_[index];
    }
    size_t size() const {
        if (type_ == Type::Array) return items_.size();
        if (type_ == Type::Object) return members_.size();
        return 0;
    }
    const Items& items() const { return items_; }
    const Members& members() const { return members_; }

    std::string str(const std::string& def = "") const {
        return type_ == Type::String ? string_ : def;
    }
    double num(double def = 0.0) const {
        return type_ == Type::Number ? number_ : def;
    }
    int64_t integer(int64_t def = 0) const {
        return type_ == Type::Number ? static_cast<int64_t>(number_) : def;
    }
    bool boolean(bool def = false) const {
        return type_ == Type::Bool ? boolean_ : def;
    }

    Json clone() const {
        Json r;
        r.type_ = type_; r.boolean_ = boolean_; r.number_ = number_; r.string_ = string_;
        for (const auto& p : items_) r.items_.push_back(std::make_shared<Json>(p->clone()));
        for (const auto& kv : members_) r.members_[kv.first] = std::make_shared<Json>(kv.second->clone());
        return r;
    }

    std::string dump() const { std::string out; write(out, false, 0); return out; }
    std::string pretty() const { std::string out; write(out, true, 0); return out; }

private:
    Type type_ = Type::Null;
    bool boolean_ = false;
    double number_ = 0.0;
    std::string string_;
    Items items_;
    Members members_;

    static void quote(std::string& out, const std::string& s) {
        out.push_back('"');
        for (unsigned char c : s) {
            switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20) {
                    char b[8];
                    std::snprintf(b, sizeof(b), "\\u%04x", static_cast<unsigned>(c));
                    out += b;
                } else {
                    out.push_back(static_cast<char>(c));
                }
            }
        }
        out.push_back('"');
    }

    void write(std::string& out, bool pretty, int depth) const {
        switch (type_) {
        case Type::Null:   out += "null"; break;
        case Type::Bool:   out += boolean_ ? "true" : "false"; break;
        case Type::Number: {
            char b[64];
            if (std::isfinite(number_) && number_ == std::floor(number_) &&
                std::fabs(number_) < 9.0e15) {
                std::snprintf(b, sizeof(b), "%.0f", number_);
            } else {
                std::snprintf(b, sizeof(b), "%.17g", number_);
            }
            out += b;
            break;
        }
        case Type::String: quote(out, string_); break;
        case Type::Array: {
            out.push_back('[');
            for (size_t i = 0; i < items_.size(); ++i) {
                if (i) out.push_back(',');
                if (pretty) { out.push_back('\n'); out.append(static_cast<size_t>(depth + 1) * 2, ' '); }
                items_[i]->write(out, pretty, depth + 1);
            }
            if (pretty && !items_.empty()) { out.push_back('\n'); out.append(static_cast<size_t>(depth) * 2, ' '); }
            out.push_back(']');
            break;
        }
        case Type::Object: {
            out.push_back('{');
            bool first = true;
            for (const auto& kv : members_) {
                if (!first) out.push_back(',');
                first = false;
                if (pretty) { out.push_back('\n'); out.append(static_cast<size_t>(depth + 1) * 2, ' '); }
                quote(out, kv.first);
                out.push_back(':');
                if (pretty) out.push_back(' ');
                kv.second->write(out, pretty, depth + 1);
            }
            if (pretty && !members_.empty()) { out.push_back('\n'); out.append(static_cast<size_t>(depth) * 2, ' '); }
            out.push_back('}');
            break;
        }
        }
    }

    struct Parser {
        const std::string& s;
        size_t i = 0;
        std::string err;
        explicit Parser(const std::string& text) : s(text) {}
        bool eof() const { return i >= s.size(); }
        void skip() {
            while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
        }
        bool fail(const std::string& m) {
            if (err.empty()) err = m + " at byte " + std::to_string(i);
            return false;
        }
        bool value(Json& out) {
            skip();
            if (eof()) return fail("unexpected end of input");
            const char c = s[i];
            if (c == '{') return object(out);
            if (c == '[') return array(out);
            if (c == '"') { std::string v; if (!string(&v)) return false; out = Json(std::move(v)); return true; }
            if (c == 't' && s.compare(i, 4, "true") == 0)  { i += 4; out = Json(true);  return true; }
            if (c == 'f' && s.compare(i, 5, "false") == 0) { i += 5; out = Json(false); return true; }
            if (c == 'n' && s.compare(i, 4, "null") == 0)  { i += 4; out = Json();      return true; }
            if (c == '-' || (c >= '0' && c <= '9')) return number(out);
            return fail("unexpected character");
        }
        bool hex4(uint32_t& cp) {
            if (i + 4 > s.size()) return fail("truncated \\u escape");
            cp = 0;
            for (int k = 0; k < 4; ++k) {
                const char h = s[i++];
                cp <<= 4;
                if (h >= '0' && h <= '9') cp |= static_cast<uint32_t>(h - '0');
                else if (h >= 'a' && h <= 'f') cp |= static_cast<uint32_t>(h - 'a' + 10);
                else if (h >= 'A' && h <= 'F') cp |= static_cast<uint32_t>(h - 'A' + 10);
                else return fail("bad hex digit");
            }
            return true;
        }
        static void utf8(std::string& out, uint32_t cp) {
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
        bool string(std::string* out) {
            if (eof() || s[i] != '"') return fail("expected string");
            ++i;
            while (i < s.size()) {
                const unsigned char c = static_cast<unsigned char>(s[i++]);
                if (c == '"') return true;
                if (c < 0x20) return fail("unescaped control character in string");
                if (c != '\\') { out->push_back(static_cast<char>(c)); continue; }
                if (eof()) return fail("truncated escape");
                const char e = s[i++];
                switch (e) {
                case '"':  out->push_back('"');  break;
                case '\\': out->push_back('\\'); break;
                case '/':  out->push_back('/');  break;
                case 'b':  out->push_back('\b'); break;
                case 'f':  out->push_back('\f'); break;
                case 'n':  out->push_back('\n'); break;
                case 'r':  out->push_back('\r'); break;
                case 't':  out->push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!hex4(cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (i + 1 >= s.size() || s[i] != '\\' || s[i + 1] != 'u')
                            return fail("lone high surrogate");
                        i += 2;
                        uint32_t lo = 0;
                        if (!hex4(lo)) return false;
                        if (lo < 0xDC00 || lo > 0xDFFF) return fail("bad low surrogate");
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    utf8(*out, cp);
                    break;
                }
                default: return fail("unknown escape");
                }
            }
            return fail("unterminated string");
        }
        bool number(Json& out) {
            const char* begin = s.c_str() + i;
            char* end = nullptr;
            const double v = std::strtod(begin, &end);
            if (end == begin) return fail("invalid number");
            i += static_cast<size_t>(end - begin);
            out = Json(v);
            return true;
        }
        bool array(Json& out) {
            ++i; // '['
            out = Json::array();
            skip();
            if (!eof() && s[i] == ']') { ++i; return true; }
            for (;;) {
                Json item;
                if (!value(item)) return false;
                out.push(std::move(item));
                skip();
                if (eof()) return fail("unterminated array");
                if (s[i] == ',') { ++i; continue; }
                if (s[i] == ']') { ++i; return true; }
                return fail("expected ',' or ']'");
            }
        }
        bool object(Json& out) {
            ++i; // '{'
            out = Json::object();
            skip();
            if (!eof() && s[i] == '}') { ++i; return true; }
            for (;;) {
                skip();
                std::string key;
                if (!string(&key)) return false;
                skip();
                if (eof() || s[i] != ':') return fail("expected ':'");
                ++i;
                Json val;
                if (!value(val)) return false;
                out.set(key, std::move(val));
                skip();
                if (eof()) return fail("unterminated object");
                if (s[i] == ',') { ++i; continue; }
                if (s[i] == '}') { ++i; return true; }
                return fail("expected ',' or '}'");
            }
        }
    };
};

inline Json Json::parse(const std::string& text, std::string* err) {
    Parser p(text);
    Json v;
    if (!p.value(v)) {
        if (err) *err = p.err;
        return Json();
    }
    p.skip();
    if (!p.eof()) {
        if (err) *err = "trailing content at byte " + std::to_string(p.i);
        return Json();
    }
    return v;
}

} // namespace wd
