#include "engine/catalog.h"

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

}  // namespace

void Catalog::load(const std::string& path) {
    path_ = path;
    tables.clear();
    indexes.clear();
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
            current->columns.push_back(c);
        } else if (kind == "INDEX") {
            IndexInfo ix;
            int uq = 0;
            if (!(ls >> ix.name >> ix.table >> ix.column >> uq)) throw DbError("corrupt catalog: bad INDEX line");
            ix.unique = uq != 0;
            indexes[ix.name] = ix;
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
            for (const Column& c : t.columns)
                out << "COLUMN " << c.name << " " << dataTypeName(c.type) << " " << c.primaryKey << " " << c.notNull
                    << " " << c.unique << "\n";
        }
        for (const auto& [name, ix] : indexes)
            out << "INDEX " << name << " " << ix.table << " " << ix.column << " " << ix.unique << "\n";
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
