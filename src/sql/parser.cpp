#include "sql/parser.h"

#include <algorithm>
#include <cstring>
#include <set>

namespace minidb {

namespace {

// Words that cannot be used as table/column names.
const std::set<std::string> kReserved = {
    "select", "from",  "where", "insert", "into",   "values", "update", "set",     "delete",
    "create", "drop",  "table", "index",  "on",     "primary", "key",   "not",     "null",
    "and",    "or",    "is",    "between", "order", "by",     "asc",    "desc",    "limit",
    "unique", "show",  "describe", "explain", "if", "exists",
    // JOIN syntax (reserved so "FROM a LEFT JOIN b" never reads LEFT as an alias)
    "join",   "inner", "left",  "right",  "full",   "outer",  "cross",  "as",      "natural", "using"};

bool isAggregateName(const std::string& s) {
    return s == "count" || s == "sum" || s == "avg" || s == "min" || s == "max";
}

AggFunc aggregateFromName(const std::string& s) {
    if (s == "count") return AggFunc::Count;
    if (s == "sum") return AggFunc::Sum;
    if (s == "avg") return AggFunc::Avg;
    if (s == "min") return AggFunc::Min;
    return AggFunc::Max;
}

}  // namespace

Parser::Parser(const std::string& sql) : tokens_(tokenize(sql)) {}

std::vector<Statement> parseSql(const std::string& sql) { return Parser(sql).parseAll(); }

// ------------------------------------------------------------ token helpers

const Token& Parser::peek(size_t ahead) const {
    size_t idx = std::min(pos_ + ahead, tokens_.size() - 1);
    return tokens_[idx];
}

const Token& Parser::advance() {
    const Token& t = tokens_[pos_];
    if (pos_ + 1 < tokens_.size()) ++pos_;
    return t;
}

bool Parser::isKeyword(const char* kw, size_t ahead) const {
    const Token& t = peek(ahead);
    return t.type == TokenType::Identifier && t.text == kw;
}

bool Parser::matchKeyword(const char* kw) {
    if (!isKeyword(kw)) return false;
    advance();
    return true;
}

void Parser::expectKeyword(const char* kw) {
    if (!matchKeyword(kw)) {
        std::string upper(kw);
        std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c) { return std::toupper(c); });
        error(upper);
    }
}

bool Parser::isSymbol(const char* s) const { return peek().type == TokenType::Symbol && peek().text == s; }

bool Parser::matchSymbol(const char* s) {
    if (!isSymbol(s)) return false;
    advance();
    return true;
}

void Parser::expectSymbol(const char* s) {
    if (!matchSymbol(s)) error(std::string("'") + s + "'");
}

std::string Parser::expectIdentifier(const char* what) {
    const Token& t = peek();
    if (t.type != TokenType::Identifier || kReserved.count(t.text)) error(what);
    return advance().text;
}

int64_t Parser::expectInteger(const char* what) {
    if (peek().type != TokenType::Integer) error(what);
    const Token& t = advance();
    try {
        return std::stoll(t.text);
    } catch (const std::exception&) {
        throw DbError("Integer literal out of range: " + t.text);
    }
}

void Parser::error(const std::string& expected) const {
    const Token& t = peek();
    std::string near = t.type == TokenType::End ? "end of input" : "'" + t.text + "'";
    throw DbError("Syntax error at position " + std::to_string(t.pos) + " near " + near + ": expected " + expected);
}

// ----------------------------------------------------------------- statements

std::vector<Statement> Parser::parseAll() {
    std::vector<Statement> out;
    for (;;) {
        while (matchSymbol(";")) {
        }
        if (atEnd()) break;
        out.push_back(parseStatement());
        if (!atEnd() && !matchSymbol(";")) error("';' or end of statement");
    }
    return out;
}

Statement Parser::parseStatement() {
    if (matchKeyword("explain")) {
        if (!isKeyword("select")) error("SELECT after EXPLAIN");
        advance();
        return parseSelect(true);
    }
    if (matchKeyword("select")) return parseSelect(false);
    if (matchKeyword("insert")) return parseInsert();
    if (matchKeyword("update")) return parseUpdate();
    if (matchKeyword("delete")) return parseDelete();
    if (matchKeyword("create")) return parseCreate();
    if (matchKeyword("drop")) return parseDrop();
    if (matchKeyword("show")) return parseShow();
    if (matchKeyword("describe") || matchKeyword("desc")) return parseDescribe();
    if (matchKeyword("use")) {
        UseDatabaseStmt s;
        s.name = expectIdentifier("database name");
        return s;
    }
    error("a statement (SELECT, INSERT, UPDATE, DELETE, CREATE, DROP, USE, SHOW, DESCRIBE, EXPLAIN)");
}

DataType Parser::parseType() {
    const Token& t = peek();
    if (t.type != TokenType::Identifier) error("data type (INT, DOUBLE, TEXT)");
    std::string name = advance().text;
    DataType type;
    if (name == "int" || name == "integer" || name == "bigint" || name == "smallint")
        type = DataType::Int;
    else if (name == "double" || name == "float" || name == "real" || name == "decimal" || name == "numeric")
        type = DataType::Double;
    else if (name == "text" || name == "varchar" || name == "char" || name == "string")
        type = DataType::Text;
    else
        throw DbError("Unknown data type '" + name + "' (supported: INT, DOUBLE, TEXT/VARCHAR)");
    // Optional size such as VARCHAR(50) or DECIMAL(10,2): accepted and ignored.
    if (matchSymbol("(")) {
        expectInteger("type size");
        if (matchSymbol(",")) expectInteger("type scale");
        expectSymbol(")");
    }
    return type;
}

Statement Parser::parseCreate() {
    if (matchKeyword("database")) {
        CreateDatabaseStmt s;
        if (matchKeyword("if")) {
            expectKeyword("not");
            expectKeyword("exists");
            s.ifNotExists = true;
        }
        s.name = expectIdentifier("database name");
        return s;
    }
    if (matchKeyword("table")) {
        CreateTableStmt s;
        if (matchKeyword("if")) {
            expectKeyword("not");
            expectKeyword("exists");
            s.ifNotExists = true;
        }
        s.table = expectIdentifier("table name");
        expectSymbol("(");
        std::vector<std::string> tablePk;
        do {
            if (matchKeyword("primary")) {  // table-level PRIMARY KEY (col)
                expectKeyword("key");
                expectSymbol("(");
                tablePk.push_back(expectIdentifier("column name"));
                expectSymbol(")");
                continue;
            }
            Column c;
            c.name = expectIdentifier("column name");
            c.type = parseType();
            for (;;) {
                if (matchKeyword("primary")) {
                    expectKeyword("key");
                    c.primaryKey = true;
                } else if (matchKeyword("not")) {
                    expectKeyword("null");
                    c.notNull = true;
                } else if (matchKeyword("unique")) {
                    c.unique = true;
                } else if (!matchKeyword("null")) {
                    break;
                }
            }
            s.columns.push_back(std::move(c));
        } while (matchSymbol(","));
        expectSymbol(")");
        for (const std::string& pk : tablePk) {
            auto it = std::find_if(s.columns.begin(), s.columns.end(), [&](const Column& c) { return c.name == pk; });
            if (it == s.columns.end()) throw DbError("PRIMARY KEY refers to unknown column '" + pk + "'");
            it->primaryKey = true;
        }
        return s;
    }

    bool unique = matchKeyword("unique");
    if (matchKeyword("index")) {
        CreateIndexStmt s;
        s.unique = unique;
        s.name = expectIdentifier("index name");
        expectKeyword("on");
        s.table = expectIdentifier("table name");
        expectSymbol("(");
        s.column = expectIdentifier("column name");
        expectSymbol(")");
        return s;
    }
    error(unique ? "INDEX" : "TABLE, INDEX or DATABASE");
}

Statement Parser::parseDrop() {
    if (matchKeyword("database")) {
        DropDatabaseStmt s;
        if (matchKeyword("if")) {
            expectKeyword("exists");
            s.ifExists = true;
        }
        s.name = expectIdentifier("database name");
        return s;
    }
    if (matchKeyword("table")) {
        DropTableStmt s;
        if (matchKeyword("if")) {
            expectKeyword("exists");
            s.ifExists = true;
        }
        s.table = expectIdentifier("table name");
        return s;
    }
    if (matchKeyword("index")) {
        DropIndexStmt s;
        s.name = expectIdentifier("index name");
        return s;
    }
    error("TABLE, INDEX or DATABASE");
}

Statement Parser::parseInsert() {
    expectKeyword("into");
    InsertStmt s;
    s.table = expectIdentifier("table name");
    if (matchSymbol("(")) {
        do {
            s.columns.push_back(expectIdentifier("column name"));
        } while (matchSymbol(","));
        expectSymbol(")");
    }
    expectKeyword("values");
    do {
        expectSymbol("(");
        std::vector<ExprPtr> row;
        do {
            row.push_back(parseExpr());
        } while (matchSymbol(","));
        expectSymbol(")");
        s.rows.push_back(std::move(row));
    } while (matchSymbol(","));
    return s;
}

// "[qualifier.]column". The qualifier is a table name or alias.
void Parser::parseColumnRef(std::string& table, std::string& column, const char* what) {
    column = expectIdentifier(what);
    if (matchSymbol(".")) {
        table = column;
        column = expectIdentifier("column name after '.'");
    }
}

std::string Parser::parseOptionalAlias() {
    if (matchKeyword("as")) return expectIdentifier("alias after AS");
    if (peek().type == TokenType::Identifier && !kReserved.count(peek().text)) return advance().text;
    return "";
}

void Parser::parseTableRef(std::string& table, std::string& alias) {
    table = expectIdentifier("table name");
    alias = parseOptionalAlias();
}

// Recognises: [INNER] JOIN | LEFT [OUTER] JOIN | RIGHT [OUTER] JOIN |
// FULL [OUTER] JOIN | CROSS JOIN. Returns false if no join follows.
bool Parser::parseJoinKeyword(JoinType& type) {
    if (isKeyword("natural")) throw DbError("NATURAL JOIN is not supported; use JOIN ... ON with an explicit condition");
    if (matchKeyword("join")) {
        type = JoinType::Inner;
        return true;
    }
    if (matchKeyword("inner")) type = JoinType::Inner;
    else if (matchKeyword("left")) type = JoinType::Left;
    else if (matchKeyword("right")) type = JoinType::Right;
    else if (matchKeyword("full")) type = JoinType::Full;
    else if (matchKeyword("cross")) type = JoinType::Cross;
    else return false;
    if (type == JoinType::Left || type == JoinType::Right || type == JoinType::Full) matchKeyword("outer");
    expectKeyword("join");
    return true;
}

Statement Parser::parseSelect(bool explain) {
    SelectStmt s;
    s.explain = explain;
    do {
        SelectItem item;
        if (matchSymbol("*")) {
            item.star = true;
        } else if (peek().type == TokenType::Identifier && isAggregateName(peek().text) &&
                   peek(1).type == TokenType::Symbol && peek(1).text == "(") {
            item.agg = aggregateFromName(advance().text);
            advance();  // '('
            if (matchSymbol("*")) {
                if (item.agg != AggFunc::Count) throw DbError("Only COUNT accepts '*' as its argument");
                item.star = true;
            } else {
                parseColumnRef(item.table, item.column, "column name");
            }
            expectSymbol(")");
        } else if (peek().type == TokenType::Identifier && peek(1).type == TokenType::Symbol && peek(1).text == "." &&
                   peek(2).type == TokenType::Symbol && peek(2).text == "*") {
            item.table = expectIdentifier("table name or alias");  // t.*
            advance();                                             // '.'
            advance();                                             // '*'
            item.star = true;
        } else {
            parseColumnRef(item.table, item.column, "column name or '*'");
        }
        if (!(item.star && item.agg == AggFunc::None)) item.alias = parseOptionalAlias();  // no alias for * / t.*
        s.items.push_back(std::move(item));
    } while (matchSymbol(","));

    expectKeyword("from");
    parseTableRef(s.table, s.alias);
    for (;;) {
        JoinClause j;
        if (matchSymbol(",")) {
            j.type = JoinType::Cross;  // FROM a, b  ==  FROM a CROSS JOIN b
        } else if (!parseJoinKeyword(j.type)) {
            break;
        }
        parseTableRef(j.table, j.alias);
        if (isKeyword("using")) throw DbError("JOIN ... USING (...) is not supported; use ON a.col = b.col");
        if (j.type == JoinType::Cross) {
            if (isKeyword("on")) throw DbError("CROSS JOIN does not take an ON condition (use INNER JOIN ... ON instead)");
        } else {
            if (!matchKeyword("on"))
                error(std::string("ON <condition> after ") + joinTypeName(j.type) + " " + j.table);
            j.on = parseExpr();
        }
        s.joins.push_back(std::move(j));
    }
    if (matchKeyword("where")) s.where = parseExpr();
    if (matchKeyword("order")) {
        expectKeyword("by");
        do {
            OrderItem o;
            parseColumnRef(o.table, o.column, "column name");
            if (matchKeyword("desc"))
                o.desc = true;
            else
                matchKeyword("asc");
            s.orderBy.push_back(std::move(o));
        } while (matchSymbol(","));
    }
    if (matchKeyword("limit")) s.limit = expectInteger("non-negative integer after LIMIT");
    return s;
}

Statement Parser::parseUpdate() {
    UpdateStmt s;
    s.table = expectIdentifier("table name");
    expectKeyword("set");
    do {
        Assignment a;
        a.column = expectIdentifier("column name");
        expectSymbol("=");
        a.value = parseExpr();
        s.assignments.push_back(std::move(a));
    } while (matchSymbol(","));
    if (matchKeyword("where")) s.where = parseExpr();
    return s;
}

Statement Parser::parseDelete() {
    expectKeyword("from");
    DeleteStmt s;
    s.table = expectIdentifier("table name");
    if (matchKeyword("where")) s.where = parseExpr();
    return s;
}

Statement Parser::parseShow() {
    if (peek().type == TokenType::Identifier && peek().text == "tables") {
        advance();
        return ShowTablesStmt{};
    }
    if (peek().type == TokenType::Identifier && peek().text == "databases") {
        advance();
        return ShowDatabasesStmt{};
    }
    if (peek().type == TokenType::Identifier && (peek().text == "indexes" || peek().text == "index")) {
        advance();
        return ShowIndexesStmt{};
    }
    error("TABLES, INDEXES or DATABASES");
}

Statement Parser::parseDescribe() {
    DescribeStmt s;
    s.table = expectIdentifier("table name");
    return s;
}

// ---------------------------------------------------------------- expressions

ExprPtr Parser::parseExpr() { return parseOr(); }

ExprPtr Parser::parseOr() {
    ExprPtr left = parseAnd();
    while (matchKeyword("or")) left = Expr::makeBinary(BinOp::Or, std::move(left), parseAnd());
    return left;
}

ExprPtr Parser::parseAnd() {
    ExprPtr left = parseNot();
    while (matchKeyword("and")) left = Expr::makeBinary(BinOp::And, std::move(left), parseNot());
    return left;
}

ExprPtr Parser::parseNot() {
    if (matchKeyword("not")) return Expr::makeUnary(UnOp::Not, parseNot());
    return parseComparison();
}

ExprPtr Parser::parseComparison() {
    ExprPtr left = parseAdditive();

    if (matchKeyword("is")) {
        bool negated = matchKeyword("not");
        expectKeyword("null");
        return Expr::makeIsNull(std::move(left), negated);
    }
    if (matchKeyword("between")) {
        // x BETWEEN a AND b  ==>  (x >= a) AND (x <= b)
        ExprPtr low = parseAdditive();
        expectKeyword("and");
        ExprPtr high = parseAdditive();
        if (left->kind != ExprKind::Column && left->kind != ExprKind::Literal)
            throw DbError("BETWEEN is only supported on a column or literal");
        ExprPtr copy = left->clone();
        return Expr::makeBinary(BinOp::And, Expr::makeBinary(BinOp::Ge, std::move(left), std::move(low)),
                                Expr::makeBinary(BinOp::Le, std::move(copy), std::move(high)));
    }

    static const std::pair<const char*, BinOp> ops[] = {{"=", BinOp::Eq},  {"!=", BinOp::Ne}, {"<>", BinOp::Ne},
                                                        {"<=", BinOp::Le}, {">=", BinOp::Ge}, {"<", BinOp::Lt},
                                                        {">", BinOp::Gt}};
    for (const auto& [sym, op] : ops) {
        if (matchSymbol(sym)) return Expr::makeBinary(op, std::move(left), parseAdditive());
    }
    return left;
}

ExprPtr Parser::parseAdditive() {
    ExprPtr left = parseMultiplicative();
    for (;;) {
        if (matchSymbol("+"))
            left = Expr::makeBinary(BinOp::Add, std::move(left), parseMultiplicative());
        else if (matchSymbol("-"))
            left = Expr::makeBinary(BinOp::Sub, std::move(left), parseMultiplicative());
        else
            return left;
    }
}

ExprPtr Parser::parseMultiplicative() {
    ExprPtr left = parseUnary();
    for (;;) {
        if (matchSymbol("*"))
            left = Expr::makeBinary(BinOp::Mul, std::move(left), parseUnary());
        else if (matchSymbol("/"))
            left = Expr::makeBinary(BinOp::Div, std::move(left), parseUnary());
        else
            return left;
    }
}

ExprPtr Parser::parseUnary() {
    if (matchSymbol("-")) {
        ExprPtr operand = parseUnary();
        // Fold "-<number>" into a negative literal so the planner can use it.
        if (operand->kind == ExprKind::Literal && operand->literal.isInt())
            return Expr::makeLiteral(Value::Int(-operand->literal.asInt()));
        if (operand->kind == ExprKind::Literal && operand->literal.isDouble())
            return Expr::makeLiteral(Value::Double(-operand->literal.asDouble()));
        return Expr::makeUnary(UnOp::Neg, std::move(operand));
    }
    if (matchSymbol("+")) return parseUnary();
    return parsePrimary();
}

ExprPtr Parser::parsePrimary() {
    const Token& t = peek();
    switch (t.type) {
        case TokenType::Integer: {
            std::string text = advance().text;
            try {
                return Expr::makeLiteral(Value::Int(std::stoll(text)));
            } catch (const std::exception&) {
                throw DbError("Integer literal out of range: " + text);
            }
        }
        case TokenType::Float: return Expr::makeLiteral(Value::Double(std::stod(advance().text)));
        case TokenType::String: return Expr::makeLiteral(Value::Text(advance().text));
        case TokenType::Identifier:
            if (t.text == "null") {
                advance();
                return Expr::makeLiteral(Value::Null());
            }
            {
                std::string table, column;
                parseColumnRef(table, column, "expression");
                return Expr::makeColumn(std::move(column), std::move(table));
            }
        case TokenType::Symbol:
            if (matchSymbol("(")) {
                ExprPtr inner = parseExpr();
                expectSymbol(")");
                return inner;
            }
            break;
        case TokenType::End: break;
    }
    error("expression");
}

}  // namespace minidb
