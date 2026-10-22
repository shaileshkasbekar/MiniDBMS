#pragma once

#include <map>
#include <string>

#include "common/value.h"

namespace minidb::web {

// Returns `s` as a quoted JSON string literal.
std::string jsonString(const std::string& s);

// Encodes a SQL value: NULL -> null, INT/DOUBLE -> number, TEXT -> string.
// Integers beyond 2^53 and non-finite doubles are sent as strings so the
// browser does not silently lose precision.
std::string jsonValue(const Value& v);

// Parses a flat JSON object whose values are all strings, e.g. {"sql":"..."}.
// Returns false and sets `error` on malformed input.
bool parseFlatJsonObject(const std::string& text, std::map<std::string, std::string>& out, std::string& error);

}  // namespace minidb::web
