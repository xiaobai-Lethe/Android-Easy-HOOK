#pragma once

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace white_fw {

/** Minimal zero-dependency JSON value/parser/serializer for framework configs & manifests. */
struct JsonValue {
    enum class Type { kNull, kBool, kNumber, kString, kArray, kObject };

    Type type = Type::kNull;
    bool bool_val = false;
    double num_val = 0.0;
    std::string str_val;
    std::vector<JsonValue> arr_val;
    std::map<std::string, JsonValue> obj_val;

    static JsonValue Null() { return JsonValue{}; }
    static JsonValue Bool(bool v) {
        JsonValue j;
        j.type = Type::kBool;
        j.bool_val = v;
        return j;
    }
    static JsonValue Int(int64_t v) {
        JsonValue j;
        j.type = Type::kNumber;
        j.num_val = static_cast<double>(v);
        return j;
    }
    static JsonValue String(std::string v) {
        JsonValue j;
        j.type = Type::kString;
        j.str_val = std::move(v);
        return j;
    }
    static JsonValue Array() {
        JsonValue j;
        j.type = Type::kArray;
        return j;
    }
    static JsonValue Object() {
        JsonValue j;
        j.type = Type::kObject;
        return j;
    }

    bool IsObject() const { return type == Type::kObject; }
    bool IsArray() const { return type == Type::kArray; }
    bool IsString() const { return type == Type::kString; }
    bool IsBool() const { return type == Type::kBool; }
    bool IsNumber() const { return type == Type::kNumber; }

    const JsonValue* Get(const std::string& key) const {
        if (type != Type::kObject) return nullptr;
        auto it = obj_val.find(key);
        return it == obj_val.end() ? nullptr : &it->second;
    }

    std::string GetString(const std::string& key, const std::string& def = "") const {
        const JsonValue* v = Get(key);
        return (v && v->IsString()) ? v->str_val : def;
    }

    bool GetBool(const std::string& key, bool def = false) const {
        const JsonValue* v = Get(key);
        return (v && v->IsBool()) ? v->bool_val : def;
    }

    int64_t GetInt(const std::string& key, int64_t def = 0) const {
        const JsonValue* v = Get(key);
        return (v && v->IsNumber()) ? static_cast<int64_t>(v->num_val) : def;
    }

    static std::string Escape(std::string_view s) {
        std::string out;
        out.reserve(s.size() + 4);
        out.push_back('"');
        for (unsigned char c : s) {
            switch (c) {
                case '"': out.append("\\\""); break;
                case '\\': out.append("\\\\"); break;
                case '\b': out.append("\\b"); break;
                case '\f': out.append("\\f"); break;
                case '\n': out.append("\\n"); break;
                case '\r': out.append("\\r"); break;
                case '\t': out.append("\\t"); break;
                default:
                    if (c < 0x20) {
                        char buf[8];
                        std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                        out.append(buf);
                    } else {
                        out.push_back(static_cast<char>(c));
                    }
                    break;
            }
        }
        out.push_back('"');
        return out;
    }

    std::string Dump() const {
        switch (type) {
            case Type::kNull: return "null";
            case Type::kBool: return bool_val ? "true" : "false";
            case Type::kNumber: {
                const int64_t as_int = static_cast<int64_t>(num_val);
                if (static_cast<double>(as_int) == num_val) {
                    return std::to_string(as_int);
                }
                char buf[64];
                std::snprintf(buf, sizeof(buf), "%.6g", num_val);
                return buf;
            }
            case Type::kString: return Escape(str_val);
            case Type::kArray: {
                std::string out = "[";
                for (std::size_t i = 0; i < arr_val.size(); ++i) {
                    if (i > 0) out.push_back(',');
                    out.append(arr_val[i].Dump());
                }
                out.push_back(']');
                return out;
            }
            case Type::kObject: {
                std::string out = "{";
                bool first = true;
                for (const auto& [k, v] : obj_val) {
                    if (!first) out.push_back(',');
                    first = false;
                    out.append(Escape(k));
                    out.push_back(':');
                    out.append(v.Dump());
                }
                out.push_back('}');
                return out;
            }
        }
        return "null";
    }
};

class JsonParser {
  public:
    static bool Parse(std::string_view input, JsonValue& out) {
        JsonParser p(input);
        p.SkipWs();
        if (!p.ParseValue(out)) return false;
        p.SkipWs();
        return p.pos_ == p.s_.size();
    }

  private:
    explicit JsonParser(std::string_view s) : s_(s) {}

    void SkipWs() {
        while (pos_ < s_.size() &&
               (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n')) {
            ++pos_;
        }
    }

    bool ParseValue(JsonValue& out) {
        SkipWs();
        if (pos_ >= s_.size()) return false;
        const char c = s_[pos_];
        if (c == '{') return ParseObject(out);
        if (c == '[') return ParseArray(out);
        if (c == '"') {
            out = JsonValue::String({});
            return ParseString(out.str_val);
        }
        if (c == 't' && s_.substr(pos_, 4) == "true") {
            pos_ += 4;
            out = JsonValue::Bool(true);
            return true;
        }
        if (c == 'f' && s_.substr(pos_, 5) == "false") {
            pos_ += 5;
            out = JsonValue::Bool(false);
            return true;
        }
        if (c == 'n' && s_.substr(pos_, 4) == "null") {
            pos_ += 4;
            out = JsonValue::Null();
            return true;
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            return ParseNumber(out);
        }
        return false;
    }

    bool ParseObject(JsonValue& out) {
        ++pos_;  // '{'
        out = JsonValue::Object();
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            return true;
        }
        while (pos_ < s_.size()) {
            SkipWs();
            if (pos_ >= s_.size() || s_[pos_] != '"') return false;
            std::string key;
            if (!ParseString(key)) return false;
            SkipWs();
            if (pos_ >= s_.size() || s_[pos_] != ':') return false;
            ++pos_;
            JsonValue val;
            if (!ParseValue(val)) return false;
            out.obj_val[std::move(key)] = std::move(val);
            SkipWs();
            if (pos_ < s_.size() && s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < s_.size() && s_[pos_] == '}') {
                ++pos_;
                return true;
            }
            return false;
        }
        return false;
    }

    bool ParseArray(JsonValue& out) {
        ++pos_;  // '['
        out = JsonValue::Array();
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            return true;
        }
        while (pos_ < s_.size()) {
            JsonValue elem;
            if (!ParseValue(elem)) return false;
            out.arr_val.push_back(std::move(elem));
            SkipWs();
            if (pos_ < s_.size() && s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < s_.size() && s_[pos_] == ']') {
                ++pos_;
                return true;
            }
            return false;
        }
        return false;
    }

    bool ParseString(std::string& out) {
        ++pos_;  // '"'
        out.clear();
        while (pos_ < s_.size()) {
            const char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= s_.size()) return false;
                const char e = s_[pos_++];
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
                        if (pos_ + 4 > s_.size()) return false;
                        unsigned int code = 0;
                        for (int i = 0; i < 4; ++i) {
                            const char h = s_[pos_++];
                            code <<= 4;
                            if (h >= '0' && h <= '9') code |= static_cast<unsigned int>(h - '0');
                            else if (h >= 'a' && h <= 'f') code |= static_cast<unsigned int>(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') code |= static_cast<unsigned int>(h - 'A' + 10);
                            else return false;
                        }
                        if (code < 0x80) {
                            out.push_back(static_cast<char>(code));
                        } else if (code < 0x800) {
                            out.push_back(static_cast<char>(0xC0 | (code >> 6)));
                            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                        } else {
                            out.push_back(static_cast<char>(0xE0 | (code >> 12)));
                            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
                            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                        }
                        break;
                    }
                    default: return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool ParseNumber(JsonValue& out) {
        const std::size_t start = pos_;
        if (s_[pos_] == '-') ++pos_;
        while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        std::string tmp(s_.substr(start, pos_ - start));
        char* end = nullptr;
        const double val = std::strtod(tmp.c_str(), &end);
        if (end == tmp.c_str() || *end != '\0') return false;
        out.type = JsonValue::Type::kNumber;
        out.num_val = val;
        return true;
    }

    std::string_view s_;
    std::size_t pos_ = 0;
};

}  // namespace white_fw
