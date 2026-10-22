#pragma once

#include <cstdint>
#include <ostream>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace minidb {

// Every user-visible engine error (bad SQL, constraint violation, I/O failure)
// is reported with this exception type.
class DbError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

enum class DataType : uint8_t { Int = 1, Double = 2, Text = 3 };

const char* dataTypeName(DataType t);

// A single SQL value: NULL, 64-bit integer, double, or text.
class Value {
public:
    Value() = default;  // NULL

    static Value Null() { return Value(); }
    static Value Int(int64_t v) { Value x; x.data_ = v; return x; }
    static Value Double(double v) { Value x; x.data_ = v; return x; }
    static Value Text(std::string v) { Value x; x.data_ = std::move(v); return x; }

    bool isNull() const { return std::holds_alternative<std::monostate>(data_); }
    bool isInt() const { return std::holds_alternative<int64_t>(data_); }
    bool isDouble() const { return std::holds_alternative<double>(data_); }
    bool isText() const { return std::holds_alternative<std::string>(data_); }
    bool isNumeric() const { return isInt() || isDouble(); }

    int64_t asInt() const;
    double asDouble() const;  // accepts INT or DOUBLE
    const std::string& asText() const;

    const char* typeName() const;      // "NULL", "INT", "DOUBLE", "TEXT"
    std::string toString() const;      // display form
    std::string toSqlLiteral() const;  // quoted when TEXT

    // Three-way comparison of two non-NULL, type-compatible values.
    // INT and DOUBLE compare numerically. Throws DbError otherwise.
    int compare(const Value& other) const;

    // Equality used by tests and sorting helpers (NULL == NULL here).
    bool operator==(const Value& other) const;
    bool operator!=(const Value& other) const { return !(*this == other); }

private:
    std::variant<std::monostate, int64_t, double, std::string> data_;
};

std::ostream& operator<<(std::ostream& os, const Value& v);

using Row = std::vector<Value>;

}  // namespace minidb
