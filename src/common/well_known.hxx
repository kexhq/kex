#pragma once

// Names the compiler itself depends on, spelled once. A comparison against
// one of these is a comparison against the language's own vocabulary, not a
// magic string: renaming the runtime prelude module, say, is one edit here.

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace kex::names {

// The runtime module the prelude compiles to; the fallback provider of every
// receiver function a program does not define itself.
inline const std::string kPreludeModule = "kex_prelude";

// The root every Kex module compiles under: `Net.HTTP` is the BEAM module
// `Kex.Net.HTTP`.
inline const std::string kRuntimeRoot = "Kex";
// What the prelude's companion modules are named with: `Kex.Math` holds the
// standard library's `module Math`.
inline const std::string kStdlibModulePrefix = kRuntimeRoot + ".";
inline auto moduleAtom(const std::string& path) -> std::string {
    return kRuntimeRoot + "." + path;
}

// A program's own module named like a standard-library one shadows it
// (src/module/shadowing.hxx): inside the compiler it is the written name with
// this suffix, `Console~program`, so the stdlib's `Console` lives on beside it
// for the stdlib's own code, on the walker and as the BEAM module
// `Kex.Console`. Nothing a program writes can contain it.
inline const std::string kShadowMark = "~program";
inline auto isShadowMarked(std::string_view name) -> bool {
    return name.find(kShadowMark) != std::string_view::npos;
}
// The name as the program wrote it: every mark dropped. For whatever is shown
// to a person (diagnostics, run-time errors).
inline auto unmarked(std::string text) -> std::string {
    for (auto at = text.find(kShadowMark); at != std::string::npos;
         at = text.find(kShadowMark, at)) {
        text.erase(at, kShadowMark.size());
    }
    return text;
}

// The stdlib's exact fraction, `Rational.Rational`, and its complex number,
// `Complex.Complex`: both backends inspect them as `(n/d)` and `(re+imi)`,
// nested in another value too, as their own `inspectValue` does.
inline const std::string kRationalRecord = "Rational.Rational";
inline const std::string kComplexRecord = "Complex.Complex";

// `value.try`: a postfix keyword, not a function, offered after a dot where
// it applies (TypeChecker::memberCompletions).
inline const std::string kTryKeyword = "try";

// `value.is?(T)`: the checker's own receiver call
// (findCompileTimeIntrinsic), offered after a dot on every value.
inline const std::string kTypeTestCall = "is?";

// `Kex.embed("file")`: the file's contents, read while compiling
// (compiled/expand.cxx folds it before checking).
inline const std::string kEmbedFunction = "embed";

// `Kex.BUILD_ARGS`: the build's `--define` settings, which only
// compile-time code may read (kexhq/kex#1059).
inline const std::string kBuildArgsConstant = "BUILD_ARGS";

// The interop root: `BEAM.lists.reverse(xs)` calls Erlang's `lists:reverse`.
inline const std::string kForeignRoot = "BEAM";

// The runtime's own modules: `Kex.Intrinsic.List.reverse(x)` calls
// `kex_intrinsic_list:reverse`, the primitive the prelude wraps.
inline const std::string kIntrinsicRoot = kRuntimeRoot + ".Intrinsic";
inline auto isIntrinsicPath(const std::string& path) -> bool {
    return path.starts_with(kIntrinsicRoot + ".");
}

// `X.module`: the compiler-provided description of a module (#857), a
// `Kex.Module` record of `Kex.FunctionInfo`s. `module` is a keyword, so no
// function can take the name. `supports?(:f)` on it names a function, and
// is the compiler's own form (#856).
inline const std::string kModuleMember = "module";
inline const std::string kModuleRecord = kRuntimeRoot + ".Module";
inline const std::string kFunctionInfoRecord = kRuntimeRoot + ".FunctionInfo";
inline const std::string kSupportsCall = "supports?";
// The backend names `Kex.Intrinsic.Kex.backend()` answers (`Kex.Backend`),
// and the intrinsic itself, which a function branches on to reach one
// backend's intrinsics only.
inline const std::string kInterpreterBackend = "Interpreter";
inline const std::string kBeamBackend = "Beam";
inline const std::string kBackendIntrinsic = kIntrinsicRoot + ".Kex";
inline const std::string kBackendFunction = "backend";
// How a message names each backend.
inline constexpr std::string_view kWalkerSpokenName = "the walker";
inline constexpr std::string_view kBeamSpokenName = "BEAM";

// The reflection record a type is as a value (`String.name`), and the static
// type of a type named where a value goes: `Type<String>`.
inline const std::string kTypeRecord = "Type";
// `value.to(Integer)`: the generic conversion (conversion.kex).
inline const std::string kConversionFunction = "to";

// The credential-bearing networking records the walker renders redacted
// wherever they are inspected, as kex_io:inspect_string does on BEAM.
inline const std::string kURIRecord = "URI.URI";
inline const std::string kURLRecord = "URI.URL";
inline const std::string kHTTPHeadersRecord = "Net.HTTP.Headers";

// The structural collection types' names: `[X]` is `List<X>` and `{K: V}`
// is `Map<K, V>` wherever a type is named.
inline const std::string kListType = "List";
inline const std::string kMapType = "Map";

// The unit type's name: named as a value it is the unit value, not a `Type`.
inline const std::string kVoidType = "Void";
inline const std::string kResultType = "Result";
inline const std::string kOptionalType = "Optional";
// JSON's `null`, a type of the JSON module (src/stdlib/json.kex): an optional
// record field takes it as None (`Type.construct`).
inline const std::string kJSONNullType = "JSON.Null";
// Comparable's `compare` (src/stdlib/comparable.kex) and the Ordering type
// its variants come from. A comparator answers Less when its first argument
// goes first: `sort` with a block orders by it.
inline const std::string kCompareFunction = "compare";
inline const std::string kOrderingType = "Ordering";
inline const std::string kOrderingLess = "Less";
inline const std::string kOrderingEqual = "Equal";
inline const std::string kOrderingGreater = "Greater";
// The hole a type lambda leaves (`make Result<_, E>`, §8.2).
inline const std::string kTypeHole = "_";

// A trait's self type: in its signatures and default bodies, whatever type
// claims the trait.
inline const std::string kThisType = "This";

// Every other type, trait, constructor and module name the compiler decides
// something by. Each one is here so the decisions can be found, and each is
// a step of docs/typechecker-hm-plan.md §7: the syntax's own vocabulary stays
// (§7.2), and the rest should become declarations the stdlib makes.
//
// The syntax's vocabulary: literals, conditions and type sugar.
inline const std::string kBoolType = "Bool";
inline const std::string kStringType = "String";
inline const std::string kCharType = "Char";
// Bytes: opaque, and wrapped on the BEAM so nothing takes them for a String.
inline const std::string kBinaryType = "Binary";
inline const std::string kAtomType = "Atom";
inline const std::string kIntegerType = "Integer";
inline const std::string kFloatType = "Float";
inline const std::string kJustConstructor = "Just";
inline const std::string kNoneConstructor = "None";
inline const std::string kOkConstructor = "Ok";
inline const std::string kErrorConstructor = "Error";
// The type grammar's own forms, spelled as names.
inline const std::string kNeverType = "Never";
inline const std::string kTupleType = "Tuple";
inline const std::string kBlockType = "Block";
inline const std::string kAnyType = "Any";
inline const std::string kUnknownType = "Unknown";
// The numeric tower: §6, and decision 2 of the plan.
inline const std::string kNumberTrait = "Number";
// The trait above `Number` in the hierarchy (src/stdlib/numeric.kex): every
// Number is Numeric, with its operators built in (kexhq/kex#894).
inline const std::string kNumericTrait = "Numeric";
// What lifts a plain number into a `Numeric` type.
inline const std::string kFromNumberFunction = "fromNumber";
inline const std::string kIntAlias = "Int";
inline const std::string kByteType = "Byte";
inline const std::string kFloat32Type = "Float32";
inline const std::string kFloat64Type = "Float64";
// Traits the compiler derives for every type: never a join's target.
inline const std::string kInspectableTrait = "Inspectable";
inline const std::string kEquatableTrait = "Equatable";
// Tuples and lists are Comparable when their elements are (satisfiesTrait).
inline const std::string kComparableTrait = "Comparable";
// Stdlib types the checker still knows by name: each is a special case to
// replace with a declaration (§7.1).
inline const std::string kRangeType = "Range";
inline const std::string kFilePathType = "FilePath";
inline const std::string kServerType = "Server";
inline const std::string kReplyType = "Reply";
// A `serving` slot's kinds and answers (kexhq/kex#1023): an `async slot` that may
// stop declares `Async`, a deferred answer's sender is a `Sender`, and the
// constructors a slot ends with decide what the runtime does.
inline const std::string kAsyncType = "Async";
inline const std::string kSenderType = "Sender";
inline const std::string kAnswerConstructor = "Answer";
inline const std::string kConcludeConstructor = "Conclude";
inline const std::string kDoneConstructor = "Done";
inline const std::string kStopCauseType = "StopCause";
inline const std::string kDelayedType = "Delayed";
inline const std::string kSlotErrorType = "SlotError";
inline const std::string kNewType = "New";
// Module names the checker treats specially.
inline const std::string kPreludeModuleName = "Prelude";
inline const std::string kErlangModule = "Erlang";
inline const std::string kElixirModule = "Elixir";
inline const std::string kGleamModule = "Gleam";

// The BEAM's own: the module of its built-in functions, the one that raises,
// and the reasons it raises with when no clause takes a value.
inline const std::string kErlangBifModule = "erlang";
// OTP's map functions, which a Kex `Map` is backed by.
inline const std::string kErlangMapsModule = "maps";
// Erlang's modules that only keep state: none calls a function it is given,
// and each raises an atom, never a message of Kex's.
inline const std::string kErlangAtomicsModule = "atomics";
inline const std::string kErlangCountersModule = "counters";
inline const std::string kErlangPersistentTermModule = "persistent_term";
inline auto isErlangStateModule(const std::string& module) -> bool {
    return module == kErlangAtomicsModule || module == kErlangCountersModule ||
           module == kErlangPersistentTermModule;
}
// Erlang's bit operators, as the BIFs they are.
inline const std::string kErlangBitAnd = "band";
inline const std::string kErlangBitOr = "bor";
inline const std::string kErlangBitXor = "bxor";
inline const std::string kErlangBitNot = "bnot";
inline const std::string kErlangShiftLeft = "bsl";
inline const std::string kErlangShiftRight = "bsr";
inline const std::string kErlangError = "error";
inline const std::string kFunctionClause = "function_clause";
inline const std::string kCaseClause = "case_clause";

// A program's entry function.
inline const std::string kMainFunction = "main";

// A constant built once keeps its value in `persistent_term` under
// `{kConstantKey, Module, Name, Digest}`; `kConstantUnset` answers a lookup
// before it is built.
inline const std::string kConstantKey = "$kex_constant";
inline const std::string kConstantUnset = "$kex_unset";

// The two Bool values, spelled as constructors in a pattern.
inline const std::string kTrue = "True";
inline const std::string kFalse = "False";

// The name that binds nothing: a `_` parameter, pattern, or loop counter.
inline const std::string kWildcard = "_";
inline auto isWildcard(const std::string& name) -> bool {
    return name == kWildcard;
}

// The atom a caller passes for an argument it leaves out: the callee puts
// its own default in its place on entry, checked and lowered in its own
// scope. A unit compiled apart needs nothing of the default but this.
inline const std::string kDefaultArgument = "$kex_default";

// What every record-declaring module answers a field's declared default
// with, as `__kex_record_default(Tag, Field)`, and its answer for a field
// without one. The runtime's hot-reload migration calls it too.
inline const std::string kRecordDefaultFunction = "__kex_record_default";
inline const std::string kNoRecordDefault = "kex_no_default";

// What a module tells the runtime about its types, as `__kex_registry()`: a
// map from each registry table to its entries there. The runtime asks for it
// the first time a lookup misses (kex_io:lookup/2).
inline const std::string kRegistryFunction = "__kex_registry";

// The trait whose `showValue` makes a value text (interpolation, printing).
inline const std::string kShowableTrait = "Showable";
inline const std::string kShowValueFunction = "showValue";

// A measure (units.kex): `Measure { canonical, value, unit: Unit { factor,
// dimension, symbol } }`. "A measure is its quantity": the
// runtimes' equality compares two by dimension and canonical value, wherever
// they are, as it compares numbers across the numeric tower.
inline const std::string kMeasureRecord = "Measure";
inline const std::string kMeasureCanonical = "canonical";
inline const std::string kMeasureUnit = "unit";
inline const std::string kUnitDimension = "dimension";
// The dimension of a Duration, `Measure<Quantity.Time>` (duration.kex).
inline const std::string kTimeQuantityType = "Quantity.Time";

// The testing DSL (stdlib/test.kex declares them, with no body): runtime
// builtins the walker and `kex_test` implement. The checker decides that a
// bare call is one (a Builtin whose owner is `Kex.Intrinsic.Test.<name>`),
// so a program's own `assert` is its own; both backends read that decision.
enum class TestBuiltin { Describe, It, Skip, Before, After, Assert };
inline constexpr std::array<std::pair<std::string_view, TestBuiltin>, 6> kTestBuiltins{{
    {"describe", TestBuiltin::Describe},
    {"it", TestBuiltin::It},
    {"skip", TestBuiltin::Skip},
    {"before", TestBuiltin::Before},
    {"after", TestBuiltin::After},
    {"assert", TestBuiltin::Assert},
}};
inline const std::string kTestIntrinsics = kIntrinsicRoot + ".Test";
inline auto testBuiltinNamed(std::string_view name) -> std::optional<TestBuiltin> {
    for (const auto& [spelling, builtin] : kTestBuiltins) {
        if (spelling == name) {
            return builtin;
        }
    }
    return std::nullopt;
}
inline auto testBuiltinName(TestBuiltin builtin) -> std::string_view {
    for (const auto& [spelling, entry] : kTestBuiltins) {
        if (entry == builtin) {
            return spelling;
        }
    }
    return {};
}
// The intrinsic a decided call names (`Kex.Intrinsic.Test.assert`), and back.
inline auto testIntrinsicPath(TestBuiltin builtin) -> std::string {
    return kTestIntrinsics + "." + std::string(testBuiltinName(builtin));
}
inline auto testBuiltinOf(const std::string& owner) -> std::optional<TestBuiltin> {
    if (!owner.starts_with(kTestIntrinsics + ".")) {
        return std::nullopt;
    }
    return testBuiltinNamed(std::string_view(owner).substr(kTestIntrinsics.size() + 1));
}

} // namespace kex::names
