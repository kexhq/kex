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
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace kex::backend {

// The `module` of a Call that names an intrinsic: `range.bounds`, `fail`.
inline constexpr const char* kIntrinsic = "intrinsic";

// A shape of the program's values, with the full names of its type's own
// `showValue`, `compare` and `fromNumber`, or empty ones.
struct ProgramShape {
    const ir::ValueShape* shape;
    std::string show;
    std::string compare;
    std::string fromNumber;
};

struct WholeProgram {
    // Every function by its full name (`kex_fact:factorial`), the one name a
    // Call without a module uses, with its arity.
    std::vector<ir::FunDef> functions;
    std::string main;
    // One where it takes the program's arguments, a list of Strings; else none.
    int mainArity = 0;
    // Whether it may use `Mock.*`: a spec, or with `--allow-mocks`.
    bool allowsMocks = false;
    // Whether it asks for what a reader sees as one character (`graphemes`).
    bool splitsGraphemes = false;
    // Of the values the functions make, by tag and number of fields.
    std::map<std::pair<std::string, int>, ProgramShape> shapes;
    // The function that gives the runtime the types there are, or empty where
    // the program never asks about them.
    std::string layouts;
};

// Whether `op` is `&&` (true), `||` (false) or neither. Working the right side
// out only when it decides is right for Both and Either too.
inline auto connective(ir::Op op) -> std::optional<bool> {
    if (op == ir::Op::And || op == ir::Op::Both) {
        return true;
    }
    return op == ir::Op::Or || op == ir::Op::Either ? std::optional{false} : std::nullopt;
}

class Backend;

// The intrinsics a runtime's source says it defines: a line
// `// intrinsic range.bounds/1` above each.
// Another `marker` says something else of an intrinsic.
auto intrinsicsIn(std::string_view runtimeSource, const std::string& marker = "intrinsic")
    -> std::set<std::string>;

// `range.supported?` as part of an identifier of the runtime's language.
auto intrinsicIdentifier(const std::string& name) -> std::string;

// What a program is compiled with.
struct Library {
    // A function's IR, or null where there is none.
    std::function<const ir::FunDef*(const std::string& module, const std::string& name, int arity)>
        function;
    const std::vector<ir::ValueShape>& shapes;
};

// Gathers what `modules`' main reaches; the first of them is the entry's.
// Throws ir::LowerError for what `backend` lacks.
auto gather(const std::vector<ir::Module>& modules, const Library& library, const Backend& backend)
    -> WholeProgram;

// The record or variant an Op::IsTagged asks for: its tag, and how many fields.
struct Shape {
    std::string tag;
    int fields;
};
auto shapeOf(const ir::Intrinsic& test, const std::string& target) -> Shape;

// `what` cannot be compiled for `target` yet.
[[noreturn]] auto unsupported(const std::string& what, const std::string& target) -> void;

} // namespace kex::backend
