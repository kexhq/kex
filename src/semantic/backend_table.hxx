#pragma once
// What a backend provides (#856): its intrinsic table and its environment
// probes, nothing else. The checker, the folding of `X.module.supports?(&.f)`
// and `kex --features` judge a function by the intrinsics it reaches
// (ModuleFunctionInfo::intrinsics) against one of these. Each backend builds
// its own from its real table: the walker from its `defineIntrinsic`
// registry, BEAM from the exports of the `kex_intrinsic_*` modules it loads.
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace kex::semantic {

struct BackendTable {
    // The backend's name as `Kex.Backend` spells it (`Interpreter`, `Beam`),
    // which the conditions of ModuleFunctionInfo::intrinsics name.
    std::string backend;
    // How a message names it: "the walker", "BEAM".
    std::string spokenName;
    // Each intrinsic, `Category.function`, with the arities it is defined at
    // (none: any arity, as the walker's natives take a list).
    std::unordered_map<std::string, std::set<int>> intrinsics;
    // Defined, but never usable on this backend, and why (the walker's
    // sockets, which answer an UnsupportedBackend error).
    std::unordered_map<std::string, std::string> unavailable;
    // Categories whose intrinsics the environment decides at run time: on
    // BEAM, a `kex_intrinsic_*` module exporting `kex_probe/1`.
    std::unordered_set<std::string> probedCategories;
    // Whether interop calls (`BEAM.lists.reverse`) are this backend's own.
    bool interop = false;
    // Matched against an intrinsic's category without regard to case: BEAM's
    // module names are lower case (`kex_intrinsic_nettls` is `NetTLS`).
    bool caseInsensitiveCategories = false;
};

enum class Availability {
    // Every intrinsic it reaches exists here.
    Supported,
    // Every one exists, and some ask the environment at run time.
    Probed,
    // One does not exist here, or never works here.
    Unsupported,
};

struct Judgement {
    Availability availability = Availability::Supported;
    // For Unsupported: the first intrinsic that cannot run (`NetTLS.connect`,
    // `BEAM.lists.reverse`), and why.
    std::string cause;
    std::string reason;
    // For Probed: each probed intrinsic, as (category, function).
    std::vector<std::pair<std::string, std::string>> probes;
};

// One reached intrinsic, as ModuleFunctionInfo::intrinsics writes it
// (`@Interpreter NetTLS.connect/2`), judged against `table`.
auto judgeIntrinsic(const BackendTable& table, std::string_view entry) -> Judgement;

// Every intrinsic a function reaches, together: unsupported when one is,
// probed when none is but some are probed.
auto judgeReached(const BackendTable& table, const std::vector<std::string>& reached) -> Judgement;

// Several functions' judgements as one (every overload of a name, every
// function of a module).
auto combine(Judgement into, const Judgement& other) -> Judgement;

} // namespace kex::semantic
