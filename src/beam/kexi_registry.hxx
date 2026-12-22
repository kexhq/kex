#pragma once
// KexI registry: stores loaded module interfaces for the REPL.
// Supports loading .kx.beam files (entry + companions), querying
// exports/functions/types, and reload/replacement.
#include "kexi.hxx"
#include "../ir/lower.hxx"
#include "../module/package_metadata.hxx"
#include "../semantic/imported_interfaces.hxx"
#include <string>
#include <unordered_map>
#include <vector>

namespace kex::beam {

struct LoadedModule {
    std::string beamAtom;
    std::string beamPath;
    KexiChunk chunk;
};

struct LoadedUnit {
    std::string entryBeamAtom;
    std::string entryPath;
    std::vector<LoadedModule> modules; // entry first, then companions
};

struct LoadError {
    std::string message;
};

class KexiRegistry {
public:
    // Loads the unit whose entry is at `beamPath`. A program's unit leaves
    // out its files' own top levels, which have no module name.
    auto loadUnit(const std::string& beamPath) -> std::vector<LoadError>;

    // A unit made in this process, its chunks in hand rather than read from
    // .beam files: checked and described,
    // not yet compiled, so there is nothing on disk to validate it against.
    auto registerUnit(LoadedUnit unit) -> void;

    auto isLoaded(const std::string& entryAtom) const -> bool;

    auto allLoadedModules() const -> std::vector<const LoadedModule*>;

    auto declarePackage(const kex::module::PackageMetadata& package) -> std::vector<LoadError>;

    auto automaticImportModules() const -> std::vector<const LoadedModule*>;

    auto findReceiverFunctions(const std::string& functionName, const std::string& receiverTypeName)
        const -> std::vector<std::pair<std::string, const KexiReceiverFunction*>>;

    auto getUnit(const std::string& entryAtom) const -> const LoadedUnit*;

    void unloadUnit(const std::string& entryAtom);

    auto lastLoadedEntryAtom() const -> const std::string& {
        return m_lastLoaded;
    }

    auto buildExternalModules() const -> kex::ir::ExternalModules;

    auto buildSemanticInterfaces() const -> kex::semantic::ImportedInterfaces;

    auto generateDisplayRegistration(const LoadedUnit& unit) const -> std::string;

    auto generateCompletionStubs(const LoadedUnit& unit) const -> std::string;

    auto findEntryByShortName(const std::string& shortName) const -> std::string;

private:
    std::unordered_map<std::string, LoadedUnit> m_units; // keyed by entry atom
    std::unordered_map<std::string, kex::module::PackageMetadata> m_packages;
    std::string m_lastLoaded;
};

// Whether the BEAM file at `beamPath` is a unit's entry, which `loadUnit`
// takes: one with a KexI chunk that is not a companion. A runtime module has
// no chunk, and a companion comes with its entry. A built program is one
// unit: `kex_main` the entry, every module it uses a companion.
auto isEntryUnit(const std::string& beamPath) -> bool;

} // namespace kex::beam
