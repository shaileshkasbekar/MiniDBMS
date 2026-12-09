#include "engine/catalog.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace minidb {

namespace {

DataType parseTypeName(const std::string& s) {
    if (s == "INT") return DataType::Int;
    if (s == "DOUBLE") return DataType::Double;
    if (s == "TEXT") return DataType::Text;
    throw DbError("corrupt catalog: unknown type '" + s + "'");
}

FkAction parseAction(const std::string& s) {
    if (s == "CASCADE") return FkAction::Cascade;
    if (s == "SET_NULL") return FkAction::SetNull;
    return FkAction::Restrict;
}

std::string actionToken(FkAction a) { return a == FkAction::SetNull ? "SET_NULL" : fkActionName(a); }

}  // namespace

std::string hexEncode(const std::string& s) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    out.reserve(s.size() * 2 + 1);
    for (unsigned char c : s) {
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out.empty() ? "-" : out;  // "-" keeps the token non-empty
}

std::string hexDecode(const std::string& s) {
    if (s == "-") return "";
    if (s.size() % 2) throw DbError("corrupt catalog: bad hex text");
    auto val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        throw DbError("corrupt catalog: bad hex digit");
    };
    std::string out;
    for (size_t i = 0; i < s.size(); i += 2) out += static_cast<char>(val(s[i]) * 16 + val(s[i + 1]));
    return out;
}

std::string encodeValue(const Value& v) {
    if (v.isNull()) return hexEncode("N:");
    if (v.isInt()) return hexEncode("I:" + std::to_string(v.asInt()));
    if (v.isDouble()) {
        char buf[40];
        std::snprintf(buf, sizeof(buf), "D:%.17g", v.asDouble());
        return hexEncode(buf);
    }
    return hexEncode("T:" + v.asText());
}

Value decodeValue(const std::string& token) {
    const std::string s = hexDecode(token);
    if (s.size() < 2 || s[1] != ':') throw DbError("corrupt catalog: bad value");
    const std::string body = s.substr(2);
    switch (s[0]) {
        case 'N': return Value::Null();
        case 'I': return Value::Int(std::stoll(body));
        case 'D': return Value::Double(std::stod(body));
        case 'T': return Value::Text(body);
    }
    throw DbError("corrupt catalog: bad value type");
}

void Catalog::load(const std::string& path) {
    path_ = path;
    tables.clear();
    indexes.clear();
    views.clear();
    stats.clear();
    std::ifstream in(path);
    if (!in) return;

    std::string line;
    if (!std::getline(in, line) || line.rfind("MINIDB_CATALOG", 0) != 0)
        throw DbError("corrupt catalog file '" + path + "'");

    TableSchema* current = nullptr;
    size_t expectedColumns = 0;
    while (std::getline(in, line)) {
        std::istringstream ls(line);
        std::string kind;
        if (!(ls >> kind)) continue;
        if (kind == "TABLE") {
            TableSchema t;
            if (!(ls >> t.name >> expectedColumns)) throw DbError("corrupt catalog: bad TABLE line");
            current = &(tables[t.name] = t);
        } else if (kind == "COLUMN") {
            if (!current) throw DbError("corrupt catalog: COLUMN before TABLE");
            Column c;
            std::string type;
            int pk = 0, nn = 0, uq = 0;
            if (!(ls >> c.name >> type >> pk >> nn >> uq)) throw DbError("corrupt catalog: bad COLUMN line");
            c.type = parseTypeName(type);
            c.primaryKey = pk != 0;
            c.notNull = nn != 0;
            c.unique = uq != 0;
            std::string extra, value;
            while (ls >> extra) {
                if (extra == "DEFAULT" && (ls >> value)) {
                    c.hasDefault = true;
                    c.defaultValue = decodeValue(value);
                }
            }
            current->columns.push_back(c);
        } else if (kind == "FK") {
            if (!current) throw DbError("corrupt catalog: FK before TABLE");
            ForeignKey fk;
            std::string action;
            if (!(ls >> fk.name >> fk.column >> fk.refTable >> fk.refColumn >> action))
                throw DbError("corrupt catalog: bad FK line");
            fk.onDelete = parseAction(action);
            current->foreignKeys.push_back(fk);
        } else if (kind == "INDEX") {
            IndexInfo ix;
            int uq = 0;
            if (!(ls >> ix.name >> ix.table >> ix.column >> uq)) throw DbError("corrupt catalog: bad INDEX line");
            ix.unique = uq != 0;
            std::string extra, list;
            if (ls >> extra && extra == "COLUMNS" && (ls >> list)) {
                std::stringstream cs(list);
                std::string col;
                while (std::getline(cs, col, ',')) ix.columns.push_back(col);
            }
            indexes[ix.name] = ix;
        } else if (kind == "VIEW") {
            std::string name, sql;
            if (!(ls >> name >> sql)) throw DbError("corrupt catalog: bad VIEW line");
            views[name] = hexDecode(sql);
        } else if (kind == "STATS") {
            std::string table;
            uint64_t rows = 0;
            if (!(ls >> table >> rows)) throw DbError("corrupt catalog: bad STATS line");
            stats[table].rowCount = rows;
        } else if (kind == "COLSTATS") {
            std::string table, column, mn, mx;
            ColumnStats cs;
            if (!(ls >> table >> column >> cs.distinct >> cs.nulls >> mn >> mx))
                throw DbError("corrupt catalog: bad COLSTATS line");
            cs.min = decodeValue(mn);
            cs.max = decodeValue(mx);
            stats[table].columns[column] = cs;
        } else {
            throw DbError("corrupt catalog: unknown entry '" + kind + "'");
        }
    }
    for (const auto& [name, t] : tables)
        if (t.columns.empty()) throw DbError("corrupt catalog: table '" + name + "' has no columns");
    (void)expectedColumns;
}

void Catalog::save() const {
    const std::string tmp = path_ + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) throw DbError("cannot write catalog '" + tmp + "'");
        out << "MINIDB_CATALOG 1\n";
        for (const auto& [name, t] : tables) {
            out << "TABLE " << name << " " << t.columns.size() << "\n";
            for (const Column& c : t.columns) {
                out << "COLUMN " << c.name << " " << dataTypeName(c.type) << " " << c.primaryKey << " " << c.notNull
                    << " " << c.unique;
                if (c.hasDefault) out << " DEFAULT " << encodeValue(c.defaultValue);
                out << "\n";
            }
            for (const ForeignKey& fk : t.foreignKeys)
                out << "FK " << fk.name << " " << fk.column << " " << fk.refTable << " " << fk.refColumn << " "
                    << actionToken(fk.onDelete) << "\n";
        }
        for (const auto& [name, ix] : indexes) {
            out << "INDEX " << name << " " << ix.table << " " << ix.column << " " << ix.unique;
            if (ix.columns.size() > 1) {
                out << " COLUMNS ";
                for (size_t i = 0; i < ix.columns.size(); ++i) out << (i ? "," : "") << ix.columns[i];
            }
            out << "\n";
        }
        for (const auto& [name, sql] : views) out << "VIEW " << name << " " << hexEncode(sql) << "\n";
        for (const auto& [table, ts] : stats) {
            out << "STATS " << table << " " << ts.rowCount << "\n";
            for (const auto& [col, cs] : ts.columns)
                out << "COLSTATS " << table << " " << col << " " << cs.distinct << " " << cs.nulls << " "
                    << encodeValue(cs.min) << " " << encodeValue(cs.max) << "\n";
        }
        out.flush();
        if (!out) throw DbError("cannot write catalog '" + tmp + "'");
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path_, ec);
    if (ec) {  // some platforms refuse to rename over an existing file
        std::filesystem::remove(path_, ec);
        std::filesystem::rename(tmp, path_, ec);
        if (ec) throw DbError("cannot replace catalog '" + path_ + "': " + ec.message());
    }
}

}  // namespace minidb
