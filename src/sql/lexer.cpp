#include "sql/lexer.h"

#include <cctype>

#include "common/value.h"

namespace minidb {

namespace {

bool isIdentStart(char c) { return std::isalpha(static_cast<unsigned char>(c)) || c == '_'; }
bool isIdentChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }
bool isDigit(char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; }

}  // namespace

std::vector<Token> tokenize(const std::string& sql) {
    std::vector<Token> tokens;
    size_t i = 0;
    const size_t n = sql.size();
    if (sql.compare(0, 3, "\xEF\xBB\xBF") == 0) i = 3;  // skip a UTF-8 byte-order mark

    while (i < n) {
        const char c = sql[i];
        if (std::isspace(static_cast<unsigned char>(c))) {
            ++i;
            continue;
        }
        if (c == '-' && i + 1 < n && sql[i + 1] == '-') {  // comment to end of line
            while (i < n && sql[i] != '\n') ++i;
            continue;
        }

        Token tok;
        tok.pos = i;

        if (isIdentStart(c)) {
            size_t start = i;
            while (i < n && isIdentChar(sql[i])) ++i;
            tok.type = TokenType::Identifier;
            for (size_t k = start; k < i; ++k)
                tok.text += static_cast<char>(std::tolower(static_cast<unsigned char>(sql[k])));
        } else if (isDigit(c) || (c == '.' && i + 1 < n && isDigit(sql[i + 1]))) {
            size_t start = i;
            bool isFloat = false;
            while (i < n && isDigit(sql[i])) ++i;
            if (i < n && sql[i] == '.') {
                isFloat = true;
                ++i;
                while (i < n && isDigit(sql[i])) ++i;
            }
            if (i < n && (sql[i] == 'e' || sql[i] == 'E')) {
                size_t save = i++;
                if (i < n && (sql[i] == '+' || sql[i] == '-')) ++i;
                if (i < n && isDigit(sql[i])) {
                    isFloat = true;
                    while (i < n && isDigit(sql[i])) ++i;
                } else {
                    i = save;  // not an exponent after all
                }
            }
            if (i < n && isIdentStart(sql[i]))
                throw DbError("Invalid number near position " + std::to_string(start));
            tok.type = isFloat ? TokenType::Float : TokenType::Integer;
            tok.text = sql.substr(start, i - start);
        } else if (c == '\'') {
            ++i;
            bool closed = false;
            while (i < n) {
                if (sql[i] == '\'') {
                    if (i + 1 < n && sql[i + 1] == '\'') {  // '' is an escaped quote
                        tok.text += '\'';
                        i += 2;
                        continue;
                    }
                    ++i;
                    closed = true;
                    break;
                }
                tok.text += sql[i++];
            }
            if (!closed) throw DbError("Unterminated string literal starting at position " + std::to_string(tok.pos));
            tok.type = TokenType::String;
        } else {
            if (c == '$' && i + 1 < n && isDigit(sql[i + 1])) {  // $1, $2 ...: prepared-statement parameter
                size_t start = i++;
                while (i < n && isDigit(sql[i])) ++i;
                tok.type = TokenType::Symbol;
                tok.text = sql.substr(start, i - start);
                tokens.push_back(std::move(tok));
                continue;
            }
            static const char* const twoCharSymbols[] = {"<=", ">=", "!=", "<>", "||"};
            tok.type = TokenType::Symbol;
            for (const char* s : twoCharSymbols) {
                if (i + 1 < n && sql[i] == s[0] && sql[i + 1] == s[1]) {
                    tok.text = s;
                    break;
                }
            }
            if (tok.text.empty()) {
                if (std::string("(),;*=<>+-/.%?").find(c) == std::string::npos)
                    throw DbError(std::string("Unexpected character '") + c + "' at position " + std::to_string(i));
                tok.text = std::string(1, c);
            }
            i += tok.text.size();
        }
        tokens.push_back(std::move(tok));
    }

    Token end;
    end.type = TokenType::End;
    end.pos = n;
    tokens.push_back(end);
    return tokens;
}

}  // namespace minidb
