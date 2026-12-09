#pragma once

#include <string>
#include <vector>

#include "sql/ast.h"
#include "sql/lexer.h"

namespace minidb {

// Recursive-descent parser for MiniDB's SQL dialect.
//
// Expression precedence (lowest to highest):
//   OR < AND < NOT < comparison / IS [NOT] NULL / [NOT] BETWEEN / [NOT] IN / [NOT] LIKE
//      < + - || < * / % < unary - < primary
class Parser {
public:
    // `params` (optional) supplies values for ? / $n placeholders; without it
    // placeholders stay Param nodes (PREPARE checks them).
    explicit Parser(const std::string& sql, const std::vector<Value>* params = nullptr);
    std::vector<Statement> parseAll();
    int paramCount() const { return paramCount_; }

private:
    const Token& peek(size_t ahead = 0) const;
    const Token& advance();
    bool atEnd() const { return peek().type == TokenType::End; }
    bool isKeyword(const char* kw, size_t ahead = 0) const;
    bool matchKeyword(const char* kw);
    void expectKeyword(const char* kw);
    bool isSymbol(const char* s, size_t ahead = 0) const;
    bool matchSymbol(const char* s);
    void expectSymbol(const char* s);
    std::string expectIdentifier(const char* what);
    int64_t expectInteger(const char* what);
    [[noreturn]] void error(const std::string& expected) const;
    std::string sourceFrom(size_t startPos) const;  // SQL text from startPos to the current token

    Statement parseStatement();
    Statement parseCreate();
    Statement parseDrop();
    Statement parseAlter();
    Statement parseInsert();
    Statement parseShow();
    Statement parseDescribe();
    Statement parsePrepare();
    Statement parseExecute();
    Column parseColumnDef(std::vector<ForeignKeyDef>& fks);
    ForeignKeyDef parseReferences(const std::string& column);
    DataType parseType();

    SelectStmt parseSelectStatement();              // [WITH ...] SELECT ... [UNION ...] [ORDER BY] [LIMIT]
    void parseSelectCore(SelectStmt& s);            // SELECT [DISTINCT] items [FROM ...] [WHERE] [GROUP BY] [HAVING]
    std::shared_ptr<SelectStmt> parseSubqueryBody();  // after '(' : SELECT ... ')'
    bool atSubqueryStart() const;                   // '(' SELECT or '(' WITH
    void parseFromItem(std::string& table, std::string& alias, std::shared_ptr<SelectStmt>& subquery);
    std::string parseOptionalAlias();               // [[AS] alias]
    void parseColumnRef(std::string& table, std::string& column, const char* what);  // [qualifier.]column
    bool parseJoinKeyword(JoinType& type);          // consumes "... JOIN"
    std::vector<OrderItem> parseOrderBy();
    Statement parseUpdate();
    Statement parseDelete();

    ExprPtr parseExpr();
    ExprPtr parseOr();
    ExprPtr parseAnd();
    ExprPtr parseNot();
    ExprPtr parseComparison();
    ExprPtr parseAdditive();
    ExprPtr parseMultiplicative();
    ExprPtr parseUnary();
    ExprPtr parsePrimary();
    ExprPtr parseFunctionCall(const std::string& name);
    ExprPtr parseCase();
    void parseOver(Expr& e);

    std::string sql_;
    std::vector<Token> tokens_;
    size_t pos_ = 0;
    const std::vector<Value>* params_ = nullptr;
    int paramCount_ = 0;  // highest placeholder number seen
    int nextQuestionMark_ = 0;
};

// Convenience wrapper: parses one or more ';'-separated statements.
std::vector<Statement> parseSql(const std::string& sql);

bool isKnownScalarFunction(const std::string& lowerName);

}  // namespace minidb
