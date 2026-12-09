#include "engine/data_io.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <tuple>

namespace minidb {

namespace {

std::string csvField(const Value& v) {
    if (v.isNull()) return "";
    std::string s = v.toString();
    if (v.isText() && (s.empty() || s.find_first_of(",\"\r\n") != std::string::npos || s.front() == ' ' || s.back() == ' ')) {
        std::string q = "\"";
        for (char c : s) q += c == '"' ? std::string("\"\"") : std::string(1, c);
        return q + "\"";
    }
    return s;
}

std::string jsonText(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    o += buf;
                } else {
                    o += static_cast<char>(c);
                }
        }
    }
    return o + "\"";
}

std::string jsonOf(const Value& v) {
    if (v.isNull()) return "null";
    if (v.isText()) return jsonText(v.asText());
    if (v.isDouble() && !std::isfinite(v.asDouble())) return "null";
    return v.toString();
}

// Text from a file -> value of the column's type.
Value convert(const std::string& text, bool quoted, const Column& c, const std::string& where) {
    if (!quoted && text.empty()) return Value::Null();
    if (!quoted && (text == "NULL" || text == "null") && c.type != DataType::Text) return Value::Null();
    switch (c.type) {
        case DataType::Text:
            return Value::Text(text);
        case DataType::Int: {
            char* end = nullptr;
            errno = 0;
            const long long v = std::strtoll(text.c_str(), &end, 10);
            if (end == text.c_str() || *end != '\0' || errno == ERANGE)
                throw DbError(where + ": '" + text + "' is not an INT (column " + c.name + ")");
            return Value::Int(v);
        }
        case DataType::Double: {
            char* end = nullptr;
            const double v = std::strtod(text.c_str(), &end);
            if (end == text.c_str() || *end != '\0')
                throw DbError(where + ": '" + text + "' is not a number (column " + c.name + ")");
            return Value::Double(v);
        }
    }
    return Value::Null();
}

std::vector<size_t> mapColumns(const std::vector<std::string>& names, const TableSchema& schema, const char* what) {
    std::vector<size_t> cols;
    std::set<std::string> seen;
    for (std::string n : names) {
        while (!n.empty() && std::isspace(static_cast<unsigned char>(n.back()))) n.pop_back();
        size_t b = 0;
        while (b < n.size() && std::isspace(static_cast<unsigned char>(n[b]))) ++b;
        n = n.substr(b);
        for (char& ch : n) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        const int c = schema.findColumn(n);
        if (c < 0) throw DbError(std::string(what) + " names column '" + n + "', which table '" + schema.name + "' does not have");
        if (!seen.insert(n).second) throw DbError(std::string(what) + " names column '" + n + "' twice");
        cols.push_back(static_cast<size_t>(c));
    }
    if (cols.empty()) throw DbError(std::string(what) + " has no columns");
    return cols;
}

}  // namespace

std::string toCsv(const QueryResult& r) {
    std::string out;
    for (size_t i = 0; i < r.columns.size(); ++i) out += (i ? "," : "") + csvField(Value::Text(r.columns[i]));
    out += "\r\n";
    for (const Row& row : r.rows) {
        for (size_t i = 0; i < row.size(); ++i) out += (i ? "," : "") + csvField(row[i]);
        out += "\r\n";
    }
    return out;
}

std::string toJson(const QueryResult& r) {
    std::string out = "[";
    for (size_t k = 0; k < r.rows.size(); ++k) {
        out += k ? ",\n {" : "\n {";
        for (size_t i = 0; i < r.columns.size() && i < r.rows[k].size(); ++i)
            out += (i ? ", " : "") + jsonText(r.columns[i]) + ": " + jsonOf(r.rows[k][i]);
        out += "}";
    }
    return out + (r.rows.empty() ? "]" : "\n]") + "\n";
}

ImportData parseCsv(const std::string& text, const TableSchema& schema) {
    // Split into records of (field, quoted) pairs.
    std::vector<std::vector<std::pair<std::string, bool>>> records;
    std::vector<size_t> lines;
    std::vector<std::pair<std::string, bool>> rec;
    std::string field;
    bool quoted = false, inQuotes = false, any = false;
    size_t line = 1, recLine = 1;
    size_t i = 0;
    if (text.compare(0, 3, "\xEF\xBB\xBF") == 0) i = 3;  // UTF-8 BOM (Excel)
    auto endField = [&]() {
        rec.emplace_back(field, quoted);
        field.clear();
        quoted = false;
    };
    auto endRecord = [&]() {
        endField();
        if (!(rec.size() == 1 && rec[0].first.empty() && !rec[0].second)) {
            records.push_back(rec);
            lines.push_back(recLine);
        }
        rec.clear();
        any = false;
    };
    for (; i < text.size(); ++i) {
        const char c = text[i];
        if (inQuotes) {
            if (c == '"') {
                if (i + 1 < text.size() && text[i + 1] == '"') {
                    field += '"';
                    ++i;
                } else {
                    inQuotes = false;
                }
            } else {
                if (c == '\n') ++line;
                field += c;
            }
            continue;
        }
        if (!any) recLine = line;
        any = true;
        if (c == '"' && field.empty()) {
            inQuotes = quoted = true;
        } else if (c == ',') {
            endField();
        } else if (c == '\r') {
            // ignored; '\n' ends the record
        } else if (c == '\n') {
            ++line;
            endRecord();
        } else {
            field += c;
        }
    }
    if (inQuotes) throw DbError("CSV line " + std::to_string(recLine) + ": a quoted field is not closed");
    if (any || !field.empty()) endRecord();
    if (records.empty()) throw DbError("The CSV file is empty (the first line must list the column names)");

    ImportData d;
    std::vector<std::string> header;
    for (const auto& f : records[0]) header.push_back(f.first);
    d.columns = mapColumns(header, schema, "The CSV header");
    for (size_t r = 1; r < records.size(); ++r) {
        const std::string where = "CSV line " + std::to_string(lines[r]);
        if (records[r].size() != d.columns.size())
            throw DbError(where + ": " + std::to_string(records[r].size()) + " fields, but the header has " +
                          std::to_string(d.columns.size()));
        Row row;
        for (size_t k = 0; k < d.columns.size(); ++k)
            row.push_back(convert(records[r][k].first, records[r][k].second, schema.columns[d.columns[k]], where));
        d.rows.push_back(std::move(row));
    }
    return d;
}

namespace {

// Minimal JSON reader for an array of flat objects.
struct JsonReader {
    const std::string& s;
    size_t p = 0;
    [[noreturn]] void fail(const std::string& msg) const {
        throw DbError("JSON at character " + std::to_string(p) + ": " + msg);
    }
    void ws() {
        while (p < s.size() && std::isspace(static_cast<unsigned char>(s[p]))) ++p;
    }
    bool eat(char c) {
        ws();
        if (p < s.size() && s[p] == c) {
            ++p;
            return true;
        }
        return false;
    }
    void expect(char c) {
        if (!eat(c)) fail(std::string("expected '") + c + "'");
    }
    std::string str() {
        ws();
        if (p >= s.size() || s[p] != '"') fail("expected a string");
        ++p;
        std::string out;
        while (p < s.size() && s[p] != '"') {
            char c = s[p++];
            if (c == '\\') {
                if (p >= s.size()) fail("bad escape");
                const char e = s[p++];
                switch (e) {
                    case 'n': out += '\n'; break;
                    case 't': out += '\t'; break;
                    case 'r': out += '\r'; break;
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case 'u': {
                        if (p + 4 > s.size()) fail("bad \\u escape");
                        const unsigned cp = static_cast<unsigned>(std::stoul(s.substr(p, 4), nullptr, 16));
                        p += 4;
                        if (cp < 0x80) out += static_cast<char>(cp);
                        else if (cp < 0x800) {
                            out += static_cast<char>(0xC0 | (cp >> 6));
                            out += static_cast<char>(0x80 | (cp & 0x3F));
                        } else {
                            out += static_cast<char>(0xE0 | (cp >> 12));
                            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                            out += static_cast<char>(0x80 | (cp & 0x3F));
                        }
                        break;
                    }
                    default: out += e;
                }
            } else {
                out += c;
            }
        }
        if (p >= s.size()) fail("string is not closed");
        ++p;
        return out;
    }
    // Returns (text, isString, isNull).
    std::tuple<std::string, bool, bool> scalar() {
        ws();
        if (p < s.size() && s[p] == '"') return {str(), true, false};
        const size_t start = p;
        while (p < s.size() && (std::isalnum(static_cast<unsigned char>(s[p])) || s[p] == '-' || s[p] == '+' || s[p] == '.'))
            ++p;
        const std::string t = s.substr(start, p - start);
        if (t.empty()) fail("expected a value (nested objects and arrays are not supported)");
        if (t == "null") return {"", false, true};
        if (t == "true") return {"1", false, false};
        if (t == "false") return {"0", false, false};
        return {t, false, false};
    }
};

}  // namespace

ImportData parseJsonRows(const std::string& text, const TableSchema& schema) {
    JsonReader r{text};
    std::vector<std::vector<std::pair<std::string, std::tuple<std::string, bool, bool>>>> objects;
    r.expect('[');
    if (!r.eat(']')) {
        do {
            r.expect('{');
            std::vector<std::pair<std::string, std::tuple<std::string, bool, bool>>> obj;
            if (!r.eat('}')) {
                do {
                    std::string key = r.str();
                    r.expect(':');
                    obj.emplace_back(key, r.scalar());
                } while (r.eat(','));
                r.expect('}');
            }
            objects.push_back(std::move(obj));
        } while (r.eat(','));
        r.expect(']');
    }
    r.ws();
    if (r.p != text.size()) r.fail("unexpected text after the array");

    ImportData d;
    std::vector<std::string> names;  // union of keys, in first-seen order
    std::set<std::string> seen;
    for (const auto& o : objects)
        for (const auto& kv : o) {
            std::string k = kv.first;
            for (char& c : k) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (seen.insert(k).second) names.push_back(k);
        }
    if (objects.empty()) return d;
    d.columns = mapColumns(names, schema, "The JSON data");
    for (size_t i = 0; i < objects.size(); ++i) {
        Row row(d.columns.size());
        std::map<std::string, std::tuple<std::string, bool, bool>> byKey;
        for (const auto& kv : objects[i]) {
            std::string k = kv.first;
            for (char& c : k) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            byKey[k] = kv.second;
        }
        for (size_t k = 0; k < names.size(); ++k) {
            auto it = byKey.find(names[k]);
            if (it == byKey.end() || std::get<2>(it->second)) continue;  // missing or null
            const Column& c = schema.columns[d.columns[k]];
            row[k] = convert(std::get<0>(it->second), true, c, "JSON row " + std::to_string(i + 1));
        }
        d.rows.push_back(std::move(row));
    }
    return d;
}

std::vector<std::string> insertStatements(const TableSchema& schema, const ImportData& data, size_t batch) {
    std::vector<std::string> out;
    std::string head = "INSERT INTO " + schema.name + " (";
    for (size_t i = 0; i < data.columns.size(); ++i) head += (i ? ", " : "") + schema.columns[data.columns[i]].name;
    head += ") VALUES ";
    for (size_t start = 0; start < data.rows.size(); start += batch) {
        std::string sql = head;
        for (size_t r = start; r < std::min(data.rows.size(), start + batch); ++r) {
            sql += r == start ? "(" : ", (";
            for (size_t k = 0; k < data.rows[r].size(); ++k) sql += (k ? ", " : "") + data.rows[r][k].toSqlLiteral();
            sql += ")";
        }
        out.push_back(sql);
    }
    return out;
}

}  // namespace minidb
