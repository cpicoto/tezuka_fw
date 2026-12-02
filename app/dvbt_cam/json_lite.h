#pragma once
// Minimal zero-dependency JSON parser & serializer for dvbt-cam (C++20).

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>
#include <variant>
#include <vector>

struct Json {
    using Array  = std::vector<Json>;
    using Object = std::map<std::string, Json>;

    std::variant<std::nullptr_t, bool, double, std::string, Array, Object> v;

    Json() : v(nullptr) {}
    Json(std::nullptr_t) : v(nullptr) {}
    Json(bool b) : v(b) {}
    Json(int i) : v(static_cast<double>(i)) {}
    Json(int64_t i) : v(static_cast<double>(i)) {}
    Json(uint64_t i) : v(static_cast<double>(i)) {}
    Json(double d) : v(std::isfinite(d) ? d : 0.0) {}
    Json(const char* s) : v(std::string(s ? s : "")) {}
    Json(std::string s) : v(std::move(s)) {}
    Json(Array a) : v(std::move(a)) {}
    Json(Object o) : v(std::move(o)) {}

    static Json object() { return Json(Object{}); }
    static Json array() { return Json(Array{}); }

    bool is_null() const { return std::holds_alternative<std::nullptr_t>(v); }
    bool is_bool() const { return std::holds_alternative<bool>(v); }
    bool is_num() const { return std::holds_alternative<double>(v); }
    bool is_str() const { return std::holds_alternative<std::string>(v); }
    bool is_arr() const { return std::holds_alternative<Array>(v); }
    bool is_obj() const { return std::holds_alternative<Object>(v); }

    bool as_bool(bool def = false) const {
        if (auto* b = std::get_if<bool>(&v)) return *b;
        if (auto* d = std::get_if<double>(&v)) return *d != 0.0;
        if (auto* s = std::get_if<std::string>(&v)) return *s == "true" || *s == "1";
        return def;
    }
    double as_num(double def = 0.0) const {
        if (auto* d = std::get_if<double>(&v)) return *d;
        if (auto* b = std::get_if<bool>(&v)) return *b ? 1.0 : 0.0;
        if (auto* s = std::get_if<std::string>(&v)) {
            char* end = nullptr;
            double x = std::strtod(s->c_str(), &end);
            if (end && end != s->c_str()) return x;
        }
        return def;
    }
    int as_int(int def = 0) const { return static_cast<int>(std::llround(as_num(def))); }
    std::string as_str(const std::string& def = "") const {
        if (auto* s = std::get_if<std::string>(&v)) return *s;
        if (auto* d = std::get_if<double>(&v)) {
            char buf[64];
            if (std::floor(*d) == *d && std::fabs(*d) < 1e15)
                std::snprintf(buf, sizeof(buf), "%.0f", *d);
            else
                std::snprintf(buf, sizeof(buf), "%g", *d);
            return buf;
        }
        if (auto* b = std::get_if<bool>(&v)) return *b ? "true" : "false";
        return def;
    }

    Array& arr() {
        if (!is_arr()) v = Array{};
        return std::get<Array>(v);
    }
    const Array& arr() const {
        static const Array empty;
        return is_arr() ? std::get<Array>(v) : empty;
    }
    Object& obj() {
        if (!is_obj()) v = Object{};
        return std::get<Object>(v);
    }
    const Object& obj() const {
        static const Object empty;
        return is_obj() ? std::get<Object>(v) : empty;
    }

    bool has(const std::string& k) const {
        if (!is_obj()) return false;
        return std::get<Object>(v).count(k) > 0;
    }
    Json& operator[](const std::string& k) { return obj()[k]; }
    const Json& get(const std::string& k) const {
        static const Json null_j;
        if (!is_obj()) return null_j;
        const auto& m = std::get<Object>(v);
        auto it = m.find(k);
        return it != m.end() ? it->second : null_j;
    }
    void push(Json item) { arr().push_back(std::move(item)); }

    static void write_escaped(std::string& out, const std::string& s) {
        out.push_back('"');
        for (unsigned char c : s) {
            switch (c) {
                case '"':  out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20) {
                        char buf[8];
                        std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                        out += buf;
                    } else {
                        out.push_back(static_cast<char>(c));
                    }
            }
        }
        out.push_back('"');
    }

    void dump_to(std::string& out, int indent = -1, int depth = 0) const {
        if (is_null()) {
            out += "null";
        } else if (auto* b = std::get_if<bool>(&v)) {
            out += (*b ? "true" : "false");
        } else if (auto* d = std::get_if<double>(&v)) {
            char buf[64];
            if (!std::isfinite(*d)) {
                out += "0";
            } else if (std::floor(*d) == *d && std::fabs(*d) < 9e15) {
                std::snprintf(buf, sizeof(buf), "%.0f", *d);
                out += buf;
            } else {
                std::snprintf(buf, sizeof(buf), "%.6g", *d);
                out += buf;
            }
        } else if (auto* s = std::get_if<std::string>(&v)) {
            write_escaped(out, *s);
        } else if (auto* a = std::get_if<Array>(&v)) {
            out.push_back('[');
            for (size_t i = 0; i < a->size(); ++i) {
                if (i) out.push_back(',');
                if (indent >= 0) {
                    out.push_back('\n');
                    out.append((depth + 1) * indent, ' ');
                }
                (*a)[i].dump_to(out, indent, depth + 1);
            }
            if (indent >= 0 && !a->empty()) {
                out.push_back('\n');
                out.append(depth * indent, ' ');
            }
            out.push_back(']');
        } else if (auto* o = std::get_if<Object>(&v)) {
            out.push_back('{');
            bool first = true;
            for (const auto& [k, val] : *o) {
                if (!first) out.push_back(',');
                first = false;
                if (indent >= 0) {
                    out.push_back('\n');
                    out.append((depth + 1) * indent, ' ');
                }
                write_escaped(out, k);
                out += (indent >= 0 ? ": " : ":");
                val.dump_to(out, indent, depth + 1);
            }
            if (indent >= 0 && !o->empty()) {
                out.push_back('\n');
                out.append(depth * indent, ' ');
            }
            out.push_back('}');
        }
    }

    std::string dump(int indent = -1) const {
        std::string out;
        out.reserve(256);
        dump_to(out, indent, 0);
        return out;
    }

    struct Parser {
        const std::string& s;
        size_t pos = 0;
        void skip_ws() {
            while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n'))
                ++pos;
        }
        bool parse_str(std::string& out) {
            if (pos >= s.size() || s[pos] != '"') return false;
            ++pos;
            out.clear();
            while (pos < s.size()) {
                char c = s[pos++];
                if (c == '"') return true;
                if (c == '\\' && pos < s.size()) {
                    char e = s[pos++];
                    switch (e) {
                        case '"': out.push_back('"'); break;
                        case '\\': out.push_back('\\'); break;
                        case '/': out.push_back('/'); break;
                        case 'b': out.push_back('\b'); break;
                        case 'f': out.push_back('\f'); break;
                        case 'n': out.push_back('\n'); break;
                        case 'r': out.push_back('\r'); break;
                        case 't': out.push_back('\t'); break;
                        case 'u':
                            if (pos + 4 <= s.size()) {
                                unsigned cp = std::strtoul(s.substr(pos, 4).c_str(), nullptr, 16);
                                pos += 4;
                                if (cp < 0x80) out.push_back(static_cast<char>(cp));
                                else if (cp < 0x800) {
                                    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                                    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                                } else {
                                    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                                    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                                    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                                }
                            }
                            break;
                        default: out.push_back(e); break;
                    }
                } else {
                    out.push_back(c);
                }
            }
            return false;
        }
        bool parse_val(Json& out, int depth = 0) {
            if (depth > 64) return false;
            skip_ws();
            if (pos >= s.size()) return false;
            char c = s[pos];
            if (c == '"') {
                std::string str;
                if (!parse_str(str)) return false;
                out = Json(std::move(str));
                return true;
            }
            if (c == '{') {
                ++pos;
                Object o;
                skip_ws();
                if (pos < s.size() && s[pos] == '}') { ++pos; out = Json(std::move(o)); return true; }
                while (pos < s.size()) {
                    skip_ws();
                    std::string key;
                    if (!parse_str(key)) return false;
                    skip_ws();
                    if (pos >= s.size() || s[pos] != ':') return false;
                    ++pos;
                    Json val;
                    if (!parse_val(val, depth + 1)) return false;
                    o[std::move(key)] = std::move(val);
                    skip_ws();
                    if (pos < s.size() && s[pos] == ',') { ++pos; continue; }
                    if (pos < s.size() && s[pos] == '}') { ++pos; out = Json(std::move(o)); return true; }
                    return false;
                }
                return false;
            }
            if (c == '[') {
                ++pos;
                Array a;
                skip_ws();
                if (pos < s.size() && s[pos] == ']') { ++pos; out = Json(std::move(a)); return true; }
                while (pos < s.size()) {
                    Json val;
                    if (!parse_val(val, depth + 1)) return false;
                    a.push_back(std::move(val));
                    skip_ws();
                    if (pos < s.size() && s[pos] == ',') { ++pos; continue; }
                    if (pos < s.size() && s[pos] == ']') { ++pos; out = Json(std::move(a)); return true; }
                    return false;
                }
                return false;
            }
            if (s.compare(pos, 4, "true") == 0)  { pos += 4; out = Json(true); return true; }
            if (s.compare(pos, 5, "false") == 0) { pos += 5; out = Json(false); return true; }
            if (s.compare(pos, 4, "null") == 0)  { pos += 4; out = Json(nullptr); return true; }
            char* end = nullptr;
            double d = std::strtod(s.c_str() + pos, &end);
            if (end && end != s.c_str() + pos) {
                pos = static_cast<size_t>(end - s.c_str());
                out = Json(d);
                return true;
            }
            return false;
        }
    };

    static bool parse(const std::string& s, Json& out) {
        Parser p{s, 0};
        return p.parse_val(out, 0);
    }
};
