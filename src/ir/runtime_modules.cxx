#include "runtime_modules.hxx"

#include "../common/backend_tables.hxx"
#include "../common/well_known.hxx"

namespace kex::ir::runtime {

namespace {

constexpr const char* kErlangValues = "kex_io";
constexpr const char* kErlangTests = "kex_test";

const std::string kIntrinsics = names::kIntrinsicRoot + ".";

} // namespace

auto intrinsicModule(const std::string& category) -> std::string {
    return kIntrinsics + category;
}

auto categoryOf(const std::string& module) -> std::optional<std::string> {
    return module.starts_with(kIntrinsics) ? std::optional(module.substr(kIntrinsics.size()))
                                           : std::nullopt;
}

auto erlangModule(const std::string& module) -> std::string {
    if (const auto category = categoryOf(module)) {
        return std::string(kIntrinsicModulePrefix) + *category;
    }
    return module == kValues ? kErlangValues : module == kTests ? kErlangTests : module;
}

auto fromErlangModule(const std::string& module) -> std::string {
    if (module.starts_with(kIntrinsicModulePrefix)) {
        return intrinsicModule(module.substr(kIntrinsicModulePrefix.size()));
    }
    return module == kErlangValues ? kValues : module == kErlangTests ? kTests : module;
}

} // namespace kex::ir::runtime
