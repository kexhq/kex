#pragma once
#include "string_utils.hxx"

#include "../semantic/symbol_info.hxx"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#elif defined(__linux__)
#include <unistd.h>
#endif

namespace kex {

inline auto executablePath() -> std::filesystem::path {
#if defined(__APPLE__)
    uint32_t size = 1024;
    std::vector<char> buffer(size);
    if (_NSGetExecutablePath(buffer.data(), &size) != 0) {
        buffer.resize(size);
    }
    if (_NSGetExecutablePath(buffer.data(), &size) == 0) {
        return std::filesystem::weakly_canonical(buffer.data());
    }
#elif defined(__linux__)
    std::vector<char> buffer(4096);
    const auto size = readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
    if (size > 0) {
        buffer[static_cast<size_t>(size)] = '\0';
        return std::filesystem::weakly_canonical(buffer.data());
    }
#endif
    return {};
}

inline auto executableDirectory() -> std::filesystem::path {
    const auto path = executablePath();
    return path.empty() ? path : path.parent_path();
}

// All standard-library sources share one root. `prelude.kex` is the manifest
// that selects the automatically visible subset; every other module remains
// opt-in through `using`.
inline auto standardLibraryRootCandidates() -> std::vector<std::filesystem::path> {
    std::vector<std::filesystem::path> candidates;
    if (const char* configured = std::getenv("KEX_STDLIB_DIR"); configured && *configured) {
        candidates.emplace_back(configured);
    }
    if (const char* configured = std::getenv("KEX_LIBRARY_DIR"); configured && *configured) {
        candidates.emplace_back(configured);
    }
    if (const auto executableDir = executableDirectory(); !executableDir.empty()) {
        candidates.push_back((executableDir / "../share/kex/stdlib").lexically_normal());
        candidates.push_back((executableDir / "../src/stdlib").lexically_normal());
    }
#ifdef KEX_STDLIB_DIR
    candidates.emplace_back(KEX_STDLIB_DIR);
#endif
#ifdef KEX_STDLIB_MODULE_DIR
    candidates.emplace_back(KEX_STDLIB_MODULE_DIR);
#endif
    candidates.emplace_back("/stdlib");

    std::vector<std::filesystem::path> roots;
    for (const auto& candidate : candidates) {
        std::error_code ec;
        if (!std::filesystem::is_directory(candidate, ec) || ec) {
            continue;
        }
        const auto normalized = candidate.lexically_normal();
        if (std::find(roots.begin(), roots.end(), normalized) == roots.end()) {
            roots.push_back(normalized);
        }
    }
    return roots;
}

inline auto standardLibraryModuleRoots() -> std::vector<std::string> {
    static const std::vector<std::string> roots = [] {
        std::vector<std::string> result;
        for (const auto& root : standardLibraryRootCandidates()) {
            result.push_back(root.string());
        }
        return result;
    }();
    return roots;
}

// `roots` without the standard library's: the project's own module roots.
// A stdlib module is consulted through its compiled interface; merging its
// SOURCE as well adds a second, unannotated candidate for every function it
// defines (spec/typestate_survives_standin.kex). Merging is for the
// project's modules, which have no interface yet.
inline auto withoutStandardLibraryRoots(std::vector<std::string> roots)
    -> std::vector<std::string> {
    const auto stdlib = standardLibraryModuleRoots();
    std::erase_if(roots, [&](const std::string& root) {
        return std::find(stdlib.begin(), stdlib.end(), root) != stdlib.end();
    });
    return roots;
}

// The manifest vocabulary (`bundle`, `version`, `tey`, ...) that a
// `package.kex` is written in. Deliberately NOT under src/stdlib: everything
// there is compiled into the stdlib artifact, which would put these names in
// front of every program. They live on their own and are loaded only for the
// file that speaks them.
inline auto manifestVocabularyFile() -> std::string {
    std::vector<std::filesystem::path> candidates;
    if (const char* configured = std::getenv("KEX_MANIFEST_DIR"); configured && *configured) {
        candidates.emplace_back(configured);
    }
    if (const auto executableDir = executableDirectory(); !executableDir.empty()) {
        candidates.push_back((executableDir / "../share/kex/manifest").lexically_normal());
        candidates.push_back((executableDir / "../src/manifest").lexically_normal());
    }
#ifdef KEX_MANIFEST_DIR
    candidates.emplace_back(KEX_MANIFEST_DIR);
#endif
    for (const auto& candidate : candidates) {
        const auto file = candidate / "bundle.kex";
        std::error_code ec;
        if (std::filesystem::is_regular_file(file, ec) && !ec) {
            return file.string();
        }
    }
    return {};
}

inline auto preludeManifestPath(const std::filesystem::path& root)
    -> std::optional<std::filesystem::path> {
    auto manifest = root / "prelude.kex";
    std::error_code ec;
    if (std::filesystem::is_regular_file(manifest, ec) && !ec) {
        return manifest;
    }
    return std::nullopt;
}

// The prelude's sources by compilation tier, as `root`'s `prelude.kex` lists
// them. A tier is a run of `using` lines, and a blank line ends it; comment
// lines are skipped and end nothing. The tiers compile one after another, each
// in the order the manifest lists it, so the manifest alone says what the
// prelude holds and in what order.
inline auto preludeTiersFromRoot(const std::filesystem::path& root)
    -> std::vector<std::vector<std::string>> {
    auto manifest = preludeManifestPath(root);
    if (!manifest) {
        return {};
    }

    std::ifstream input(*manifest);
    if (!input) {
        throw std::runtime_error("cannot read prelude manifest: " + manifest->string());
    }
    std::vector<std::vector<std::string>> tiers(1);
    std::unordered_set<std::string> importedModules;
    std::string line;
    size_t lineNumber = 0;
    while (std::getline(input, line)) {
        ++lineNumber;
        const auto first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos) {
            if (!tiers.back().empty()) {
                tiers.emplace_back();
            }
            continue;
        }
        if (line[first] == '#') {
            continue;
        }
        constexpr std::string_view prefix = "using ";
        auto fail = [&](const std::string& message) {
            throw std::runtime_error(
                manifest->string() + ":" + std::to_string(lineNumber) + ": " + message);
        };
        if (line.compare(first, prefix.size(), prefix) != 0) {
            fail("expected a bare `using Module.Name` entry");
        }
        auto module = line.substr(first + prefix.size());
        const auto last = module.find_last_not_of(" \t\r");
        module.resize(last == std::string::npos ? 0 : last + 1);
        if (module.empty() || module.find_first_of(" ,") != std::string::npos) {
            fail("expected exactly one module name after `using`");
        }
        if (!importedModules.insert(module).second) {
            fail("duplicate prelude import: " + module);
        }

        std::filesystem::path relative;
        std::stringstream segments(module);
        std::string segment;
        while (std::getline(segments, segment, '.')) {
            if (segment.empty() || !kex::startsUppercase(segment) ||
                !std::all_of(segment.begin(), segment.end(), [](unsigned char c) {
                    return std::isalnum(c) || c == '_';
                })) {
                fail("invalid module name: " + module);
            }
            // The file the module resolver finds it in: snake_case
            // (`FileHandle` → `file_handle.kex`), as STYLE.md names files.
            relative /= kex::snakeCased(segment);
        }
        relative += ".kex";
        auto source = root / relative;
        std::error_code ec;
        if (!std::filesystem::is_regular_file(source, ec) || ec) {
            throw std::runtime_error(
                "prelude imports missing standard-library source: " + module + " (" +
                source.string() + ")");
        }
        tiers.back().push_back(source.string());
    }
    if (tiers.back().empty()) {
        tiers.pop_back();
    }
    return tiers;
}

// The prelude's sources in manifest order, which is their compilation order:
// tier after tier.
inline auto preludeFilesFromRoot(const std::filesystem::path& root) -> std::vector<std::string> {
    std::vector<std::string> files;
    for (auto& tier : preludeTiersFromRoot(root)) {
        files.insert(
            files.end(), std::make_move_iterator(tier.begin()),
            std::make_move_iterator(tier.end()));
    }
    return files;
}

// The standard library's root: the directory holding the first available
// `prelude.kex`. Every stdlib source lives under it, at any depth.
inline auto standardLibraryRoot() -> std::optional<std::filesystem::path> {
    for (const auto& root : standardLibraryRootCandidates()) {
        if (preludeManifestPath(root)) {
            return root;
        }
    }
    return std::nullopt;
}

// Returns the sources imported by the first available `prelude.kex` manifest,
// in manifest order.
inline auto preludeSourceFiles() -> std::vector<std::string> {
    const auto root = standardLibraryRoot();
    return root ? preludeFilesFromRoot(*root) : std::vector<std::string>{};
}

// The same sources grouped by tier (preludeTiersFromRoot).
inline auto preludeSourceTiers() -> std::vector<std::vector<std::string>> {
    const auto root = standardLibraryRoot();
    return root ? preludeTiersFromRoot(*root) : std::vector<std::vector<std::string>>{};
}

// Returns the first available opt-in standard-library source set. This mirrors
// preludeSourceFiles(), excluding both the manifest and everything it imports.
inline auto standardLibrarySourceFiles() -> std::vector<std::string> {
    // The stdlib does not change within a process; the manifest read and the
    // recursive directory walk below are paid once per invocation instead of
    // once per caller (preludeSourceHash, sourceSemanticInterfaces,
    // toolchainFingerprint, ...).
    static const std::vector<std::string> files = [] {
        for (const auto& rootString : standardLibraryModuleRoots()) {
            const auto root = std::filesystem::path(rootString);
            if (!preludeManifestPath(root)) {
                continue;
            }
            std::error_code ec;
            std::vector<std::string> result;
            std::unordered_set<std::string> automatic;
            for (const auto& path : preludeFilesFromRoot(root)) {
                automatic.insert(std::filesystem::path(path).lexically_normal().string());
            }
            for (const auto& entry : std::filesystem::recursive_directory_iterator(root, ec)) {
                if (entry.path().extension() == ".kex" &&
                    entry.path().filename() != "prelude.kex" &&
                    !automatic.contains(entry.path().lexically_normal().string())) {
                    result.push_back(entry.path().string());
                }
            }
            if (!ec) {
                std::sort(result.begin(), result.end());
                return result;
            }
        }
        return std::vector<std::string>{};
    }();
    return files;
}

// Whether `file` lies under the directory `root`, at any depth.
inline auto isUnderDirectory(const std::filesystem::path& file, const std::filesystem::path& root)
    -> bool {
    const auto relative = file.lexically_normal().lexically_relative(root.lexically_normal());
    return !relative.empty() && *relative.begin() != ".." && *relative.begin() != ".";
}

// The opt-in stdlib modules under `root`, nested ones included: what one
// checked stdlib program holds after the tier-ordered prelude. BEAM's prelude
// build and the walker's prelude check both read it.
inline auto optInStdlibSources(const std::filesystem::path& root) -> std::vector<std::string> {
    auto files = standardLibrarySourceFiles();
    std::erase_if(files, [&](const auto& file) { return !isUnderDirectory(file, root); });
    return files;
}

// Sources compiled into the installed stdlib artifact: the manifest-selected
// prelude, then every opt-in module under the stdlib root, nested or not.
inline auto standardLibraryArtifactSourceFiles() -> std::vector<std::string> {
    static const std::vector<std::string> files = [] {
        const auto root = standardLibraryRoot();
        if (!root) {
            return std::vector<std::string>{};
        }
        auto result = preludeFilesFromRoot(*root);
        if (result.empty()) {
            return result;
        }
        auto optIn = optInStdlibSources(*root);
        result.insert(result.end(), optIn.begin(), optIn.end());
        return result;
    }();
    return files;
}

} // namespace kex
