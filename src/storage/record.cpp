#include "storage/record.h"

#include <cstdint>
#include <cstring>

namespace minidb {

namespace {

template <typename T>
void append(std::string& out, T v) {
    char buf[sizeof(T)];
    std::memcpy(buf, &v, sizeof(T));
    out.append(buf, sizeof(T));
}

}  // namespace

std::string serializeRow(const Row& row, const std::vector<Column>& columns) {
    if (row.size() != columns.size()) throw DbError("row has wrong number of values");
    const size_t n = columns.size();
    std::string out((n + 7) / 8, '\0');

    for (size_t i = 0; i < n; ++i) {
        const Value& v = row[i];
        if (v.isNull()) {
            out[i / 8] = static_cast<char>(out[i / 8] | (1 << (i % 8)));
            continue;
        }
        switch (columns[i].type) {
            case DataType::Int: append<int64_t>(out, v.asInt()); break;
            case DataType::Double: append<double>(out, v.asDouble()); break;
            case DataType::Text: {
                const std::string& s = v.asText();
                if (s.size() > 0xFFFF) throw DbError("TEXT value too long for column '" + columns[i].name + "'");
                append<uint16_t>(out, static_cast<uint16_t>(s.size()));
                out += s;
                break;
            }
        }
    }
    return out;
}

Row deserializeRow(const char* data, size_t length, const std::vector<Column>& columns) {
    const size_t n = columns.size();
    const size_t bitmapBytes = (n + 7) / 8;
    if (length < bitmapBytes) throw DbError("corrupt record (too short)");

    size_t pos = bitmapBytes;
    auto need = [&](size_t k) {
        if (pos + k > length) throw DbError("corrupt record (truncated)");
    };

    Row row;
    row.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        if (static_cast<unsigned char>(data[i / 8]) & (1u << (i % 8))) {
            row.emplace_back();
            continue;
        }
        switch (columns[i].type) {
            case DataType::Int: {
                need(8);
                int64_t v;
                std::memcpy(&v, data + pos, 8);
                pos += 8;
                row.push_back(Value::Int(v));
                break;
            }
            case DataType::Double: {
                need(8);
                double v;
                std::memcpy(&v, data + pos, 8);
                pos += 8;
                row.push_back(Value::Double(v));
                break;
            }
            case DataType::Text: {
                need(2);
                uint16_t len;
                std::memcpy(&len, data + pos, 2);
                pos += 2;
                need(len);
                row.push_back(Value::Text(std::string(data + pos, len)));
                pos += len;
                break;
            }
        }
    }
    return row;
}

}  // namespace minidb
