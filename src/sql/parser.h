#pragma once

#include <string>
#include <vector>

#include "sql/ast.h"
#include "sql/lexer.h"

namespace minidb {

// Recursive-descent parser for MiniDB's SQL dialect.
//
// Expression precedence (lowest to highest):
//   OR < AND < NOT < comparison / IS [NOT] NULL / BETWEEN < + - < * / < unary -
class Parser {
public:
    explicit Parser(const std::string& sql);
    std::vector<Statement> parseAll();

private:
    const Token& peek(size_t ahead = 0) const;
    const Token& advance();
    bool atEnd() const { return peek().type == TokenType::End; }
    bool isKeyword(const char* kw, size_t ahead = 0) const;
    bool matchKeyword(const char* kw);
    void expectKeyword(const char* kw);
    bool isSymbol(const char* s) const;
    bool matchSymbol(const char* s);
    void expectSymbol(const char* s);
    std::string expectIdentifier(const char* what);
    int64_t expectInteger(const char* what);
    [[noreturn]] void error(const std::string& expected) const;

    Statement parseStatement();
    Statement parseCreate();
    Statement parseDrop();
    Statement parseInsert();
    Statement parseSelect(bool explain);
    void parseTableRef(std::string& table, std::string& alias);  // name [[AS] alias]
    std::string parseOptionalAlias();                            // [[AS] alias]
    void parseColumnRef(std::string& table, std::string& column, const char* what);  // [qualifier.]column
    bool parseJoinKeyword(JoinType& type);                       // consumes "... JOIN"
    Statement parseUpdate();
    Statement parseDelete();
    Statement parseShow();
    Statement parseDescribe();
    DataType parseType();

    ExprPtr parseExpr();
    ExprPtr parseOr();
    ExprPtr parseAnd();
    ExprPtr parseNot();
    ExprPtr parseComparison();
    ExprPtr parseAdditive();
    ExprPtr parseMultiplicative();
    ExprPtr parseUnary();
    ExprPtr parsePrimary();

    std::vector<Token> tokens_;
    size_t pos_ = 0;
};

// Convenience wrapper: parses one or more ';'-separated statements.
std::vector<Statement> parseSql(const std::string& sql);

}  // namespace minidb
