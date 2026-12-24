#pragma once

#include <iosfwd>
#include <map>
#include <string>
#include <string_view>
#include <vector>

// `kex -s <Name>`: the standard library's own documentation, read out of the
// stdlib sources this compiler loads. Nothing here is written by hand or
// generated ahead of time, so what it prints cannot describe a different
// version of the library than the one a program will be checked against.
namespace kex::help {

enum class OwnerKind { Module, Type, Record, Trait };

// A doc comment as help shows it: the prose with its code spans highlighted,
// then `@param`s as a list, `@return` as one line and each `@example` as a
// highlighted code block. Colored when kex::color is enabled.
auto renderDoc(const std::string& doc) -> std::string;

// The type a doc tag's text starts with, without the brackets that delimit it:
// `[X?]` is `X?` and `[[Y]]` is `[Y]`. Empty when it starts with none. `rest`
// receives the description after it.
auto tagType(const std::string& text, std::string& rest) -> std::string;

// One thing a caller can write: a function of a module, or a method a `make`
// or `trait` block gives a type.
struct ApiMember {
    std::string name;
    std::string signature; // as declared: `first :> X?`
    // The block that declares it, as written: `make [Number]`. Empty for a
    // module's own functions and a trait's own methods.
    std::string group;
    std::string doc;
    // The `using` that brings this member in when its owner's does not: a
    // method an opt-in module adds to a prelude type. Empty otherwise.
    std::string requiresUsing;
};

// A name `kex -s` can be asked about: a module, a type, a record or a trait.
struct ApiOwner {
    std::string name; // qualified: `FS.File`
    OwnerKind kind = OwnerKind::Type;
    std::string declaration; // `type Optional<X> = Just(X) | None`
    std::string doc;
    // The `using` a program needs before it can say this name; empty when the
    // prelude already provides it.
    std::string requiresUsing;
    std::vector<std::string> traits;
    std::vector<ApiMember> members;
};

class ApiIndex {
public:
    // Every source under the standard-library root. `warnings` receives one
    // line per file that could not be read, so a broken stdlib file costs its
    // own entries rather than the whole lookup.
    static auto fromStandardLibrary(std::ostream& warnings) -> ApiIndex;

    // `usingName` is the module a program must import to see this source,
    // spelled from its path; empty for a prelude source. Throws what the
    // lexer and parser throw.
    auto addSource(const std::string& path, std::string source, const std::string& usingName)
        -> void;

    auto empty() const -> bool {
        return m_owners.empty();
    }

    // Every owner, one line each.
    auto printOverview(std::ostream& out) const -> void;

    // An owner (`List`), one member (`List.first`), or a member by its bare
    // name (`first`). False when nothing matched; the nearest names have then
    // been printed to `err`.
    auto printTopic(std::string_view query, std::ostream& out, std::ostream& err) const -> bool;

    // A declaration the checker resolved, as `printTopic` shows it: the owner
    // `owner` (a module, type, record or trait by its full name; "" is the
    // top level) when `member` is empty, else that owner's members called
    // `member`, its traits' included. Exact names only, as resolved: no
    // spelling is guessed at. False when this index has none.
    auto printEntity(const std::string& owner, const std::string& member, std::ostream& out) const
        -> bool;

private:
    auto findOwners(std::string_view name) const -> std::vector<const ApiOwner*>;
    auto traitOwner(const std::string& name) const -> const ApiOwner*;
    // The traits `owner` claims, and each one they require (`trait Monoid,
    // require: Semigroup`), each once: what its values may call.
    auto traitsWithRequired(const ApiOwner& owner) const -> std::vector<std::string>;
    auto printOwner(const ApiOwner& owner, std::ostream& out) const -> void;

    std::map<std::string, ApiOwner> m_owners;
};

} // namespace kex::help
