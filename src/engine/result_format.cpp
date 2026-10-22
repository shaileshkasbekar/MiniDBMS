#include "engine/result_format.h"

#include <algorithm>
#include <sstream>

namespace minidb {

std::string formatTable(const QueryResult& result) {
    const size_t n = result.columns.size();
    std::vector<size_t> width(n);
    for (size_t c = 0; c < n; ++c) width[c] = result.columns[c].size();
    for (const Row& row : result.rows)
        for (size_t c = 0; c < n && c < row.size(); ++c) width[c] = std::max(width[c], row[c].toString().size());

    std::ostringstream os;
    auto rule = [&] {
        os << '+';
        for (size_t c = 0; c < n; ++c) os << std::string(width[c] + 2, '-') << '+';
        os << '\n';
    };
    auto cell = [&](const std::string& text, size_t w, bool right) {
        const std::string pad(w - text.size(), ' ');
        os << ' ' << (right ? pad + text : text + pad) << " |";
    };

    rule();
    os << '|';
    for (size_t c = 0; c < n; ++c) cell(result.columns[c], width[c], false);
    os << '\n';
    rule();
    for (const Row& row : result.rows) {
        os << '|';
        for (size_t c = 0; c < n; ++c) {
            const Value& v = c < row.size() ? row[c] : Value();
            cell(v.toString(), width[c], v.isNumeric());
        }
        os << '\n';
    }
    if (!result.rows.empty()) rule();
    return os.str();
}

}  // namespace minidb
