#pragma once

// The names of unknown types the checker has met: those it has reported, and
// those it reports once every declaration is registered. Neither holds the AST
// node of a name, as it may be a temporary: `Type.of(X)` resolves one.

#include "../ast/ast.hxx"
#include "../lexer/token.hxx"
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace kex::semantic {

// Names already reported, told by what was written and where.
class ReportedTypeNames {
public:
    // Records the name; whether it was not there yet.
    auto add(const ast::TypeName& name, const SourceLocation& at) -> bool {
        return m_names.emplace(std::string(at.file), at.line, at.column, name.dotted()).second;
    }
    auto clear() -> void {
        m_names.clear();
    }

private:
    std::set<std::tuple<std::string, int, int, std::string>> m_names;
};

// A name to judge later, with the imported types it named out of reach where
// it was written (unreachedImportedTypes), which the `using`s there decided.
struct PendingUnknownType {
    ast::TypeName name;
    SourceLocation at;
    std::vector<std::string> unreached;
};

} // namespace kex::semantic
