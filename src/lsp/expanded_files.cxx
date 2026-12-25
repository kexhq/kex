#include "expanded_files.hxx"

#include "../ast/clone.hxx"
#include "../compiled/expand.hxx"

#include <algorithm>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace kex::lsp {

namespace {

struct Kept {
    std::string source;
    const semantic::ImportedInterfaces* interfaces = nullptr;
    // Every file it was made from, and every place where a new file would
    // take one's name, as it was then (compiled::fileStamp).
    std::map<std::string, std::string> stamps;
    ast::Program program;
};

// By path and the roots searched from there: the last source of each file.
auto keyOf(const std::string& path, const std::vector<std::string>& moduleRoots) -> std::string {
    auto key = path;
    for (const auto& root : compiled::effectiveModuleRoots(moduleRoots)) {
        key += '\x1f' + root;
    }
    return key;
}

auto keptFiles() -> std::unordered_map<std::string, Kept>& {
    static std::unordered_map<std::string, Kept> files;
    return files;
}

} // namespace

auto keptPath(const std::string& path) -> const std::string& {
    static std::unordered_set<std::string> paths;
    return *paths.insert(path).first;
}

auto recallExpanded(
    const std::string& path,
    const std::string& source,
    const std::vector<std::string>& moduleRoots,
    const semantic::ImportedInterfaces* interfaces) -> std::optional<ast::Program> {
    const auto found = keptFiles().find(keyOf(path, moduleRoots));
    if (found == keptFiles().end()) {
        return std::nullopt;
    }
    const auto& kept = found->second;
    if (kept.source != source || kept.interfaces != interfaces ||
        !std::ranges::all_of(kept.stamps, [](const auto& stamp) {
            return compiled::fileStamp(stamp.first) == stamp.second;
        })) {
        return std::nullopt;
    }
    return ast::clone(kept.program);
}

auto expandAndKeep(
    ast::Program& program,
    const std::string& path,
    const std::string& source,
    bool parsedCleanly,
    const std::vector<std::string>& moduleRoots,
    const semantic::ImportedInterfaces* interfaces,
    std::vector<semantic::Diagnostic>& diagnostics) -> bool {
    compiled::ExpandOptions options;
    options.sourcePath = path;
    options.moduleRoots = moduleRoots;
    options.interfaces = interfaces;
    const compiled::DependencyRecorder recorder;
    const auto before = diagnostics.size();
    if (!compiled::expand(program, diagnostics, options)) {
        return false;
    }
    if (!parsedCleanly || diagnostics.size() > before) {
        return true;
    }
    if (auto copy = ast::clone(program)) {
        auto files = recorder.files();
        // The document itself is known by its source: the editor's may be
        // ahead of the file.
        files.erase(path);
        files.merge(compiled::shadowsOf(files, compiled::effectiveModuleRoots(moduleRoots)));
        std::map<std::string, std::string> stamps;
        for (const auto& file : files) {
            stamps.emplace(file, compiled::fileStamp(file));
        }
        keptFiles().insert_or_assign(
            keyOf(path, moduleRoots),
            Kept{source, interfaces, std::move(stamps), std::move(*copy)});
    }
    return true;
}

} // namespace kex::lsp
