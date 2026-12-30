#pragma once

#include "../ast/ast.hxx"
#include "environment.hxx"
#include "scheduler.hxx"
#include "value.hxx"
#include "../semantic/traits.hxx"
#include "../hir/hir.hxx"
#include "../semantic/types.hxx"
#include "../hir/compile_time.hxx"
#include "../common/well_known.hxx"
#include "../semantic/backend_table.hxx"
#include <chrono>
#include <deque>
#include <memory>
#include <optional>
#include <stdexcept>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kex::interpreter {

// A `return` unwinding to the call it leaves. `frame` is that call's flag
// (Environment::returnFrame): a function catches only its own, and a block
// passes one through while its call is still running. Null means the nearest
// function, for returns with no call around them (a rescue's inline return,
// a top-level block).
class ReturnException : public std::exception {
public:
    explicit ReturnException(ValuePtr value, std::shared_ptr<bool> frame = nullptr)
        : m_value(std::move(value)), m_frame(std::move(frame)) {}
    auto value() const -> ValuePtr {
        return m_value;
    }
    // Whether the call at `frame` should take this return.
    auto targets(const std::shared_ptr<bool>& frame) const -> bool {
        return !m_frame || m_frame == frame;
    }
    // Whether it is on its way to a call that is still running, so a block
    // must let it pass rather than take it as its own value.
    auto passesThroughBlock() const -> bool {
        return m_frame && *m_frame;
    }

private:
    ValuePtr m_value;
    std::shared_ptr<bool> m_frame;
};

class BreakException : public std::exception {};
class NextException : public std::exception {};

class TryException : public std::exception {
public:
    explicit TryException(ValuePtr error) : m_error(std::move(error)) {}
    auto error() const -> ValuePtr {
        return m_error;
    }

private:
    ValuePtr m_error;
};

// A `.try` that failed in a constant of a `compiled do` block, which has nobody
// to hand the failure to.
class ConstantFailure : public std::runtime_error {
public:
    ConstantFailure(const std::string& name, const std::string& error, SourceLocation where)
        : std::runtime_error("the `.try` in `" + name + "` failed: " + error),
          m_name(name),
          m_error(error),
          m_where(where) {}
    auto name() const -> const std::string& {
        return m_name;
    }
    auto error() const -> const std::string& {
        return m_error;
    }
    auto where() const -> const SourceLocation& {
        return m_where;
    }

private:
    std::string m_name;
    std::string m_error;
    SourceLocation m_where;
};

// A fault the program ran into, saying where: `file:line:col: runtime error:
// <message>`. One raised inside the stdlib names no place (`runtime error:
// <message>`): a stdlib path tells the program nothing. Like a library
// function's fault (`Math.sqrt: undefined result (NaN)`), it is given the
// place of the call in the program that led to it (Evaluator::locatedFault).
class RuntimeError : public ProgramError {
public:
    RuntimeError(const std::string& msg, SourceLocation loc);
    // Whether the text names a place in the program.
    auto located() const -> bool {
        return m_located;
    }

private:
    RuntimeError(const std::string& msg, SourceLocation loc, bool located);
    bool m_located;
};

class EvaluationTimeout : public ProgramError {
public:
    EvaluationTimeout() : ProgramError("compile-time evaluation timed out") {}
};

// Code run by `Evaluator.run` went past one of its EvaluatorOptions: a step
// or depth limit, or a built-in its `allow` list leaves out; or it called
// `die`, which ends the evaluation rather than the program running it. Not a
// RuntimeError, so the evaluated code cannot `rescue` its way past one; it
// ends the whole evaluation, which `Evaluator.run` reports as the Error of
// its kind (EvaluationError, kexhq/kex#1600).
class SandboxViolation : public ProgramError {
public:
    enum class Kind { StepLimit, DepthLimit, NotAllowed, Died };
    SandboxViolation(Kind kind, const std::string& message, int64_t limit = 0)
        : ProgramError(message), m_kind(kind), m_limit(limit) {}
    auto kind() const -> Kind {
        return m_kind;
    }
    // The limit passed, for StepLimit and DepthLimit.
    auto limit() const -> int64_t {
        return m_limit;
    }

private:
    Kind m_kind;
    int64_t m_limit;
};

// Compile-time code (a `compiled do` block, a collapse, a tag validator)
// called a built-in that reaches outside the program: a file, the
// environment, the clock, a process, the network or the terminal.
// Compile-time code is pure (docs/compiled-eval.md, kexhq/kex#878), so the
// call is refused before it runs. Like a sandbox limit, the code cannot
// `rescue` it. It takes the place of the innermost call the program wrote
// that it passes on the way out (Evaluator::eval).
class CompileTimeEffect : public ProgramError {
public:
    explicit CompileTimeEffect(std::string call);
    CompileTimeEffect(std::string call, SourceLocation where);
    // The built-in refused, as the program names it (`FS.File.write`).
    auto call() const -> const std::string& {
        return m_call;
    }
    // The call in the program that led to it, once known.
    auto where() const -> const std::optional<SourceLocation>& {
        return m_where;
    }

private:
    std::string m_call;
    std::optional<SourceLocation> m_where;
};

// A process ending itself (`self.kill(reason)`, or a termination
// refused during compile-time evaluation). BEAM's `exit`, which `rescue` does
// not take, so neither does the walker.
class ProcessExit : public ProgramError {
public:
    using ProgramError::ProgramError;
};

// What `Evaluator.run` lets the code it evaluates do (EvaluatorOptions).
struct SandboxLimits {
    int64_t maxSteps = 1'000'000; // expressions evaluated, in total
    int64_t maxDepth = 256;       // nested function calls
    // Built-in categories that reach outside the program (FS, Net, IO,
    // Process, ...) the code may call; pure ones are always available. `Net`
    // also allows `NetHTTP`, `NetDNS` and the other `Net*`; case is ignored,
    // so `ENV` names `Env`.
    std::vector<std::string> allow;
    auto allows(const std::string& category) const -> bool;
};

// `kex --eval-etf`: `Evaluator.run` and `runExpression` for a BEAM program
// (runtime/src/kex_intrinsic_evaluator.erl), which has no evaluator of its
// own. The request is an ETF map (source, expression, allow, maxSteps,
// maxDepth, marker), read as one frame from standard input (readStdinFrame).
// What the evaluated code prints goes to standard output; after it come the
// request's `marker`, four bytes of big-endian size, and the `Ok(value)` or
// `Error(message)` the walker would answer, as ETF in the value representation
// BEAM programs use. Nothing passes through a file: a request in a shared
// temporary directory could be replaced by another user (kexhq/kex#1247).
auto runEvaluatorRequest() -> int;

class Evaluator {
    // Scheduler needs direct access to eval/evalBody/matchPattern/
    // pushEnv/popEnv/m_env to run process bodies and implement
    // blockingReceive's clause matching — see scheduler.cxx. Tightly
    // coupled by design, not worth a larger public surface just to
    // avoid friendship.
    friend class Scheduler;

public:
    // Every module loaded at run time (the prelude's own loads included) is
    // checked as its own unit against `interfaces` before it runs, and its
    // answers are read like the entry program's. By default the
    // prelude's, from the prebuilt runtime; null where those interfaces are
    // themselves being built.
    Evaluator();
    explicit Evaluator(const semantic::ImportedInterfaces* interfaces);
    // Only the native intrinsics registered, no prelude: what
    // walkerBackendTable reads.
    struct IntrinsicsOnly {};
    explicit Evaluator(IntrinsicsOnly);
    // The walker's intrinsic table, as the checker, `X.module` and
    // `kex --features` judge a function against (#856): every intrinsic
    // this build defines, and those it defines but cannot run here.
    auto backendTable() const -> semantic::BackendTable;
    static auto walkerBackendTable() -> const semantic::BackendTable&;

    auto execute(const ast::Program& program) -> ValuePtr;
    // Loads source declarations without executing an explicit main, then
    // invokes one function under a cooperative wall-clock deadline. Used by
    // compile-time tagged-literal validators; no result is spliced into code.
    auto evaluateFunction(
        const ast::Program& program,
        const std::string& name,
        std::vector<ValuePtr> args,
        std::chrono::milliseconds timeout) -> ValuePtr;
    // Another call, into the program an earlier evaluateFunction on this
    // evaluator loaded, without loading it again: every tagged literal of a
    // program has its validator called in the same one.
    auto evaluateLoadedFunction(
        const std::string& name, std::vector<ValuePtr> args, std::chrono::milliseconds timeout)
        -> ValuePtr;
    // Loads `program`'s declarations ONCE under the same cooperative deadline
    // and termination guard as evaluateFunction, then forces each named
    // binding and returns its value. That is how src/compiled/ evaluates
    // `compiled do` constants without running the program's `main`.
    //
    // "Forces" because a parameterless `let MAX = 3` is a BINDING, but the AST
    // encodes it as a zero-parameter FunctionDef and the evaluator binds the
    // name to a function value — so the value only materialises once that is
    // invoked. Loading once lets a later constant reference an earlier one.
    // A name that cannot be forced yields a null entry rather than throwing,
    // so the caller can report which one.
    // A `let %name(...)` executed during compile-time evaluation. Recorded
    // rather than acted on: the expansion pass turns each into a real
    // declaration. `bindings` is the compile-time scope at the moment it ran —
    // the loop variables a generated body closes over, which must be baked in
    // as literals since they do not exist at runtime.
    struct GeneratedDeclaration {
        std::string name;
        ast::GeneratedTemplate function;
        std::unordered_map<std::string, ValuePtr> bindings;
        SourceLocation location;
        // Declarations produced by driver loops in a generated `make`'s own
        // body — `make %v do OPS.each do |op| let %op ... end end end`. They
        // are captured here rather than at top level because they belong INSIDE
        // this make, and because they only exist once its loop variable does.
        std::vector<GeneratedDeclaration> nested;
        // The value of each type splice in a generated function's signature,
        // in ast::forEachSignatureTypeSplice's order: expansion turns each into
        // the type it names.
        std::vector<ValuePtr> typeSplices;
    };
    auto generatedDeclarations() const -> const std::vector<GeneratedDeclaration>& {
        return m_generatedDeclarations;
    }

    // Declared field order of every record this Evaluator knows, the prelude's
    // included, keyed by both the bare and the module-scoped name.
    //
    // A RecordValue stores its fields in an unordered_map, which loses the
    // order — and on BEAM a record IS a tuple, so field order is the ABI. Any
    // code turning a record value back into source (src/compiled/) has to
    // recover the declared order from here rather than invent one.
    auto recordFieldOrder() const -> std::unordered_map<std::string, std::vector<std::string>>;

    // The module that declared each sum type the program knows, by the
    // type's bare name — the name its values carry as their `parentType`.
    // Prelude types are not here. Code writing a value back as source for
    // another module (src/compiled/) qualifies its constructors with this,
    // so that `Characters` reads `Harmat.Column.Characters` where Harmat.Column
    // is not imported.
    auto typeModules() const -> const std::unordered_map<std::string, std::string>& {
        return m_typeModules;
    }

    // The fields of the record type `typeName` in declaration order, empty
    // when it declares none here: the order a record has on BEAM.
    auto recordFieldNames(const std::string& typeName) const -> std::vector<std::string> {
        std::vector<std::string> names;
        if (const auto def = m_recordDefs.find(typeName);
            def != m_recordDefs.end() && def->second) {
            for (const auto& field : def->second->fields) {
                names.push_back(field.name);
            }
        }
        return names;
    }

    // Puts this evaluator under `limits` from now on. Called once its prelude
    // is loaded, so only the code it is then asked to run is limited.
    auto setSandbox(SandboxLimits limits) -> void;

    auto evaluateConstants(
        const ast::Program& program,
        const std::vector<std::string>& names,
        std::chrono::milliseconds timeout) -> std::vector<ValuePtr>;
    // Same sandbox, but for arbitrary expressions rather than named bindings:
    // loads `program`'s declarations once, then evaluates each expression in
    // the global scope. Used by `compiled` chain collapse, which has to
    // evaluate a call chain written at a use site, not a declaration.
    //
    // An expression that FAILS yields a null entry instead of aborting the
    // run: collapse is an optimization and falls back to building the value at
    // runtime, so an expression that turns out not to be compile-time
    // evaluable is an ordinary outcome, not an error. A timeout still
    // propagates — that is the sandbox's budget for the whole program, not one
    // expression's problem.
    // One expression to evaluate, plus the free names it is allowed to carry
    // without knowing. Each is bound to a PlaceholderValue whose `index` is
    // its position in `placeholders`, so the caller can map a placeholder that
    // survives into the result back to the expression it stands for.
    struct ExpressionRequest {
        const ast::Expr* expr = nullptr;
        std::vector<std::string> placeholders;
    };
    // `reasons`, when given, receives one entry per request: empty if the
    // expression evaluated, otherwise the exception's message. Callers use it
    // to explain WHY a collapse did not happen — the interesting half, since a
    // program that fails to collapse still runs and prints the right answer.
    auto evaluateExpressions(
        const ast::Program& program,
        const std::vector<ExpressionRequest>& requests,
        std::chrono::milliseconds timeout,
        std::vector<std::string>* reasons = nullptr) -> std::vector<ValuePtr>;
    // More requests against the program an earlier evaluateExpressions on
    // this evaluator loaded, without loading it again: what a collapse's
    // second round asks, of a program the first round already ran.
    auto evaluateMoreExpressions(
        const std::vector<ExpressionRequest>& requests,
        std::chrono::milliseconds timeout,
        std::vector<std::string>* reasons = nullptr) -> std::vector<ValuePtr>;
    // Parse the sources selected by src/stdlib/prelude.kex (MainBlocks dropped)
    // once into a shared AST and
    // execute its declarations on this Evaluator, so the Kex-written stdlib
    // shadows the native builtins. No-op if no configured or embedded prelude
    // source root is available. Idempotent per Evaluator instance.
    auto loadPrelude() -> void;
    // Drops the functions `program`, a REPL input run earlier, defined, before
    // the input that replaces it runs.
    auto forgetFunctions(const ast::Program& program) -> void;
    auto setReplMode(bool enabled) -> void;
    auto output() const -> const std::string&;
    // Script arguments (everything after the script path on the command
    // line), exposed to Kex code via Args.all/Args.get/Args.count.
    auto setArgs(std::vector<std::string> args) -> void;
    auto setModuleRoots(std::vector<std::string> roots) -> void;
    // Mock.* is test-only: a mock lets one part of a program lie to another
    // about the filesystem, environment, platform, network or console
    // (issue #144), so the intrinsics refuse to run unless the runtime is
    // executing a spec suite (a *.spec.kex entry), an interactive REPL, or a
    // run the user explicitly opted into with --allow-mocks. Defaults to
    // denied.
    auto setMocksAllowed(bool allowed) -> void;

    // Every mock's state, captured so a test can be given it back at the end
    // of its `it` block. Mock state is global and lives until cleared, which
    // is what made a forgotten `Mock.FS.clear()` leak into the next test and
    // kept specs from running in parallel (kexhq/kex#143).
    struct MockState {
        std::unordered_map<std::string, std::string> files;
        std::unordered_set<std::string> dirs;
        ValuePtr fileReader;
        bool io = false;
        std::string ioOutput;
        std::deque<std::string> ioInput;
        std::unordered_map<std::string, std::string> env;
        std::unordered_set<std::string> envUnset;
    };
    auto captureMocks() const -> MockState {
        return MockState{m_mockFiles,    m_mockDirs,         m_mockFileReader, m_mockIO,
                         m_mockIOOutput, m_mockIOInputLines, m_mockEnv,        m_mockEnvUnset};
    }
    auto restoreMocks(MockState saved) -> void {
        m_mockFiles = std::move(saved.files);
        m_mockDirs = std::move(saved.dirs);
        m_mockFileReader = std::move(saved.fileReader);
        m_mockIO = saved.io;
        m_mockIOOutput = std::move(saved.ioOutput);
        m_mockIOInputLines = std::move(saved.ioInput);
        m_mockEnv = std::move(saved.env);
        m_mockEnvUnset = std::move(saved.envUnset);
        rebuildEnvMap();
    }

private:
    // Top-level
    auto execTopLevel(const ast::TopLevelItem& item) -> void;
    auto execModule(const ast::ModuleDef& mod, const std::string& parentModule = "") -> void;
    // `enclosingModule` is the module a definition lexically sits in. For a
    // module-level function it equals `typeScope`; for a `make` body function it
    // is the only record of the module, since `typeScope` names the receiver
    // type. Functions need it to reach their module's `private do` helpers.
    auto execFunctionDef(
        const ast::FunctionDef& def,
        const std::string& typeScope = "",
        bool hasImplicitReceiver = false,
        const std::string& enclosingModule = "") -> void;
    auto execMakeDef(const ast::MakeDef& def, const std::string& enclosingModule = "") -> void;
    // One member of the make target — called once per name so a union target
    // (`make Float | Integer`) registers the block under each.
    auto execMakeDefFor(
        const ast::MakeDef& def, const std::string& typeName, const std::string& enclosingModule)
        -> void;
    auto execTypeDef(const ast::TypeDef& def, const std::string& moduleScope = "") -> void;
    auto execRecordDef(const ast::RecordDef& def, const std::string& moduleScope = "") -> void;
    auto execTraitDef(const ast::TraitDef& def, const std::string& moduleScope) -> void;
    auto traitIdentityOf(
        const std::string& written, const std::string& scope, bool lastResort = false) const
        -> std::string;
    auto execCompiledBlock(const ast::CompiledBlock& block, const std::string& moduleScope = "")
        -> void;
    auto execVisibilityBlock(
        const ast::VisibilityBlock& block,
        const std::string& typeScope = "",
        bool hasImplicitReceiver = false,
        const std::string& enclosingModule = "") -> void;
    auto execUsingBlock(const ast::UsingBlock& block, const std::string& moduleScope = "") -> void;
    auto execMainBlock(const ast::MainBlock& block) -> ValuePtr;
    auto ensureModuleLoaded(
        const std::string& moduleName, SourceLocation loc, const std::string& currentModule = "")
        -> std::string;
    // Resolves a bare namespace segment (`Set` in `Set.from(…)`) to its
    // qualified module (`Data.Set`) when a `using` brought it into scope
    // unqualified. Mirrors TypeChecker::resolveModulePath (kexhq/kex#229) —
    // see that function's comment for the precedence rules.
    auto resolveNamespaceAlias(const std::string& name, SourceLocation loc)
        -> std::optional<std::string>;
    // The module a `using` brought in under the bare `name` (its last
    // segment, or a child of an imported module), for a receiver that also
    // names an imported constructor. Of several, the one whose function the
    // checker selected for `call`.
    auto usingModuleNamed(const std::string& name, const ast::Expr& call)
        -> std::optional<std::string>;
    auto resolvePendingExports() -> void;
    auto resolvePendingUsings() -> void;
    // Records the modules `program` declares, nested ones included, before
    // any of them runs.
    auto noteDeclaredModules(const ast::Program& program) -> void;
    // `program` is loaded first, unless it is null: already loaded.
    auto runCompileTime(
        const ast::Program* program,
        std::chrono::milliseconds timeout,
        const std::function<void()>& produce) -> void;
    auto evaluateRequests(
        const ast::Program* program,
        const std::vector<ExpressionRequest>& requests,
        std::chrono::milliseconds timeout,
        std::vector<std::string>* reasons) -> std::vector<ValuePtr>;
    auto defineImported(
        const std::string& bindingName,
        const std::string& logicalName,
        const std::string& sourceModule,
        bool explicitImport,
        const std::string& moduleScope,
        ValuePtr value,
        SourceLocation loc) -> void;

    // Expressions
    auto eval(const ast::Expr& expr) -> ValuePtr;
    // `expr` itself, which eval wraps.
    auto evalNode(const ast::Expr& expr) -> ValuePtr;
    auto evalBody(const std::vector<ast::ExprPtr>& body) -> ValuePtr;
    // +body+ in a scope of its own, popped however it leaves: a `let` made
    // there ends with it, and may shadow an outer name without replacing it
    // (kexhq/kex#999). `if`/`elif`/`else`, `trying` and a `receive` timeout.
    auto evalScopedBody(const std::vector<ast::ExprPtr>& body) -> ValuePtr;
    auto evalScoped(const ast::Expr& expr) -> ValuePtr;

    // Binary/unary ops
    auto evalBinaryOp(TokenType op, const ValuePtr& left, const ValuePtr& right, SourceLocation loc)
        -> ValuePtr;
    auto evalUnaryOp(TokenType op, const ValuePtr& operand, SourceLocation loc) -> ValuePtr;

    // Function calling
    using NamedArgs = std::vector<std::pair<std::string, ValuePtr>>;
    auto callFunction(
        const std::string& name,
        std::vector<ValuePtr> args,
        NamedArgs namedArgs,
        SourceLocation loc) -> ValuePtr;
    // Applies a `~name(...)` capture once its bound args are known, or —
    // when that is still fewer than `arity` calls for (-1: unknown arity,
    // always applies) — hands back ANOTHER partial value that closes over
    // them and recurses here on its own next call. `~add3(a)` called via a
    // plain `x(2)` needs this to eventually hand back a value still waiting
    // on a third argument, not run add3 with one short.
    auto makeCurriedCall(
        std::string fnName,
        int arity,
        bool isOp,
        bool isUnaryOp,
        TokenType opToken,
        std::vector<ValuePtr> boundArgs) -> ValuePtr;
    auto checkDeadline() const -> void;
    auto findNamedClause(
        const std::string& functionName,
        const NamedArgs& namedArgs,
        std::optional<std::size_t> positionalCount = std::nullopt) const
        -> const ast::FunctionClause*;
    // Whether `clause` declares every label and, with `checkTypes`, the value
    // is of the type it annotates the labelled parameter with.
    auto namedArgsTypeFit(
        const ast::FunctionClause& clause, const NamedArgs& namedArgs, bool checkTypes) const
        -> bool;
    // The first label no clause of `functionName` declares, if any.
    auto unknownNamedArgument(const std::string& functionName, const NamedArgs& namedArgs) const
        -> std::optional<std::string>;
    // A module defining a same-named function whose clause does accept the
    // labels — the `using` a call site is missing.
    auto
    moduleSupplyingNamedClause(const std::string& functionName, const NamedArgs& namedArgs) const
        -> std::optional<std::string>;
    auto
    receiverArgumentOffset(const std::string& functionName, const std::vector<ValuePtr>& args) const
        -> size_t;
    // True when `lookupName` names source-defined clauses (bound to `value`)
    // of which none takes `count` arguments.
    auto rejectsArity(const std::string& lookupName, const ValuePtr& value, size_t count) const
        -> bool;
    auto typeValueOwnerOf(const ValuePtr& value, const std::string& function) const -> std::string;
    auto resolveFunctionName(
        const ValuePtr& receiver,
        const std::string& function,
        const std::vector<ValuePtr>* args = nullptr) const -> std::string;
    auto registerRuntimeSignature(
        const ast::TypeAnnotation& annotation, const std::string& scope, bool implicitReceiver)
        -> void;
    // What the checker says a value of the written type has to be, or null for
    // code it did not check (semantic::ValueTest). `This` is left to the type
    // of the receiver the function was called on.
    auto valueTestOf(const ast::TypeExpr& type) const -> semantic::ValueTestPtr;
    // Whether `value` passes `test`: of a list, a map or an Optional its form
    // alone, or each value in it too when `whole`. `around` holds the enclosing
    // tests by label.
    auto passes(
        const ValuePtr& value,
        const semantic::ValueTest& test,
        bool whole,
        std::unordered_map<std::string, const semantic::ValueTest*>& around) const -> bool;
    auto passes(const ValuePtr& value, const semantic::ValueTest& test, bool whole) const -> bool;
    // runtimeTypeMatches of a type as it is spelled, for code no checker read.
    auto matchesWrittenType(const ValuePtr& value, const ast::TypeExpr& type) const -> bool;
    auto runtimeTypeMatches(const ValuePtr& value, const ast::TypeExpr& type) const -> bool;
    // A value that is no Range against a range pattern: whether it lies
    // within the pattern's literal bounds, both included, `_` leaving a side
    // open (`1..5 =>` on an Integer, kexhq/kex#880).
    auto valueWithinBounds(const ValuePtr& value, const ast::RangePattern& range) const -> bool;
    // runtimeTypeMatches, holding every element of a list, map, tuple or
    // Optional to its own type too: what a type pattern tests.
    auto valueHasType(const ValuePtr& value, const ast::TypeExpr& type) const -> bool;
    auto resolveRecordTypeName(const std::string& name) const -> std::string;

    std::unordered_map<std::string, std::vector<std::string>> m_traitFunctions;
    // What each trait builds on (`require:`), as written, with the module it
    // is written in: resolved when asked, once every trait is known.
    std::unordered_map<std::string, std::pair<std::string, std::vector<std::string>>>
        m_traitRequires;
    // `trait` and every trait it builds on, directly or not, each once.
    auto traitWithRequired(const std::string& trait) const -> std::vector<std::string>;
    std::unordered_map<std::string, ValuePtr> m_functionValues;

    // Pattern matching
    auto matchPattern(const ast::Pattern& pattern, const ValuePtr& value, bool isMutable = false)
        -> bool;
    // Binds a `let`/`var` pattern against an already-evaluated value, with
    // the same per-shape semantics for both — `var` only marks the bindings
    // mutable (kexhq/kex#602).
    auto bindPattern(
        const ast::Pattern& pattern, const ValuePtr& value, SourceLocation loc, bool isMutable)
        -> void;

    // Try/rescue support
    static auto tryFailureResult(const ValuePtr& failure) -> ValuePtr;
    // A successful result of a body whose failing `.try` made it `T?` or
    // `T or! E`: `Just(value)` or `Ok(value)`, as `wrapper` says.
    static auto wrappedSuccess(const std::string& wrapper, ValuePtr value) -> ValuePtr;
    auto evalRescue(const ast::RescueBlock& rescue, const ValuePtr& error, SourceLocation loc)
        -> ValuePtr;

    // A runtime fault (division by zero, a Float overflow or NaN, a failed
    // match, ...) is rescued like a `.try` failure by `trying` and by a
    // function's `rescue` (#704), as BEAM rescues an Erlang `error`. The
    // reason is the fault's message as a String, the text an unhandled one
    // prints after `Error:`. A step or depth limit and a timeout end the
    // evaluation instead: rescuing them would let code run past its limits.
    // A process ending itself (ProcessExit) is not a fault either.
    struct FaultScope {
        std::shared_ptr<Environment> env;
        size_t importScopes = 0;
        size_t usingModules = 0;
        size_t typeFrames = 0;
        std::string module;
    };
    auto faultScope() const -> FaultScope;
    static auto rescuableFault(const ProgramError& fault) -> bool;
    // `fault` with the location of `expr` when it names no place yet and `expr`
    // is a call the program wrote (not the stdlib): nothing otherwise.
    auto locatedFault(const ProgramError& fault, const ast::Expr& expr) const
        -> std::optional<RuntimeError>;
    // `capture`, a function value, placing its call's faults at `expr`.
    auto locatedCapture(ValuePtr capture, const ast::Expr& expr) -> ValuePtr;
    // Whether `expr` is a call the program wrote, in its own source rather
    // than the stdlib's: what a fault or a CompileTimeEffect is placed at.
    // A call the checker decided as `__letterSelf.f(__letterArg1, ...)`
    // (`decided`), run with those names bound to `args` and `block`,
    // evaluated in order: `T.combine(a, b)` through `T is Monoid`
    // (kexhq/kex#907), and a plain `f(x, a)` reached through `x`
    // (kexhq/kex#1588).
    auto evalLetterReceiverCall(
        const ast::Expr& decided,
        const std::vector<ast::ExprPtr>& args,
        const std::optional<ast::ExprPtr>& block) -> ValuePtr;
    auto writtenCall(const ast::Expr& expr) const -> bool;
    // The rescued fault's reason, with the scopes the fault unwound past put
    // back as they were where it was rescued.
    auto rescuedFault(const ProgramError& fault, const FaultScope& scope) -> ValuePtr;

    // `let NAME = expr` at top level registers NAME as a zero-arg function
    // (constant) — auto-call it on lookup so `NAME` reads as its value, not
    // as the function itself. Shared by both Identifier (lowercase) and
    // UpperIdentifier (ALL_CAPS constants like `let MAX = 10`) lookup.
    // Whether a declared function is of a module that is neither the running
    // one nor around it: here through a `using`.
    auto isOtherModules(const FunctionValue& function) const -> bool;
    auto autoCallZeroArgConstant(
        const std::string& name, const ValuePtr& val, const ast::Expr* reference = nullptr)
        -> ValuePtr;

    // Built-in functions — orchestrator defined in evaluator.cxx, domains
    // implemented in src/interpreter/stdlib/*.cxx (same access as before,
    // just split out of the core evaluator file by domain).
    auto defineIntrinsic(const std::string& name, NativeFunc fn) -> void;
    auto defineIntrinsic(const std::string& name, const ValuePtr& value) -> void;
    auto defineModule(const std::string& name) -> void;
    auto definePublic(const std::string& name, NativeFunc fn) -> void;
    auto defineDual(const std::string& name, NativeFunc fn) -> void;
    // An intrinsic this build defines but cannot run here, and why: a call
    // answers an error, and `X.module` counts a function reaching it as
    // unsupported (#856). The probe the issue describes, for the walker.
    auto markUnavailable(const std::string& name, std::string reason) -> void;
    // `X.module`: the `Kex.Module` record, judged against this walker's table.
    auto moduleInfoValue(const semantic::ModuleInfo& info) const -> ValuePtr;
    // `info.supports?(:f)`: whether `f` is none of the module's unsupported.
    static auto moduleSupports(const ValuePtr& info, const std::string& name) -> ValuePtr;
    std::unordered_map<std::string, std::string> m_unavailableIntrinsics;
    // `fn`, refused in compile-time code (CompileTimeEffect) and by an
    // `Evaluator.run` sandbox that does not allow it when `name` is a
    // built-in that reaches outside the program.
    auto watchOutside(const std::string& name, NativeFunc fn) -> NativeFunc;
    // Throws unless setMocksAllowed(true) — the runtime half of "Mock.* is
    // only callable from tests". `api` is the public Kex name of the entry
    // point being denied (e.g. "Mock.FS.File"), so the error names what the
    // program actually called rather than the private intrinsic behind it.
    auto requireMocksAllowed(const std::string& api) const -> void;
    auto registerBuiltins() -> void;
    auto registerAdtConstructors() -> void;
    auto registerIOBuiltins() -> void;
    auto registerFileBuiltins() -> void;
    auto registerDirectoryBuiltins() -> void;
    auto registerMockBuiltins() -> void;
    auto registerListBuiltins() -> void;
    auto registerStringBuiltins() -> void;
    auto registerBinaryBuiltins() -> void;
    auto registerNumberBuiltins() -> void;
    auto registerRegexBuiltins() -> void;
    auto registerStreamBuiltins() -> void;
    auto registerFeedBuiltins() -> void;
    auto registerEnvBuiltins() -> void;
    auto registerMapBuiltins() -> void;
    auto registerMathBuiltins() -> void;
    auto registerTimeBuiltins() -> void;
    auto registerTypeBuiltins() -> void;
    auto structuredTypeValue(const semantic::StructuredType& type) -> ValuePtr;
    auto knownModuleValue(const std::string& name) const -> bool;

public:
    // How many `it` blocks failed during the last execute(). The CLI turns a
    // non-zero count into a non-zero exit status: a spec suite that reports
    // failures and exits 0 makes every CI job built on it green regardless of
    // what the specs said. Kept as a count rather than a bool so a caller can
    // say how many without re-parsing the summary line.
    auto testsFailed() const -> int {
        return m_testsFailed;
    }

    // How the describe/it DSL reports itself (kexhq/kex#199). `Pretty` is the
    // ✓/✗ prose a person reads; `Json` is one JSON record per case on stdout,
    // for an editor's test tree; `List` discovers cases WITHOUT running any
    // body, which is what a test explorer needs before the first run.
    enum class TestReportMode { Pretty, Json, List };
    auto setTestReportMode(TestReportMode mode) -> void {
        m_testReportMode = mode;
    }
    auto testReportMode() const -> TestReportMode {
        return m_testReportMode;
    }
    // Run only the cases whose full name path (enclosing describes plus the
    // `it` label) equals one of these, or sits underneath one of them. Empty
    // means "run everything".
    auto setTestFilters(std::vector<std::string> filters) -> void {
        m_testFilters = std::move(filters);
    }

    // The checked program (src/hir/) the evaluator runs: each expression's
    // static type, the `Type.of` answers and the signature chosen for each
    // call — the same object lowering reads, so the two backends share what
    // semantic analysis decided. Without one every answer comes from the
    // value. `setProgram` replaces the programs read; `addProgram` adds one,
    // read first: a REPL session keeps every input's, since a later input
    // calls an earlier one's definitions.
    auto setProgram(const hir::Program* program) -> void {
        m_mainProgram = program;
        m_programs.clear();
        for (const auto& checked : m_checkedPrograms) {
            m_programs.push(checked->program ? &*checked->program : nullptr);
        }
        m_programs.push(program);
    }
    auto addProgram(const hir::Program* program) -> void {
        m_programs.push(program);
    }

private:
    hir::ProgramSet m_programs;
    // The program setProgram gave, beside the modules it loads.
    const hir::Program* m_mainProgram = nullptr;
    // The types passed to the functions being called, innermost last, by letter:
    // `A` in `total(A is Monoid => …)` called with a `[Purse]` is Purse's type
    // value, which `A.identity` dispatches on (§12 step 7).
    std::vector<std::unordered_map<std::string, ValuePtr>> m_typeFrames;
    // How many of them the code running now sees: a call's frame is pushed
    // before its arguments are evaluated, and is the one seen only once its
    // callee's body runs, so an argument (`inc(inc(n))`, `n.inc.inc`) still
    // reads its caller's letters.
    std::size_t m_visibleTypeFrames = 0;
    // What the visible frame passed for `letter`; null when nothing did.
    auto passedType(const std::string& letter) const -> ValuePtr;
    // The argument eval() is evaluating unwrapped, to pass as `Just(value)`
    // (hir::ProgramSet::passedAsJust): consumed as eval() enters it again.
    const ast::Expr* m_justUnwrapped = nullptr;
    auto typeArgumentValue(const semantic::TypeArgument& argument) -> ValuePtr;
    const semantic::ImportedInterfaces* m_interfaces = nullptr;
    // Every module this evaluator loaded at run time, checked (kept alive for
    // their answers).
    std::vector<std::shared_ptr<hir::CheckedProgram>> m_checkedPrograms;
    // The function `type`'s own `function` is bound to, or "": the checker
    // names a module's type qualified (`Accounts.AccountId`), a `make` block
    // inside the module binds it as written there (`AccountId::successor`).
    auto ownFunctionName(const std::string& type, const std::string& function) const -> std::string;
    auto decidedFunction(const ast::Expr& expr, const ast::DotCall& call) const -> std::string;
    auto labelledFunctionOwner(
        const ast::Expr& expr,
        const std::string& function,
        const std::vector<ValuePtr>& args,
        const NamedArgs& namedArgs) const -> std::string;
    auto decidedModuleFunction(const ast::Expr& expr, const ast::DotCall& call) const
        -> std::string;
    auto evalConversion(const ast::Expr& receiver, const std::string& target) -> ValuePtr;
    // `x.is?(T)`, decided as the types `tested` (comma-separated) to test x against.
    auto evalTypeTest(const ValuePtr& value, const std::string& tested) const -> ValuePtr;
    auto evalIntrinsicCall(
        const ast::DotCall& call, const std::string& path, const SourceLocation& location)
        -> ValuePtr;
    // The testing DSL builtin a bare call is: as the checker decided, or by
    // its spelling in a run nothing checked.
    auto testBuiltinCalled(const ast::FunctionCall& call) const
        -> std::optional<names::TestBuiltin>;
    auto evalTestBuiltin(
        names::TestBuiltin builtin, const ast::FunctionCall& call, const SourceLocation& location)
        -> ValuePtr;
    // A distinct value passed where a `Showable` is expected, shown by its
    // own `showValue`. The value is the bare backing one, and nothing at run
    // time says it is a Tuplex: `IO.printLine(x)` printed `(5, 11)` here
    // while BEAM, which builds the dictionary from the static type, printed
    // `5+11i`. `index` counts the call's arguments as its signature does.
    auto showErasedArgument(
        const ast::Expr& call, size_t index, const ast::Expr* argument, ValuePtr value) -> ValuePtr;
    // The waiting sender of the message being handled (a `Sender` record),
    // saved per process by Scheduler; null for an `async slot`.
    ValuePtr m_servingFrom;
    // Set by the server loop for the slot it is about to call, and taken by
    // that call: the slot then binds `sender` and `self` and leaves as
    // (Tag, Value, New), as the BEAM's do (kex_intrinsic_process:slot_result).
    bool m_slotCall = false;
    // Each slot's exit tag: `kex_slot`, `kex_reply`, `kex_async` or
    // `kex_async_stop` (ast::slotKind).
    std::unordered_map<const ast::FunctionDef*, std::string> m_slotTags;
    // Each serving type's `starting` and `stopping` hooks, by hook name.
    std::unordered_map<std::string, std::unordered_map<std::string, const ast::FunctionDef*>>
        m_servingHooks;
    // The server a hook runs for when it runs outside that server's process:
    // `starting` runs in `Process.spawn`, which returns once it has.
    std::optional<uint64_t> m_servingSelf;
    // `async slot`s: their senders do not wait. A call on a server whose type
    // the checker could not pin down (read back from `Process.Shared`, say) is
    // told apart by the slot itself (kexhq/kex#402).
    std::unordered_set<std::string> m_castSlots;
    // Every slot name, of either kind: a call on a server by any other name
    // is a function of `make Server<X>`, run in the caller.
    std::unordered_set<std::string> m_slotNames;
    // Alive while this evaluator is: the feed owner hook (feedOwnerHook) holds
    // it weakly, so a feed never asks a scheduler that is gone.
    std::shared_ptr<int> m_feedOwnerToken = std::make_shared<int>(0);
    auto registerBitsBuiltins() -> void;
    auto registerConsoleBuiltins() -> void;
    auto registerTestBuiltins() -> void;
    auto registerProcessBuiltins() -> void;
    auto registerDigestBuiltins() -> void;
    auto registerNodeBuiltins() -> void;
    auto registerParserBuiltins() -> void;
    auto registerEvalBuiltins() -> void;
    auto registerNetBuiltins() -> void;
    auto registerKexBuiltins() -> void;

    // Environment
    auto pushEnv() -> void;
    auto popEnv() -> void;
    // What a function's module imports, without the names that have a definition
    // of their own by now. `definitions` is the size m_functionDefs had when
    // that was last looked at.
    struct CapturedImports {
        std::shared_ptr<const Environment::Imports> names;
        std::size_t definitions = 0;
    };
    auto importsOf(CapturedImports& captured) const -> std::shared_ptr<const Environment::Imports>;

    struct ModuleEntry {
        std::unordered_map<std::string, ValuePtr> exports;
        std::unordered_map<std::string, std::string> submodules;
        // Only named as the parent of a module that loaded (`Net` for
        // `Net.Socket`): its own file, if it has one, has not run yet.
        bool parentOnly = false;
    };
    struct PendingExport {
        std::string owner;
        const ast::ExportDecl* decl;
    };

    std::shared_ptr<Environment> m_env;
    std::shared_ptr<Environment> m_globalEnv;
    std::shared_ptr<Environment> m_intrinsicEnv;
    // Owns every process (including "process 0", the top-level program
    // itself — see Scheduler::runToCompletion) for this Evaluator's whole
    // lifetime, so processes spawned on one execute() call (e.g. one REPL
    // line) remain reachable via `send` from a later call.
    std::unique_ptr<Scheduler> m_scheduler;
    std::string m_output;
    std::unordered_map<std::string, std::vector<const ast::FunctionDef*>> m_functionDefs;
    // The scoped m_functionDefs keys by their last segment, for rejectsArity
    // to find a bare imported name's definition; rebuilt when the number of
    // definitions, m_importedDefKeysFor, changes.
    mutable std::unordered_map<std::string, std::vector<std::string>> m_importedDefKeys;
    mutable size_t m_importedDefKeysFor = 0;
    // The names in m_functionDefs that only a `make` block defines: a type's
    // own functions, `Frac.to` for `make Frac`. A module named like the type
    // (`module Frac`) files its functions under the same prefix, and its
    // bodies must not take these for its own.
    std::unordered_set<std::string> m_makeOnlyFunctions;
    // Which definitions under each name in m_functionDefs take the receiver
    // (a `make` block's) and which do not (a module's): `module Date`'s
    // `tomorrow()` and `make Date`'s `tomorrow` share `Date.tomorrow`, and
    // `date.tomorrow` must not run the module's, dropping the date
    // (kexhq/kex#848).
    std::unordered_map<std::string, std::unordered_set<const ast::FunctionDef*>> m_receiverDefs;
    std::unordered_map<std::string, std::unordered_set<const ast::FunctionDef*>> m_receiverlessDefs;
    // The names each clause is filed under in m_functionDefs: one, or one per
    // member of a union `make` target. The checker names the clause a call
    // selected, and this finds the function the walker defined from it.
    std::unordered_map<const ast::FunctionClause*, std::vector<std::string>> m_clauseOwners;
    struct RuntimeSignature {
        std::string receiverType;
        std::vector<const ast::TypeExpr*> params;
    };
    std::unordered_map<std::string, std::vector<RuntimeSignature>> m_runtimeSignatures;
    std::unordered_map<std::string, ModuleEntry> m_moduleRegistry;
    // Capability substitutions installed by `with Name = value do ... end`,
    // innermost last. A stack rather than a map so nesting and restoration
    // are automatic, and so the same capability may be replaced again inside
    // an enclosing replacement (kexhq/kex#143).
    std::vector<std::pair<std::string, ValuePtr>> m_capabilityBindings;
    // What each capability declares. A module of the capability's name may
    // add helpers of its own (`capability Storage` beside `module Storage`),
    // and those are not the replacement's to answer: `Storage.located(...)`
    // inside `with Storage = Disk {...}` went to Disk and failed.
    std::unordered_map<std::string, std::unordered_set<std::string>> m_capabilityMembers;
    auto capabilityMember(const std::string& capability, const std::string& name) const -> bool {
        auto members = m_capabilityMembers.find(capability);
        return members == m_capabilityMembers.end() || members->second.contains(name);
    }
    // A capability named from inside its module, or one nested in it, is
    // `Ticker` there but `Clocks.Ticker` everywhere else. Replacements are
    // keyed by the full name, as BEAM keys its context: a `with Clocks.Ticker`
    // from the app never reached `Ticker.now()` inside `module Clocks`.
    auto canonicalCapability(const std::string& name) const -> std::string {
        auto scope = m_currentModule;
        while (!scope.empty()) {
            if (auto full = scope + "." + name; m_capabilityMembers.contains(full)) {
                return full;
            }
            const auto dot = scope.rfind('.');
            scope = dot == std::string::npos ? std::string() : scope.substr(0, dot);
        }
        // A `using` import spells it bare too: `TCP.connect(...)` after
        // `using Net.Socket` is `Net.Socket.TCP`, and without that rewrite
        // the call misses the `with` binding and silently reaches the real
        // implementation — the fail-open `with` exists to prevent. BEAM
        // tries the same candidates when it lowers the call.
        for (auto it = m_usingModules.rbegin(); it != m_usingModules.rend(); ++it) {
            for (const auto& imported : *it) {
                if (auto full = imported + "." + name; m_capabilityMembers.contains(full)) {
                    return full;
                }
            }
        }
        return name;
    }
    // Whether `module` is a capability with a replacement in scope that
    // supplies `member`.
    auto replacedCapability(const std::string& module, const std::string& member) const -> bool {
        const auto capability = canonicalCapability(module);
        return m_capabilityMembers.contains(capability) && lookupCapability(capability) &&
               capabilityMember(capability, member);
    }
    auto lookupCapability(const std::string& name) const -> ValuePtr {
        for (auto it = m_capabilityBindings.rbegin(); it != m_capabilityBindings.rend(); ++it) {
            if (it->first == name) {
                return it->second;
            }
        }
        return nullptr;
    }
    // Runs a closure under the substitutions of the region it was WRITTEN in
    // and puts the caller's back however the closure leaves. Replacement is
    // lexical: a block or function reference keeps its own region's
    // capabilities, which is what BEAM does by capturing the threaded
    // context. A helper that wraps `with` around a caller's block therefore
    // does not reach into that block.
    using CapabilityBindings = std::vector<std::pair<std::string, ValuePtr>>;
    struct CapabilityScope {
        CapabilityBindings& live;
        CapabilityBindings saved;
        CapabilityScope(CapabilityBindings& current, const CapabilityBindings& captured)
            : live(current), saved(std::move(current)) {
            live = captured;
        }
        ~CapabilityScope() {
            live = std::move(saved);
        }
    };
    std::vector<PendingExport> m_pendingExports;
    // The modules of the programs being run, and each `using` of one that had
    // not run yet when the module writing it did: two modules of one file that
    // use each other (kexhq/kex#1239). A `using` copies the names its module
    // has, so it waits until that module has run (resolvePendingUsings).
    struct PendingUsing {
        std::string owner;
        const ast::UsingBlock* block;
    };
    std::unordered_set<std::string> m_declaredModules;
    std::vector<PendingUsing> m_pendingUsings;
    std::unordered_set<std::string> m_loadingModules;
    std::vector<std::string> m_moduleRoots{"lib", "src"};
    // Shared, not owned: a module file's parse and expansion is kept for the
    // whole process (`ensureModuleLoaded`), and every evaluator that loads it
    // runs the same tree.
    std::vector<std::shared_ptr<std::string>> m_loadedModulePaths;
    std::vector<std::shared_ptr<ast::Program>> m_loadedModulePrograms;
    std::string m_currentModule;
    // Where an expression is written: what its names mean. WithinScope runs a
    // capture there, whoever calls it, and puts the caller's back.
    struct LexicalScope {
        std::shared_ptr<Environment> env;
        std::string module;
    };
    struct WithinScope {
        Evaluator& evaluator;
        LexicalScope caller;
        WithinScope(Evaluator& evaluator, const LexicalScope& written)
            : evaluator(evaluator), caller{evaluator.m_env, evaluator.m_currentModule} {
            evaluator.m_env = written.env;
            evaluator.m_currentModule = written.module;
        }
        ~WithinScope() {
            evaluator.m_env = std::move(caller.env);
            evaluator.m_currentModule = std::move(caller.module);
        }
    };
    // A function a `make` block declares, with the module of that block. Two
    // modules' blocks for one type may each have their own of a name, filed
    // under the same key; a call picks the one of its own module
    // (kexhq/kex#1444, #1457).
    struct MakeModule {
        std::string module;
        bool isPrivate = false;
    };
    std::unordered_map<const ast::FunctionDef*, MakeModule> m_makeModules;
    // The clause the checker selected for the bare call being made, read by
    // the function it reaches. Among overloads no value can choose between
    // (semantic::InseparableOverloads), only the selected one's clauses are
    // tried: in source order, the first answered every call
    // (kexhq/kex#1409).
    const ast::FunctionClause* m_selectedOverload = nullptr;
    // That call's function name and the signature selected for it, which says
    // the module of a make function whose signature is a `:>` line of its own
    // and so names no clause.
    struct SelectedCall {
        const std::string* name = nullptr;
        const semantic::Signature* signature = nullptr;
    };
    SelectedCall m_selectedCall;
    // Sets both for one call, and puts back what they were when the call is
    // over: a call in an argument has its own.
    struct OverloadScope {
        Evaluator& evaluator;
        const ast::FunctionClause* savedOverload;
        SelectedCall savedCall;
        OverloadScope(Evaluator& evaluator, const ast::FunctionClause* overload, SelectedCall call)
            : evaluator(evaluator),
              savedOverload(evaluator.m_selectedOverload),
              savedCall(evaluator.m_selectedCall) {
            evaluator.m_selectedOverload = overload;
            evaluator.m_selectedCall = call;
        }
        OverloadScope(const OverloadScope&) = delete;
        auto operator=(const OverloadScope&) -> OverloadScope& = delete;
        ~OverloadScope() {
            evaluator.m_selectedOverload = savedOverload;
            evaluator.m_selectedCall = savedCall;
        }
    };
    auto selectOverload(const ast::Expr& call) -> OverloadScope;
    // Whether a parameter of the clause is declared as a trait.
    auto clauseTakesTrait(const ast::FunctionClause& clause) -> bool;
    std::unordered_map<const ast::FunctionClause*, bool> m_clauseTakesTrait;
    // Type names each module declares, for the rule above.
    std::unordered_map<std::string, std::set<std::string>> m_moduleDeclaredTypes;
    std::unordered_map<std::string, std::set<std::string>> m_moduleDeclaredRecords;
    // Modules brought into scope by `using`, one set per environment scope so
    // the lexical `using M do ... end` form ends with its block.
    std::vector<std::set<std::string>> m_usingModules;
    struct ImportOrigin {
        std::string module;
        bool explicitImport = false;
    };
    std::vector<std::unordered_map<std::string, ImportOrigin>> m_importScopes{{}};
    std::unordered_map<std::string, ImportOrigin> m_moduleImportOrigins;
    // Maps a sum-type variant name (e.g. "Just", "Ok", "Fizz") to the type
    // that declared it (e.g. "Optional", "Result", "FizzBuzz"). Populated in
    // execTopLevel's TypeDef handling. Lets function dispatch resolve
    // `make Optional<A> do let map(@Just(x), f) = ... end` (registered under
    // "Optional.map") when called on a `Just(...)` value (tagged "Just").
    std::unordered_map<std::string, std::string> m_variantParent;
    std::unordered_map<std::string, std::string> m_typeModules;
    // Each sum type's variants as declared, in order: what
    // `Type.constructors` answers with, names and argument types alike.
    std::unordered_map<std::string, std::vector<const ast::TypeExpr*>> m_adtVariants;
    // Record definitions, keyed by name, so RecordConstruction can apply
    // declared field defaults (e.g. `pos : Int = 0`) for fields the
    // constructor call doesn't specify explicitly.
    std::unordered_map<std::string, const ast::RecordDef*> m_recordDefs;
    // A field default is written in the DECLARING module and must be
    // evaluated there. Constructing `Response.JSON { body: "{}" }` from an
    // application ran `headers : Headers = Headers.empty` in the
    // application's scope, where nothing named `Headers`, so the library had
    // to fully qualify every default. The module and the names it had
    // imported are captured when the record is declared.
    struct RecordScope {
        std::string module;
        std::vector<std::pair<std::string, ValuePtr>> imports;
    };
    std::unordered_map<std::string, RecordScope> m_recordScopes;
    auto evalFieldDefault(const std::string& typeName, const ast::Expr& value) -> ValuePtr;
    std::vector<std::string> m_scriptArgs;
    bool m_replMode = false;
    bool m_preludeLoaded = false;
    std::optional<std::chrono::steady_clock::time_point> m_deadline;
    // `Evaluator.run`'s limits, with the steps taken and the calls currently
    // open against them.
    std::optional<SandboxLimits> m_sandbox;
    int64_t m_sandboxSteps = 0;
    int64_t m_sandboxDepth = 0;
    // Declarations recorded by `let %name(...)` during compile-time
    // evaluation; drained by src/compiled/expand.cxx.
    std::vector<GeneratedDeclaration> m_generatedDeclarations;

    // `type CommandHandler = ParsedOptions -> Integer` and friends. A named
    // type the runtime cannot recognize would otherwise narrow function
    // dispatch to nothing: an annotated parameter simply never matched, and
    // the call fell through to None instead of reporting anything.
    std::unordered_map<std::string, const ast::TypeExpr*> m_typeAliases;
    // What each alias stands for, as `Type.fields` and `Type.constructors`
    // report a field or argument declared with one (kex::aliasTarget).
    std::unordered_map<std::string, const ast::TypeExpr*> m_declaredAliases;
    // Erased distinct and opaque types need static names for receiver dispatch.
    std::unordered_set<std::string> m_erasedReceiverTypes;

    std::unordered_map<std::string, std::string> m_mockFiles;
    std::unordered_set<std::string> m_mockDirs;

    // Mock.FS.onRead — answers by RULE rather than from a fixture: content
    // derived from the path, a failure on the third call, a record of what was
    // asked for. Consulted before the map, and its `None` means "no such
    // file", so a callback can model absence too (kexhq/kex#143).
    ValuePtr m_mockFileReader;
    auto mockFileContent(const std::string& path) -> std::optional<std::string>;

    // See setMocksAllowed. Denied by default: an Evaluator used for
    // compile-time evaluation (compiled do, tagged-literal validation) is
    // exactly the place a dependency must not be able to install a mock.
    bool m_mocksAllowed = false;

    // While compile-time code runs (runCompileTime, evaluateFunction): a
    // built-in that reaches outside the program is refused (watchOutside).
    bool m_compileTime = false;

    bool m_mockIO = false;
    std::string m_mockIOOutput;
    std::deque<std::string> m_mockIOInputLines;

    // Mock.ENV — an overlay on the real environment, so a test can say what
    // `ENV` holds without the process actually having it. `unset` is separate
    // from `set` because "absent" is an answer a program can depend on.
    std::unordered_map<std::string, std::string> m_mockEnv;
    std::unordered_set<std::string> m_mockEnvUnset;
    // The environment snapshot the `ENV` capability reads: the real
    // environment with the mock overlay applied, rebuilt whenever either
    // changes. Held here rather than bound as a global `ENV` — that binding
    // shadowed the capability declared in env.kex, so `ENV.get` answered
    // through Map dispatch and `ENV.set` had nowhere to go.
    ValuePtr m_envMap;
    // The next Reference `Process.monitor` answers.
    int64_t m_nextMonitor = 1;
    auto rebuildEnvMap() -> void;

    // Mock.System — what the machine claims to be. Unset means "ask the real
    // one", which is why these are optionals rather than defaulted values.

    // describe/it/assert (registerTestBuiltins) — nesting depth for
    // indentation, and pass/fail counters for the summary line printed
    // after the program finishes if any test ran.
    int m_testDepth = 0;
    int m_testsPassed = 0;
    int m_testsFailed = 0;
    // Cases registered with `skip`, or an `it` with no block: not run.
    int m_testsSkipped = 0;
    struct TestHookScope {
        std::vector<ValuePtr> before;
        std::vector<ValuePtr> after;
        std::vector<ValuePtr> afterAll;
    };
    std::vector<TestHookScope> m_testHookScopes;

    // Structured reporting (kexhq/kex#199). The path is the stack of enclosing
    // `describe` labels; a case's full name is that plus its own label.
    TestReportMode m_testReportMode = TestReportMode::Pretty;
    std::vector<std::string> m_testFilters;
    std::vector<std::string> m_testPath;
    // The `it`/`describe` call currently being dispatched — the DSL's natives
    // receive only their arguments, so the call site is handed to them here.
    SourceLocation m_lastCallLocation;
    // While a `make` function's clauses are tried: its receiver's runtime
    // type, which a parameter declared `This` means (kexhq/kex#639).
    // Empty otherwise.
    mutable std::string m_dispatchThisType;
    // While an `it` body runs: whether we are inside one at all, and where the
    // most recent `assert` was written. That assert is where a failure happened
    // as far as the file's reader is concerned — but only if it is in the spec
    // file: `Assert.equal`'s own `assert` lives in the stdlib, and pointing an
    // editor's decoration there would be useless, so the `it` itself is the
    // fallback. kex_test:failure_location/1 makes the same choice on BEAM.
    bool m_inTestCase = false;
    SourceLocation m_lastTestFileLocation;
    auto reportTestCase(
        const std::vector<std::string>& path,
        const char* status,
        double durationMs,
        const std::string& message,
        SourceLocation caseLoc,
        SourceLocation failLoc) -> void;
    auto
    reportTestDiscovery(const std::vector<std::string>& path, const char* kind, SourceLocation loc)
        -> void;
    auto reportTestSummary() -> void;
    auto testCaseSelected(const std::vector<std::string>& path, bool isGroup) const -> bool;
    auto emitTestRecord(const std::string& json) -> void;
    // Let Kex `==` lift a plain number into a `Numeric` type and ask a type's
    // own `compare` (valuesEqual). Last, so it is the first member gone.
    auto liftNumber(const ValuePtr& number, const ValuePtr& like) -> ValuePtr;
    auto declaredEqual(const ValuePtr& a, const ValuePtr& b) -> std::optional<bool>;
    // The type a record or a variant is declared by, or "" for any other value.
    auto declaredTypeName(const ValuePtr& value) const -> std::string;
    // Whether it is a variant that `type` declares.
    auto isVariantOf(const ValuePtr& value, const std::string& type) const -> bool;
    // The `compare` that the declared type of both values has, or "".
    auto declaredCompare(const ValuePtr& a, const ValuePtr& b) const -> std::string;
    // What `name` is bound to by an enclosing module or a `using` in scope, or
    // null. Compile-time code and loaded modules are checked before the
    // modules they use are known, so there `Either` of `using Shapes` is the
    // prelude's type to the checker; the evaluator has loaded Shapes.
    auto importedBinding(const ast::Expr& written, const std::string& name) const -> ValuePtr;
    // The same, when it is a constructor without values.
    auto importedConstructor(const ast::Expr& written, const std::string& name) const -> ValuePtr;
    // The identity of the record it is, or "".
    auto importedRecord(const ast::Expr& written, const std::string& name) const -> std::string;
    auto equalityHooks() -> EqualityHooks;
    std::optional<EqualityScope> m_equality;
};

} // namespace kex::interpreter
