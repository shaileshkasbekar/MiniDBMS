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
    "join",   "inner", "left",  "right",  "full",   "outer",  "cross",  "as",      "natural", "using",
    // queries, expressions and constraints
    "group",  "having", "distinct", "union", "all", "intersect", "except", "with", "case", "when",
    "then",   "else",  "end",   "in",     "like",   "over",   "partition", "offset", "references",
    "foreign", "default", "constraint"};

const std::set<std::string> kScalarFunctions = {
    "upper", "lower", "length", "abs",    "round",  "coalesce", "ifnull", "nullif", "substr", "substring",
    "concat", "trim", "ltrim",  "rtrim",  "replace", "floor",   "ceil",   "ceiling", "sqrt",  "power",
    "mod",   "typeof", "instr", "sign",   "greatest", "least"};

AggFunc aggregateFromName(const std::string& s) {
    if (s == "count") return AggFunc::Count;
    if (s == "sum") return AggFunc::Sum;
    if (s == "avg") return AggFunc::Avg;
    if (s == "min") return AggFunc::Min;
    return AggFunc::Max;
}

// Fills the descriptive fields older code reads from a select item.
void describeItem(SelectItem& item) {
    const Expr& e = *item.expr;
    if (e.kind == ExprKind::Column) {
        item.table = e.table;
        item.column = e.column;
    } else if (e.kind == ExprKind::Aggregate && !e.distinct) {
        item.agg = aggregateFromName(e.func);
        if (e.star) {
            item.star = true;
        } else if (e.args.size() == 1 && e.args[0]->kind == ExprKind::Column) {
            item.table = e.args[0]->table;
            item.column = e.args[0]->column;
        }
    }
}

}  // namespace

bool isKnownScalarFunction(const std::string& n) { return kScalarFunctions.count(n) != 0; }

Parser::Parser(const std::string& sql, const std::vector<Value>* params)
    : sql_(sql), tokens_(tokenize(sql)), params_(params) {}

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

bool Parser::isSymbol(const char* s, size_t ahead) const {
    return peek(ahead).type == TokenType::Symbol && peek(ahead).text == s;
}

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

std::string Parser::sourceFrom(size_t startPos) const {
    std::string s = sql_.substr(startPos, peek().pos - startPos);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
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
        const bool analyze = matchKeyword("analyze");
        if (!isKeyword("select") && !isKeyword("with")) error("SELECT after EXPLAIN");
        SelectStmt s = parseSelectStatement();
        s.explain = true;
        s.analyze = analyze;
        return s;
    }
    if (isKeyword("select") || isKeyword("with")) return parseSelectStatement();
    if (matchKeyword("insert")) return parseInsert();
    if (matchKeyword("update")) return parseUpdate();
    if (matchKeyword("delete")) return parseDelete();
    if (matchKeyword("create")) return parseCreate();
    if (matchKeyword("drop")) return parseDrop();
    if (matchKeyword("alter")) return parseAlter();
    if (matchKeyword("show")) return parseShow();
    if (matchKeyword("describe") || matchKeyword("desc")) return parseDescribe();
    if (matchKeyword("begin")) {
        if (!matchKeyword("transaction")) matchKeyword("work");
        return BeginStmt{};
    }
    if (matchKeyword("start")) {
        expectKeyword("transaction");
        return BeginStmt{};
    }
    if (matchKeyword("commit") || matchKeyword("end")) {
        if (!matchKeyword("transaction")) matchKeyword("work");
        return CommitStmt{};
    }
    if (matchKeyword("rollback") || matchKeyword("abort")) {
        if (!matchKeyword("transaction")) matchKeyword("work");
        return RollbackStmt{};
    }
    if (matchKeyword("checkpoint")) return CheckpointStmt{};
    if (matchKeyword("analyze")) {
        AnalyzeStmt s;
        if (peek().type == TokenType::Identifier && !kReserved.count(peek().text)) s.table = advance().text;
        return s;
    }
    if (matchKeyword("prepare")) return parsePrepare();
    if (matchKeyword("execute")) return parseExecute();
    if (matchKeyword("deallocate")) {
        matchKeyword("prepare");
        DeallocateStmt s;
        s.name = expectIdentifier("prepared statement name");
        return s;
    }
    if (matchKeyword("use")) {
        UseDatabaseStmt s;
        s.name = expectIdentifier("database name");
        return s;
    }
    error("a statement (SELECT, INSERT, UPDATE, DELETE, CREATE, DROP, ALTER, USE, SHOW, DESCRIBE, EXPLAIN, BEGIN, "
          "COMMIT, ROLLBACK)");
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

ForeignKeyDef Parser::parseReferences(const std::string& column) {
    ForeignKeyDef fk;
    fk.column = column;
    fk.refTable = expectIdentifier("referenced table name");
    if (matchSymbol("(")) {
        fk.refColumn = expectIdentifier("referenced column name");
        if (isSymbol(",")) throw DbError("Composite foreign keys are not supported (use one column)");
        expectSymbol(")");
    }
    while (matchKeyword("on")) {
        if (matchKeyword("delete")) {
            if (matchKeyword("cascade")) {
                fk.onDelete = FkAction::Cascade;
            } else if (matchKeyword("set")) {
                expectKeyword("null");
                fk.onDelete = FkAction::SetNull;
            } else if (matchKeyword("restrict")) {
                fk.onDelete = FkAction::Restrict;
            } else if (matchKeyword("no")) {
                expectKeyword("action");
                fk.onDelete = FkAction::Restrict;
            } else {
                error("CASCADE, SET NULL, RESTRICT or NO ACTION");
            }
        } else if (matchKeyword("update")) {
            if (matchKeyword("restrict")) continue;
            if (matchKeyword("no")) {
                expectKeyword("action");
                continue;
            }
            throw DbError("Only ON UPDATE RESTRICT / NO ACTION is supported");
        } else {
            error("DELETE or UPDATE after ON");
        }
    }
    return fk;
}

Column Parser::parseColumnDef(std::vector<ForeignKeyDef>& fks) {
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
        } else if (matchKeyword("default")) {
            ExprPtr v = parseUnary();
            if (v->kind != ExprKind::Literal) throw DbError("DEFAULT for column '" + c.name + "' must be a constant");
            c.hasDefault = true;
            c.defaultValue = v->literal;
        } else if (matchKeyword("references")) {
            fks.push_back(parseReferences(c.name));
        } else if (!matchKeyword("null")) {
            break;
        }
    }
    return c;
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
    bool orReplace = false;
    if (matchKeyword("or")) {
        expectKeyword("replace");
        orReplace = true;
        if (!isKeyword("view")) error("VIEW after CREATE OR REPLACE");
    }
    if (matchKeyword("view")) {
        CreateViewStmt s;
        s.orReplace = orReplace;
        s.name = expectIdentifier("view name");
        expectKeyword("as");
        if (!isKeyword("select") && !isKeyword("with")) error("SELECT after AS");
        const size_t start = peek().pos;
        parseSelectStatement();  // validates the syntax
        s.sql = sourceFrom(start);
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
            if (matchKeyword("constraint")) expectIdentifier("constraint name");
            if (matchKeyword("primary")) {  // table-level PRIMARY KEY (col)
                expectKeyword("key");
                expectSymbol("(");
                tablePk.push_back(expectIdentifier("column name"));
                while (matchSymbol(",")) tablePk.push_back(expectIdentifier("column name"));
                expectSymbol(")");
                continue;
            }
            if (matchKeyword("foreign")) {
                expectKeyword("key");
                expectSymbol("(");
                const std::string col = expectIdentifier("column name");
                if (isSymbol(",")) throw DbError("Composite foreign keys are not supported (use one column)");
                expectSymbol(")");
                expectKeyword("references");
                s.foreignKeys.push_back(parseReferences(col));
                continue;
            }
            if (matchKeyword("unique")) {  // table-level UNIQUE (a, b)
                expectSymbol("(");
                std::vector<std::string> cols{expectIdentifier("column name")};
                while (matchSymbol(",")) cols.push_back(expectIdentifier("column name"));
                expectSymbol(")");
                s.uniqueGroups.push_back(std::move(cols));
                continue;
            }
            s.columns.push_back(parseColumnDef(s.foreignKeys));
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
        do {
            s.columns.push_back(expectIdentifier("column name"));
        } while (matchSymbol(","));
        expectSymbol(")");
        s.column = s.columns[0];
        return s;
    }
    error(unique ? "INDEX" : "TABLE, INDEX, VIEW or DATABASE");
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
    if (matchKeyword("view")) {
        DropViewStmt s;
        if (matchKeyword("if")) {
            expectKeyword("exists");
            s.ifExists = true;
        }
        s.name = expectIdentifier("view name");
        return s;
    }
    if (matchKeyword("index")) {
        DropIndexStmt s;
        s.name = expectIdentifier("index name");
        return s;
    }
    error("TABLE, INDEX, VIEW or DATABASE");
}

Statement Parser::parseAlter() {
    expectKeyword("table");
    AlterTableStmt s;
    s.table = expectIdentifier("table name");
    if (matchKeyword("add")) {
        if (matchKeyword("constraint")) expectIdentifier("constraint name");
        if (matchKeyword("foreign")) {
            expectKeyword("key");
            expectSymbol("(");
            const std::string col = expectIdentifier("column name");
            expectSymbol(")");
            expectKeyword("references");
            s.action = AlterAction::AddForeignKey;
            s.foreignKey = parseReferences(col);
            return s;
        }
        matchKeyword("column");
        std::vector<ForeignKeyDef> fks;
        s.action = AlterAction::AddColumn;
        s.column = parseColumnDef(fks);
        if (!fks.empty()) throw DbError("Add the column first, then ALTER TABLE ... ADD FOREIGN KEY");
        return s;
    }
    if (matchKeyword("drop")) {
        matchKeyword("column");
        s.action = AlterAction::DropColumn;
        s.name = expectIdentifier("column name");
        return s;
    }
    if (matchKeyword("rename")) {
        if (matchKeyword("to")) {
            s.action = AlterAction::RenameTable;
            s.name = expectIdentifier("new table name");
            return s;
        }
        matchKeyword("column");
        s.action = AlterAction::RenameColumn;
        s.name = expectIdentifier("column name");
        expectKeyword("to");
        s.newName = expectIdentifier("new column name");
        return s;
    }
    error("ADD, DROP or RENAME");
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
    if (isKeyword("select") || isKeyword("with")) {
        s.select = std::make_shared<SelectStmt>(parseSelectStatement());
        return s;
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

Statement Parser::parsePrepare() {
    PrepareStmt s;
    s.name = expectIdentifier("prepared statement name");
    if (matchKeyword("from")) {  // MySQL style: PREPARE q FROM 'SELECT ...'
        if (peek().type != TokenType::String) error("SQL text in quotes after FROM");
        s.sql = advance().text;
        Parser inner(s.sql);
        if (inner.parseAll().size() != 1) throw DbError("PREPARE expects exactly one statement");
        return s;
    }
    expectKeyword("as");  // PostgreSQL style: PREPARE q AS SELECT ...
    const size_t start = peek().pos;
    parseStatement();
    s.sql = sourceFrom(start);
    return s;
}

Statement Parser::parseExecute() {
    ExecuteStmt s;
    s.name = expectIdentifier("prepared statement name");
    const bool parens = matchSymbol("(");
    if (parens || matchKeyword("using")) {
        if (!(parens && isSymbol(")"))) {
            do {
                s.params.push_back(parseExpr());
            } while (matchSymbol(","));
        }
        if (parens) expectSymbol(")");
    }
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

bool Parser::atSubqueryStart() const { return isSymbol("(") && (isKeyword("select", 1) || isKeyword("with", 1)); }

std::shared_ptr<SelectStmt> Parser::parseSubqueryBody() {
    auto q = std::make_shared<SelectStmt>(parseSelectStatement());
    expectSymbol(")");
    return q;
}

// A table name or a parenthesised subquery, with an optional alias.
void Parser::parseFromItem(std::string& table, std::string& alias, std::shared_ptr<SelectStmt>& subquery) {
    if (atSubqueryStart()) {
        advance();  // '('
        subquery = parseSubqueryBody();
        alias = parseOptionalAlias();
        if (alias.empty()) throw DbError("A subquery in FROM needs an alias, e.g. (SELECT ...) AS t");
        table = alias;
        return;
    }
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

std::vector<OrderItem> Parser::parseOrderBy() {
    std::vector<OrderItem> out;
    do {
        OrderItem o;
        o.expr = parseExpr();
        if (o.expr->kind == ExprKind::Column) {
            o.table = o.expr->table;
            o.column = o.expr->column;
        } else if (o.expr->kind == ExprKind::Literal && o.expr->literal.isInt()) {
            o.position = static_cast<int>(o.expr->literal.asInt());
            if (o.position < 1) throw DbError("ORDER BY position must be 1 or more");
        }
        if (matchKeyword("desc"))
            o.desc = true;
        else
            matchKeyword("asc");
        out.push_back(std::move(o));
    } while (matchSymbol(","));
    return out;
}

SelectStmt Parser::parseSelectStatement() {
    SelectStmt s;
    if (matchKeyword("with")) {
        s.recursive = matchKeyword("recursive");
        do {
            CommonTableExpr cte;
            cte.name = expectIdentifier("name of the WITH query");
            if (matchSymbol("(")) {
                do {
                    cte.columns.push_back(expectIdentifier("column name"));
                } while (matchSymbol(","));
                expectSymbol(")");
            }
            expectKeyword("as");
            expectSymbol("(");
            cte.query = parseSubqueryBody();
            s.ctes.push_back(std::move(cte));
        } while (matchSymbol(","));
    }
    expectKeyword("select");
    parseSelectCore(s);
    for (;;) {
        SetOperation op;
        if (matchKeyword("union")) op.type = SetOpType::Union;
        else if (matchKeyword("intersect")) op.type = SetOpType::Intersect;
        else if (matchKeyword("except")) op.type = SetOpType::Except;
        else break;
        op.all = matchKeyword("all");
        if (!op.all) matchKeyword("distinct");
        op.query = std::make_shared<SelectStmt>();
        expectKeyword("select");
        parseSelectCore(*op.query);
        s.setOps.push_back(std::move(op));
    }
    if (matchKeyword("order")) {
        expectKeyword("by");
        s.orderBy = parseOrderBy();
    }
    if (matchKeyword("limit")) {
        s.limit = expectInteger("non-negative integer after LIMIT");
        if (matchSymbol(",")) {  // MySQL: LIMIT offset, count
            s.offset = s.limit;
            s.limit = expectInteger("row count after LIMIT offset,");
        }
    }
    if (matchKeyword("offset")) {
        s.offset = expectInteger("non-negative integer after OFFSET");
        if (!matchKeyword("rows")) matchKeyword("row");
    }
    return s;
}

void Parser::parseSelectCore(SelectStmt& s) {
    if (matchKeyword("distinct")) s.distinct = true;
    else matchKeyword("all");
    bool anyStar = false;
    do {
        SelectItem item;
        if (matchSymbol("*")) {
            item.star = true;
            anyStar = true;
        } else if (peek().type == TokenType::Identifier && isSymbol(".", 1) && isSymbol("*", 2)) {
            item.table = expectIdentifier("table name or alias");  // t.*
            advance();                                             // '.'
            advance();                                             // '*'
            item.star = true;
            anyStar = true;
        } else {
            item.expr = parseExpr();
            describeItem(item);
            item.alias = parseOptionalAlias();
        }
        s.items.push_back(std::move(item));
    } while (matchSymbol(","));

    if (!matchKeyword("from")) {
        // SELECT without FROM evaluates its expressions once (e.g. SELECT 1 + 1).
        const bool endsHere = atEnd() || isSymbol(";") || isSymbol(")") || isKeyword("union") ||
                              isKeyword("intersect") || isKeyword("except") || isKeyword("order") ||
                              isKeyword("limit") || isKeyword("where");
        if (anyStar || !endsHere) error("FROM");
        s.hasFrom = false;
    } else {
        parseFromItem(s.table, s.alias, s.fromSubquery);
        for (;;) {
            JoinClause j;
            if (matchSymbol(",")) {
                j.type = JoinType::Cross;  // FROM a, b  ==  FROM a CROSS JOIN b
            } else if (!parseJoinKeyword(j.type)) {
                break;
            }
            parseFromItem(j.table, j.alias, j.subquery);
            if (isKeyword("using")) throw DbError("JOIN ... USING (...) is not supported; use ON a.col = b.col");
            if (j.type == JoinType::Cross) {
                if (isKeyword("on"))
                    throw DbError("CROSS JOIN does not take an ON condition (use INNER JOIN ... ON instead)");
            } else {
                if (!matchKeyword("on"))
                    error(std::string("ON <condition> after ") + joinTypeName(j.type) + " " + j.table);
                j.on = parseExpr();
            }
            s.joins.push_back(std::move(j));
        }
    }
    if (matchKeyword("where")) s.where = parseExpr();
    if (matchKeyword("group")) {
        expectKeyword("by");
        do {
            s.groupBy.push_back(parseExpr());
        } while (matchSymbol(","));
    }
    if (matchKeyword("having")) s.having = parseExpr();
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
    if (peek().type == TokenType::Identifier && peek().text == "views") {
        advance();
        ShowTablesStmt s;
        s.views = true;
        return s;
    }
    if (peek().type == TokenType::Identifier && peek().text == "databases") {
        advance();
        return ShowDatabasesStmt{};
    }
    if (peek().type == TokenType::Identifier && (peek().text == "indexes" || peek().text == "index")) {
        advance();
        return ShowIndexesStmt{};
    }
    if (peek().type == TokenType::Identifier && (peek().text == "stats" || peek().text == "statistics")) {
        advance();
        ShowStatsStmt s;
        if (peek().type == TokenType::Identifier && !kReserved.count(peek().text)) s.table = advance().text;
        return s;
    }
    error("TABLES, VIEWS, INDEXES, STATS or DATABASES");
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
    bool negated = false;
    if (isKeyword("not") && (isKeyword("in", 1) || isKeyword("like", 1) || isKeyword("between", 1))) {
        advance();
        negated = true;
    }
    if (matchKeyword("between")) {
        // x BETWEEN a AND b  ==>  (x >= a) AND (x <= b)
        ExprPtr low = parseAdditive();
        expectKeyword("and");
        ExprPtr high = parseAdditive();
        ExprPtr copy = left->clone();
        ExprPtr both = Expr::makeBinary(BinOp::And, Expr::makeBinary(BinOp::Ge, std::move(left), std::move(low)),
                                        Expr::makeBinary(BinOp::Le, std::move(copy), std::move(high)));
        if (negated) return Expr::makeUnary(UnOp::Not, std::move(both));
        return both;
    }
    if (matchKeyword("in")) {
        expectSymbol("(");
        auto e = std::make_unique<Expr>();
        e->negated = negated;
        e->left = std::move(left);
        if (isKeyword("select") || isKeyword("with")) {
            e->kind = ExprKind::InSubquery;
            e->subquery = parseSubqueryBody();
            return e;
        }
        e->kind = ExprKind::InList;
        do {
            e->args.push_back(parseExpr());
        } while (matchSymbol(","));
        expectSymbol(")");
        return e;
    }
    if (matchKeyword("like")) {
        auto e = std::make_unique<Expr>();
        e->kind = ExprKind::Like;
        e->negated = negated;
        e->left = std::move(left);
        e->right = parseAdditive();
        return e;
    }
    if (negated) error("IN, LIKE or BETWEEN after NOT");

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
        else if (matchSymbol("||"))
            left = Expr::makeBinary(BinOp::Concat, std::move(left), parseMultiplicative());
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
        else if (matchSymbol("%"))
            left = Expr::makeBinary(BinOp::Mod, std::move(left), parseUnary());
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

void Parser::parseOver(Expr& e) {
    expectKeyword("over");
    expectSymbol("(");
    if (matchKeyword("partition")) {
        expectKeyword("by");
        do {
            e.partitionBy.push_back(parseExpr());
        } while (matchSymbol(","));
    }
    if (matchKeyword("order")) {
        expectKeyword("by");
        do {
            OrderSpec o;
            o.expr = parseExpr();
            if (matchKeyword("desc")) o.desc = true;
            else matchKeyword("asc");
            e.windowOrder.push_back(std::move(o));
        } while (matchSymbol(","));
    }
    if (isKeyword("rows") || isKeyword("range") || isKeyword("groups"))
        throw DbError("Window frames (ROWS / RANGE ...) are not supported; the default frame is used");
    expectSymbol(")");
}

ExprPtr Parser::parseFunctionCall(const std::string& name) {
    expectSymbol("(");
    auto e = std::make_unique<Expr>();
    e->func = name;
    if (name == "cast") {
        e->kind = ExprKind::Function;
        e->args.push_back(parseExpr());
        expectKeyword("as");
        e->castType = parseType();
        expectSymbol(")");
        return e;
    }
    if (isAggregateFunction(name)) {
        e->kind = ExprKind::Aggregate;
        if (matchSymbol("*")) {
            if (name != "count") throw DbError("Only COUNT accepts '*' as its argument");
            e->star = true;
        } else {
            e->distinct = matchKeyword("distinct");
            e->args.push_back(parseExpr());
        }
        expectSymbol(")");
        if (isKeyword("over")) {
            if (e->distinct) throw DbError("DISTINCT is not supported in window aggregates");
            e->kind = ExprKind::Window;
            parseOver(*e);
        }
        return e;
    }
    if (isWindowOnlyFunction(name)) {
        e->kind = ExprKind::Window;
        if (!isSymbol(")")) {
            do {
                e->args.push_back(parseExpr());
            } while (matchSymbol(","));
        }
        expectSymbol(")");
        if (!isKeyword("over")) throw DbError(name + "() is a window function and needs an OVER (...) clause");
        parseOver(*e);
        return e;
    }
    if (!isKnownScalarFunction(name)) throw DbError("Unknown function '" + name + "'");
    e->kind = ExprKind::Function;
    if (!isSymbol(")")) {
        do {
            e->args.push_back(parseExpr());
        } while (matchSymbol(","));
    }
    expectSymbol(")");
    return e;
}

ExprPtr Parser::parseCase() {
    auto e = std::make_unique<Expr>();
    e->kind = ExprKind::Case;
    if (!isKeyword("when")) e->left = parseExpr();  // simple CASE x WHEN v THEN ...
    while (matchKeyword("when")) {
        e->args.push_back(parseExpr());
        expectKeyword("then");
        e->args.push_back(parseExpr());
    }
    if (e->args.empty()) error("WHEN");
    if (matchKeyword("else")) {
        e->args.push_back(parseExpr());
        e->hasElse = true;
    }
    expectKeyword("end");
    return e;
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
            if (t.text == "true" || t.text == "false") return Expr::makeLiteral(Value::Int(advance().text == "true"));
            if (t.text == "case") {
                advance();
                return parseCase();
            }
            if (t.text == "exists") {
                advance();
                expectSymbol("(");
                auto e = std::make_unique<Expr>();
                e->kind = ExprKind::Exists;
                e->subquery = parseSubqueryBody();
                return e;
            }
            if (isSymbol("(", 1) && !kReserved.count(t.text)) return parseFunctionCall(advance().text);
            {
                std::string table, column;
                parseColumnRef(table, column, "expression");
                return Expr::makeColumn(std::move(column), std::move(table));
            }
        case TokenType::Symbol:
            if (t.text == "?" || t.text[0] == '$') {
                const int index = t.text == "?" ? nextQuestionMark_++ : std::stoi(t.text.substr(1)) - 1;
                advance();
                if (index < 0) throw DbError("Parameter numbers start at $1");
                paramCount_ = std::max(paramCount_, index + 1);
                if (params_) {
                    if (static_cast<size_t>(index) >= params_->size())
                        throw DbError("No value supplied for parameter $" + std::to_string(index + 1));
                    return Expr::makeLiteral((*params_)[static_cast<size_t>(index)]);
                }
                auto e = std::make_unique<Expr>();
                e->kind = ExprKind::Param;
                e->paramIndex = index;
                return e;
            }
            if (atSubqueryStart()) {
                advance();
                auto e = std::make_unique<Expr>();
                e->kind = ExprKind::Subquery;
                e->subquery = parseSubqueryBody();
                return e;
            }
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
