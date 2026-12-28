#pragma once
// A program as the backends that do not run on BEAM take it (docs of the
// work: kexhq/kex#1659): one set of functions, the entry's and every library
// function it reaches, in the lowering IR.
//
// What lowering still writes for the BEAM is made neutral here, and only here,
// until the IR has an operation for it (kexhq/kex#1658): a call of a function of
// the program becomes one by its full name with no module, and every other call
// one of an intrinsic (kIntrinsic), which the backend's runtime has or the
// program is refused.
#include "../ir/ir.hxx"

#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kex::backend {

// The `module` of a Call that names an intrinsic: `range.bounds`, `fail`.
inline constexpr const char* kIntrinsic = "intrinsic";

struct WholeProgram {
    // Every function by its full name (`kex_fact:factorial`), the one name a
    // Call without a module uses, with its arity.
    std::vector<ir::FunDef> functions;
    std::string main;
};

// Whether `op` is `&&` (true), `||` (false) or neither. Working the right side
// out only when it decides is right for Both and Either too.
inline auto connective(ir::Op op) -> std::optional<bool> {
    if (op == ir::Op::And || op == ir::Op::Both) {
        return true;
    }
    return op == ir::Op::Or || op == ir::Op::Either ? std::optional{false} : std::nullopt;
}

// What a backend has: its name for messages, and the intrinsics its runtime
// defines, as `name/arity`.
struct Target {
    std::string name;
    std::set<std::string> intrinsics;
};

// The intrinsics a runtime's source says it defines: a line
// `// intrinsic range.bounds/1` above each.
auto intrinsicsIn(std::string_view runtimeSource) -> std::set<std::string>;

// `range.supported?` as part of an identifier of the runtime's language.
auto intrinsicIdentifier(const std::string& name) -> std::string;

// A library function's IR, or null where there is none.
using LibraryFunctions =
    std::function<const ir::FunDef*(const std::string& module, const std::string& name, int arity)>;

// Gathers what `modules`' main reaches; the first of them is the entry's.
// Throws ir::LowerError for what `target` lacks.
auto gather(
    const std::vector<ir::Module>& modules, const LibraryFunctions& library, const Target& target)
    -> WholeProgram;

// The record or variant an Op::IsTagged asks for: its tag, and how many fields.
struct Shape {
    std::string tag;
    int fields;
};
auto shapeOf(const ir::Intrinsic& test, const std::string& target) -> Shape;

// `what` cannot be compiled for `target` yet.
[[noreturn]] auto unsupported(const std::string& what, const std::string& target) -> void;

// The files a backend writes: a name and its text.
using Files = std::vector<std::pair<std::string, std::string>>;

auto javaScriptTarget() -> const Target&;
auto emitJavaScript(const WholeProgram& program, const std::string& stem) -> Files;
auto llvmTarget() -> const Target&;
auto emitLlvm(const WholeProgram& program, const std::string& stem) -> Files;

} // namespace kex::backend
