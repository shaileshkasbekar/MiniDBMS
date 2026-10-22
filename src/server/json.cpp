#include "server/json.h"

#include <cmath>
#include <cstdio>

namespace minidb::web {

std::string jsonString(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    out += '"';
    for (char ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += ch;
                }
        }
    }
    out += '"';
    return out;
}

std::string jsonValue(const Value& v) {
    if (v.isNull()) return "null";
    if (v.isInt()) {
        const int64_t x = v.asInt();
        constexpr int64_t kMaxSafe = 9007199254740991;  // 2^53 - 1
        return (x > kMaxSafe || x < -kMaxSafe) ? jsonString(v.toString()) : std::to_string(x);
    }
    if (v.isDouble()) return std::isfinite(v.asDouble()) ? v.toString() : jsonString(v.toString());
    return jsonString(v.asText());
}

namespace {

class FlatParser {
public:
    explicit FlatParser(const std::string& t) : t_(t) {}

    bool parse(std::map<std::string, std::string>& out, std::string& error) {
        skipSpace();
        if (!consume('{')) return fail(error, "expected '{'");
        skipSpace();
        if (consume('}')) return finish(error);
        for (;;) {
            std::string key, value;
            skipSpace();
            if (!parseString(key)) return fail(error, "expected a string key");
            skipSpace();
            if (!consume(':')) return fail(error, "expected ':'");
            skipSpace();
            if (!parseString(value)) return fail(error, "expected a string value for \"" + key + "\"");
            out[key] = value;
            skipSpace();
            if (consume(',')) continue;
            if (consume('}')) return finish(error);
            return fail(error, "expected ',' or '}'");
        }
    }

private:
    bool finish(std::string& error) {
        skipSpace();
        return pos_ == t_.size() || fail(error, "unexpected data after the object");
    }
    bool fail(std::string& error, const std::string& msg) {
        error = "Invalid JSON at offset " + std::to_string(pos_) + ": " + msg;
        return false;
    }
    void skipSpace() {
        while (pos_ < t_.size() && (t_[pos_] == ' ' || t_[pos_] == '\n' || t_[pos_] == '\r' || t_[pos_] == '\t'))
            ++pos_;
    }
    bool consume(char c) {
        if (pos_ < t_.size() && t_[pos_] == c) {
            ++pos_;
            return true;
        }
        return false;
    }
    bool hex4(unsigned& v) {
        if (pos_ + 4 > t_.size()) return false;
        v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = t_[pos_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<unsigned>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<unsigned>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<unsigned>(c - 'A' + 10);
            else return false;
        }
        return true;
    }
    static void appendUtf8(std::string& out, unsigned cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }
    bool parseString(std::string& out) {
        if (!consume('"')) return false;
        while (pos_ < t_.size()) {
            const char c = t_[pos_++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return false;
            if (c != '\\') {
                out += c;
                continue;
            }
            if (pos_ >= t_.size()) return false;
            const char e = t_[pos_++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    unsigned cp;
                    if (!hex4(cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF) {  // surrogate pair
                        unsigned low;
                        if (!consume('\\') || !consume('u') || !hex4(low) || low < 0xDC00 || low > 0xDFFF) return false;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        return false;
                    }
                    appendUtf8(out, cp);
                    break;
                }
                default: return false;
            }
        }
        return false;  // unterminated
    }

    const std::string& t_;
    size_t pos_ = 0;
};

}  // namespace

bool parseFlatJsonObject(const std::string& text, std::map<std::string, std::string>& out, std::string& error) {
    out.clear();
    return FlatParser(text).parse(out, error);
}

}  // namespace minidb::web
