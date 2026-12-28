#pragma once
// The names in scope while a function is emitted: what each IR name is called
// in the output. An IR name may shadow another (`let x = f(x)`), so each
// binding gets one of its own (`Value`, how the output writes it), and leaving a
// Scope brings the old one back.
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace kex::backend {

template <typename Value>
class Names {
public:
    auto bind(const std::string& name, Value value) -> void {
        const auto found = m_names.find(name);
        m_undo.emplace_back(
            name, found == m_names.end() ? std::nullopt : std::optional(found->second));
        m_names[name] = std::move(value);
    }
    auto find(const std::string& name) const -> const Value* {
        const auto found = m_names.find(name);
        return found == m_names.end() ? nullptr : &found->second;
    }

    class Scope {
    public:
        explicit Scope(Names& names) : m_owner(names), m_start(names.m_undo.size()) {}
        ~Scope() {
            while (m_owner.m_undo.size() > m_start) {
                auto& [name, old] = m_owner.m_undo.back();
                if (old) {
                    m_owner.m_names[name] = std::move(*old);
                } else {
                    m_owner.m_names.erase(name);
                }
                m_owner.m_undo.pop_back();
            }
        }
        Scope(const Scope&) = delete;
        auto operator=(const Scope&) -> Scope& = delete;

    private:
        Names& m_owner;
        std::size_t m_start;
    };

private:
    std::unordered_map<std::string, Value> m_names;
    std::vector<std::pair<std::string, std::optional<Value>>> m_undo;
};

} // namespace kex::backend
