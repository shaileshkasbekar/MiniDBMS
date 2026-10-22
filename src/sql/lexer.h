#pragma once

#include <string>
#include <vector>

namespace minidb {

enum class TokenType { Identifier, Integer, Float, String, Symbol, End };

struct Token {
    TokenType type = TokenType::End;
    std::string text;  // identifiers are lower-cased; strings are unescaped
    size_t pos = 0;    // character offset in the source, for error messages
};

// Splits SQL text into tokens. Keywords are returned as identifiers; the
// parser decides which identifiers are keywords. Supports '--' comments.
std::vector<Token> tokenize(const std::string& sql);

}  // namespace minidb
