#pragma once

#include <optional>
#include <string>
#include <vector>

namespace kex::module {

struct Resolution {
    std::string moduleName;
    std::string path;
    // Later source-root matches hidden by `path`, in source-root order.
    std::vector<std::string> shadowedPaths;
    // Found through the file of a module it is nested in (`DB.Store.Store`,
    // the type `Store` in db/store.kex), not through a file of its own.
    bool enclosing = false;
};

class Resolver {
public:
    explicit Resolver(std::vector<std::string> roots = {"lib", "src"});
    auto resolve(const std::string& moduleName, const std::string& currentModule = "") const
        -> std::optional<Resolution>;
    static auto isForeignNamespace(const std::string& moduleName) -> bool;
    // The program's entry file, which no `using` may resolve to: its own
    // directory is a source root, so a script named after the module it
    // imports (`dimensions.kex` saying `using Dimensions`) would otherwise
    // import itself and shadow the real module. Process-wide, set once by the
    // CLI; empty means no file is excluded.
    static auto setEntryFile(const std::string& path) -> void;
    // Remember resolutions for the rest of the process (one build, where no
    // source file comes or goes); off by default, and turning it off forgets
    // them.
    static auto setCaching(bool on) -> void;

    // The same for as long as it lives: one analysis in the language server,
    // which must see a file that appeared since the last one.
    class Remembering {
    public:
        Remembering();
        ~Remembering();
        Remembering(const Remembering&) = delete;
        auto operator=(const Remembering&) -> Remembering& = delete;

    private:
        bool m_started;
    };

private:
    auto resolveUncached(const std::string& moduleName, const std::string& currentModule) const
        -> std::optional<Resolution>;
    std::vector<std::string> m_roots;
};

} // namespace kex::module
