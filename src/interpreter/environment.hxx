#pragma once

#include "value.hxx"
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace kex::interpreter {

class Environment {
public:
    using Imports = std::unordered_map<std::string, ValuePtr>;

    explicit Environment(std::shared_ptr<Environment> parent = nullptr);

    auto define(const std::string& name, ValuePtr value, bool isMutable = false) -> void;
    auto erase(const std::string& name) -> void;
    auto set(const std::string& name, ValuePtr value) -> bool;
    auto get(const std::string& name) const -> ValuePtr;
    auto has(const std::string& name) const -> bool;
    // Whether `name` is bound in this environment or a parent before `outer`
    // is reached: a binding of the code being run rather than of `outer`.
    auto bindsBefore(const std::string& name, const Environment* outer) const -> bool;
    // Only meaningful when has(name) is true; absent bindings are reported as
    // immutable so callers don't need a separate existence check.
    auto isMutable(const std::string& name) const -> bool;
    auto parent() const -> std::shared_ptr<Environment>;
    // Names bound here as if defined before any other, in a table every call
    // of a function shares: a module can import hundreds.
    auto setImports(std::shared_ptr<const Imports> imports) -> void;
    // Names bound directly in this environment (not parents).
    auto names() const -> std::vector<std::string>;
    // Every `var` binding visible from here, innermost first, the one a name
    // resolves to and none it shadows. A spawned process starts from copies
    // of them: it sees their values at the spawn and nothing the parent
    // assigns afterwards, and its own assignments stay in it.
    auto visibleMutableBindings() const -> std::vector<std::pair<std::string, ValuePtr>>;
    // The function call a `return` evaluated in this scope leaves: the
    // nearest one set on this environment or a parent. A block's environment
    // chains to the function it was WRITTEN in, which is what makes a
    // `return` in a block leave that function (kexhq/kex#408). The flag is
    // true while the call runs; see ReturnException.
    auto setReturnFrame(std::shared_ptr<bool> frame) -> void;
    auto returnFrame() const -> std::shared_ptr<bool>;

private:
    struct Binding {
        ValuePtr value;
        bool isMutable = false;
    };

    auto importNamed(const std::string& name) const -> const ValuePtr*;

    std::unordered_map<std::string, Binding> m_bindings;
    // The names in m_bindings that are `var`s: every block made asks for them,
    // and the outermost scope holds the whole standard library's names.
    std::vector<std::string> m_mutableNames;
    std::shared_ptr<const Imports> m_imports;
    std::shared_ptr<Environment> m_parent;
    std::shared_ptr<bool> m_returnFrame;
};

} // namespace kex::interpreter
