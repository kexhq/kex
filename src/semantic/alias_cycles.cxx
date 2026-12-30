#include "alias_cycles.hxx"

#include <algorithm>
#include <set>
#include <variant>
#include <vector>

namespace kex::semantic {

namespace {

class Expansion {
public:
    explicit Expansion(const std::unordered_map<std::string, TypePtr>& aliases)
        : m_aliases(aliases) {}

    auto comesBackFrom(const std::string& identity) -> std::optional<std::string> {
        if (std::ranges::find(m_path, identity) != m_path.end()) {
            return identity;
        }
        if (m_ending.contains(identity)) {
            return std::nullopt;
        }
        m_path.push_back(identity);
        if (auto again = comesBackThrough(m_aliases.at(identity))) {
            return again;
        }
        m_path.pop_back();
        m_ending.insert(identity);
        return std::nullopt;
    }

private:
    auto comesBackThrough(const TypePtr& body) -> std::optional<std::string> {
        if (!body) {
            return std::nullopt;
        }
        if (const auto* either = std::get_if<UnionType>(&body->kind)) {
            for (const auto& member : either->members) {
                if (auto again = comesBackThrough(member)) {
                    return again;
                }
            }
            return std::nullopt;
        }
        const auto* named = std::get_if<NamedType>(&body->kind);
        return named && !named->shadowsPrelude && m_aliases.contains(named->name)
                   ? comesBackFrom(named->name)
                   : std::nullopt;
    }

    const std::unordered_map<std::string, TypePtr>& m_aliases;
    // The aliases being expanded, outermost first, and those known to end.
    std::vector<std::string> m_path;
    std::set<std::string> m_ending;
};

} // namespace

auto aliasCycleFrom(
    const std::string& identity, const std::unordered_map<std::string, TypePtr>& aliases)
    -> std::optional<std::string> {
    return Expansion(aliases).comesBackFrom(identity);
}

} // namespace kex::semantic
