#pragma once

#include "../beam/kexi_registry.hxx"
#include "../ir/emit_core.hxx"
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kex::cache {

// The functions of a unit the units above it may inline, encoded
// (ir::encodeFunctionTable), by module; a module with none is left out.
using InlinableTables = std::map<std::string, std::vector<uint8_t>>;

// The interface is needed by later units before erlc has assembled a BEAM.
// Core is kept beside it so a cache hit can skip checking and lowering.
struct CachedSeparateUnit {
    beam::LoadedUnit interface;
    InlinableTables inlinable;
    std::vector<ir::EmitResult> modules;
    // Each module's KexI, as `kex -c` attaches it (parallel to `modules`).
    std::vector<beam::KexiChunk> attachChunks;
};

class SeparateUnitCache {
public:
    struct Source {
        std::string path;
        std::string_view text;
    };

    explicit SeparateUnitCache(std::filesystem::path root);

    // One digest of everything `unit` says of itself, computed once per unit
    // and fed to the keys of the units above it: what they may inline of it
    // too, since they hold copies.
    static auto interfaceDigest(const beam::LoadedUnit& unit, const InlinableTables& inlinable)
        -> std::string;
    // A unit's key: its sources and the interface digests of the units it
    // is checked against.
    static auto keyFor(
        const std::string& toolchain,
        const std::string& runtimeStamp,
        std::vector<Source> sources,
        const std::vector<std::string>& dependencyDigests) -> std::string;
    auto load(const std::string& key) const -> std::optional<CachedSeparateUnit>;
    auto store(const std::string& key, const CachedSeparateUnit& unit) const -> void;

private:
    static auto digest(const std::string& bytes) -> std::string;
    auto pathFor(const std::string& key) const -> std::filesystem::path;

    std::filesystem::path m_root;
};

} // namespace kex::cache
