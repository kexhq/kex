#include "pattern_names.hxx"

namespace kex::ast {

auto collectPatternNames(const Pattern& pattern, std::vector<std::string>& names) -> void {
    std::visit(
        [&](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, VarPattern>) {
                if (node.name != "_") {
                    names.push_back(node.name);
                }
            } else if constexpr (std::is_same_v<T, ConstructorPattern>) {
                for (const auto& arg : node.args) {
                    if (arg) {
                        collectPatternNames(*arg, names);
                    }
                }
            } else if constexpr (std::is_same_v<T, TuplePattern>) {
                for (const auto& element : node.elements) {
                    if (element) {
                        collectPatternNames(*element, names);
                    }
                }
            } else if constexpr (std::is_same_v<T, ListPattern>) {
                for (const auto& element : node.elements) {
                    if (element) {
                        collectPatternNames(*element, names);
                    }
                }
                if (node.rest) {
                    collectPatternNames(**node.rest, names);
                }
            } else if constexpr (std::is_same_v<T, RecordPattern>) {
                // `let { name, age } = user` — a field with no sub-pattern is the
                // shorthand binding, so the field name is what it binds.
                for (const auto& field : node.fields) {
                    if (field.pattern) {
                        collectPatternNames(**field.pattern, names);
                    } else if (field.name != "_") {
                        names.push_back(field.name);
                    }
                }
            } else if constexpr (std::is_same_v<T, ThisPattern>) {
                if (node.inner) {
                    collectPatternNames(*node.inner, names);
                }
            }
        },
        pattern.kind);
}

} // namespace kex::ast
