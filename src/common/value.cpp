#include "common/value.h"

#include <cstdio>

namespace minidb {

const char* dataTypeName(DataType t) {
    switch (t) {
        case DataType::Int: return "INT";
        case DataType::Double: return "DOUBLE";
        case DataType::Text: return "TEXT";
    }
    return "UNKNOWN";
}

int64_t Value::asInt() const {
    if (const auto* p = std::get_if<int64_t>(&data_)) return *p;
    throw DbError(std::string("expected INT value, got ") + typeName());
}

double Value::asDouble() const {
    if (const auto* p = std::get_if<double>(&data_)) return *p;
    if (const auto* p = std::get_if<int64_t>(&data_)) return static_cast<double>(*p);
    throw DbError(std::string("expected numeric value, got ") + typeName());
}

const std::string& Value::asText() const {
    if (const auto* p = std::get_if<std::string>(&data_)) return *p;
    throw DbError(std::string("expected TEXT value, got ") + typeName());
}

const char* Value::typeName() const {
    if (isNull()) return "NULL";
    if (isInt()) return "INT";
    if (isDouble()) return "DOUBLE";
    return "TEXT";
}

std::string Value::toString() const {
    if (isNull()) return "NULL";
    if (isInt()) return std::to_string(std::get<int64_t>(data_));
    if (isDouble()) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.15g", std::get<double>(data_));
        std::string s(buf);
        // Show 3.0 rather than 3 so doubles stay recognisable.
        if (s.find_first_of(".eEn") == std::string::npos) s += ".0";
        return s;
    }
    return std::get<std::string>(data_);
}

std::string Value::toSqlLiteral() const {
    if (!isText()) return toString();
    std::string out = "'";
    for (char c : std::get<std::string>(data_)) {
        if (c == '\'') out += '\'';
        out += c;
    }
    out += '\'';
    return out;
}

int Value::compare(const Value& other) const {
    if (isNull() || other.isNull()) throw DbError("cannot compare NULL values");
    if (isInt() && other.isInt()) {
        int64_t a = std::get<int64_t>(data_), b = std::get<int64_t>(other.data_);
        return a < b ? -1 : (a > b ? 1 : 0);
    }
    if (isNumeric() && other.isNumeric()) {
        double a = asDouble(), b = other.asDouble();
        return a < b ? -1 : (a > b ? 1 : 0);
    }
    if (isText() && other.isText()) {
        int c = std::get<std::string>(data_).compare(std::get<std::string>(other.data_));
        return c < 0 ? -1 : (c > 0 ? 1 : 0);
    }
    throw DbError(std::string("cannot compare ") + typeName() + " with " + other.typeName());
}

bool Value::operator==(const Value& other) const {
    if (isNull() || other.isNull()) return isNull() && other.isNull();
    if (isText() != other.isText()) return false;
    return compare(other) == 0;
}

std::ostream& operator<<(std::ostream& os, const Value& v) { return os << v.toSqlLiteral(); }

}  // namespace minidb
