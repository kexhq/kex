#include "backend_tables.hxx"

#include "../beam/beam_file.hxx"
#include "../common/well_known.hxx"
#include "runtime_dir.hxx"

#include <filesystem>
#include <map>
#include <memory>
#include <mutex>

namespace kex {

namespace {

constexpr std::string_view kIntrinsicModulePrefix = "kex_intrinsic_";

auto readTable(const std::string& runtimeDir) -> std::unique_ptr<semantic::BackendTable> {
    namespace fs = std::filesystem;
    auto table = std::make_unique<semantic::BackendTable>();
    table->backend = names::kBeamBackend;
    table->spokenName = std::string(names::kBeamSpokenName);
    table->interop = true;
    table->caseInsensitiveCategories = true;
    std::error_code ec;
    bool any = false;
    for (const auto& entry : fs::directory_iterator(runtimeDir, ec)) {
        const auto file = entry.path().filename().string();
        if (!file.starts_with(kIntrinsicModulePrefix) || entry.path().extension() != ".beam") {
            continue;
        }
        const auto category = entry.path().stem().string().substr(kIntrinsicModulePrefix.size());
        try {
            const auto beam = beam::readBeamFile(entry.path().string());
            for (const auto& [function, arity] : beam::readExports(beam)) {
                if (function == "module_info") {
                    continue;
                }
                if (function == "kex_probe" && arity == 1) {
                    table->probedCategories.insert(category);
                    continue;
                }
                table->intrinsics[category + "." + function].insert(arity);
            }
            any = true;
        } catch (const beam::BeamError&) {
            continue;
        }
    }
    return any ? std::move(table) : nullptr;
}

} // namespace

auto beamBackendTable(const std::string& runtimeDir) -> const semantic::BackendTable* {
    static std::mutex lock;
    static std::map<std::string, std::unique_ptr<semantic::BackendTable>> tables;
    if (runtimeDir.empty()) {
        return nullptr;
    }
    const std::lock_guard guard(lock);
    auto found = tables.find(runtimeDir);
    if (found == tables.end()) {
        found = tables.emplace(runtimeDir, readTable(runtimeDir)).first;
    }
    return found->second.get();
}

auto beamBackendTable() -> const semantic::BackendTable* {
    return beamBackendTable(prebuiltRuntimeBeamDir());
}

} // namespace kex
